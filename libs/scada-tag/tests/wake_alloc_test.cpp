// scada_tag_notify_wake makes no allocation and no mapping (TD 8.4, 13;
// decision D-331), even when what scada_tag_notify adds to it is due: a
// region of another process that this context asked for and that was
// missing now exists, so a look would map it, and the clock check is due at
// every call (scada::tag::testing::set_clock_check_interval). The same
// program then shows, with one scada_tag_notify, that the look really was
// due: that call maps the region; and that scada_tag_status, the call that
// scada-io's main thread makes once a second, maps it too.
//
// Counted while armed, on the calling thread: every form of `operator new`
// this program replaces, and the C library's `malloc`, `calloc`, `realloc`
// and `mmap` (wrapped by the linker, as in scada-driver-scan-alloc-test).
// Not registered in the sanitizer builds, whose runtime allocates on its
// own.

#include "attach_fixture.h"

#include "scada/tag/scada_tag.h"
#include "scada/tag/testing.h"

#include <gtest/gtest.h>
#include <sys/types.h>

#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <string>
#include <thread>

// NOLINTBEGIN(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp): the linker's names
extern "C" {
void* __real_malloc(std::size_t size);
void* __real_calloc(std::size_t count, std::size_t size);
void* __real_realloc(void* memory, std::size_t size);
void* __real_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset);
void* __wrap_malloc(std::size_t size);
void* __wrap_calloc(std::size_t count, std::size_t size);
void* __wrap_realloc(void* memory, std::size_t size);
void* __wrap_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset);
}
// NOLINTEND(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)

namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): the counters of this test program, reached from the wrapped allocator
std::atomic<bool> armed{false};
std::atomic<std::uint64_t> allocations{0};
std::atomic<std::uint64_t> mappings{0};
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void count_if_armed() noexcept {
    if (armed.load(std::memory_order_relaxed)) {
        allocations.fetch_add(1, std::memory_order_relaxed);
    }
}

// `operator new`: counted once, from the C library's allocator itself.
void* counted(std::size_t size) {
    count_if_armed();
    void* memory = __real_malloc(size == 0 ? 1 : size);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}

}  // namespace

// NOLINTBEGIN(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp): the linker's names
void* __wrap_malloc(std::size_t size) {
    count_if_armed();
    return __real_malloc(size);
}
void* __wrap_calloc(std::size_t count, std::size_t size) {
    count_if_armed();
    return __real_calloc(count, size);
}
void* __wrap_realloc(void* memory, std::size_t size) {
    count_if_armed();
    return __real_realloc(memory, size);
}
// Every mapping, counted apart: a look that maps a region of another
// process comes through here (MappedRegion::map).
void* __wrap_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset) {
    if (armed.load(std::memory_order_relaxed)) {
        mappings.fetch_add(1, std::memory_order_relaxed);
    }
    return __real_mmap(address, length, protection, flags, descriptor, offset);
}
// NOLINTEND(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)

// NOLINTBEGIN(cppcoreguidelines-no-malloc,hicpp-no-malloc,misc-new-delete-overloads,readability-inconsistent-declaration-parameter-name,cppcoreguidelines-owning-memory): the replaced global allocator of this test program
void* operator new(std::size_t size) {
    return counted(size);
}
void* operator new[](std::size_t size) {
    return counted(size);
}
void operator delete(void* memory) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* memory) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete(void* memory, std::size_t /*size*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
void operator delete[](void* memory, std::size_t /*size*/) noexcept {
    std::free(memory);  // NOLINT(scada-banned): the replaced allocator
}
// NOLINTEND(cppcoreguidelines-no-malloc,hicpp-no-malloc,misc-new-delete-overloads,readability-inconsistent-declaration-parameter-name,cppcoreguidelines-owning-memory)

namespace scada::tag::testing {
namespace {

constexpr int WAKES = 1'000;
// Longer than PEER_RETRY_INTERVAL_NS (1 s): the look for the missing region,
// made at the attach, is due again after it.
constexpr std::chrono::milliseconds LOOK_DUE_AFTER{1'200};
// The bound of a wait that must end: the waiter's cap and the waker's.
constexpr int WAIT_CAP_MS = 5'000;
constexpr std::chrono::milliseconds WAIT_CAP{WAIT_CAP_MS};

// What the wakes on a thread of their own counted.
struct WakeCounts {
    int wakes = 0;
    int refused = 0;
    std::uint64_t allocations = 0;
    std::uint64_t mappings = 0;
};

// One write of `level` and one scada_tag_notify_wake, at least WAKES times
// and until `due`, on a thread of its own that writes owner `io` and is
// armed inside its body only.
WakeCounts wake_on_a_thread(scada_ctx* ctx, std::uint32_t level,
                            std::chrono::steady_clock::time_point due) {
    WakeCounts counts;
    std::thread thread([&] {
        armed.store(true);
        while (counts.wakes < WAKES || std::chrono::steady_clock::now() < due) {
            scada_value value{};
            value.type = SCADA_TYPE_FLOAT64;
            value.value =
                std::bit_cast<std::uint64_t>(static_cast<double>(counts.wakes));
            value.quality = SCADA_QUALITY_GOOD;
            if (scada_tag_write(ctx, level, &value) != SCADA_OK ||
                scada_tag_notify_wake(ctx) != SCADA_OK) {
                ++counts.refused;
            }
            ++counts.wakes;
        }
        armed.store(false);
        counts.allocations = allocations.exchange(0);
        counts.mappings = mappings.exchange(0);
    });
    thread.join();
    return counts;
}

// The mappings of one scada_tag_notify on `ctx`, armed around it alone.
std::uint64_t mappings_of_one_notify(scada_ctx* ctx) {
    armed.store(true);
    const int notified = scada_tag_notify(ctx);
    armed.store(false);
    EXPECT_EQ(notified, SCADA_OK);
    allocations.store(0);
    return mappings.exchange(0);
}

// The mappings of one scada_tag_status on `ctx`, armed around it alone.
std::uint64_t mappings_of_one_status(scada_ctx* ctx) {
    scada_status status{};
    armed.store(true);
    const int code = scada_tag_status(ctx, &status);
    armed.store(false);
    EXPECT_EQ(code, SCADA_OK);
    allocations.store(0);
    return mappings.exchange(0);
}

// The result of a wait on the cycle of `io` in `set`, woken by
// scada_tag_notify_wake on `waker` until the wait returns: the first wake
// may come before it waits, and then only a later one reaches it.
int wait_woken_by_wakes(scada_waitset* set, scada_ctx* waker) {
    std::atomic<bool> returned{false};
    int waited = SCADA_E_TIMEOUT;
    std::thread waiter([&] {
        waited = scada_waitset_wait(set, WAIT_CAP_MS);
        returned.store(true);
    });
    const auto give_up = std::chrono::steady_clock::now() + WAIT_CAP;
    int refused = 0;
    while (!returned.load() && std::chrono::steady_clock::now() < give_up) {
        refused += scada_tag_notify_wake(waker) == SCADA_OK ? 0 : 1;
        std::this_thread::yield();
    }
    waiter.join();
    EXPECT_EQ(refused, 0);
    return waited;
}

class WakeAllocTest : public AttachFixture {
protected:
    void SetUp() override {
        AttachFixture::SetUp();
        start_host();
    }

    void TearDown() override {
        scada_tag_detach(web_);
        scada_tag_detach(io_);
        AttachFixture::TearDown();
    }

    // `io` attached through the C interface, and then `web`; false on a
    // failure.
    [[nodiscard]] bool attach_io_then_web() {
        io_ = attach("io");
        web_ = attach("web");
        return io_ != nullptr && web_ != nullptr;
    }
    [[nodiscard]] scada_ctx* io() const { return io_; }
    [[nodiscard]] scada_ctx* web() const { return web_; }

private:
    // `name` attached through the C interface; null on failure.
    [[nodiscard]] scada_ctx* attach(const char* name) const {
        const std::string base_dir = base().string();
        const scada_attach_opts options{.base_dir = base_dir.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = uid()};
        scada_ctx* ctx = nullptr;
        EXPECT_EQ(scada_tag_attach_opts(name, &options, &ctx), SCADA_OK)
            << name;
        return ctx;
    }

    scada_ctx* io_ = nullptr;
    scada_ctx* web_ = nullptr;
};

// `io` consumes `cmd.io.web`, whose region `web` creates when it attaches:
// attached first, `io` found it missing and looks again once a second.
TEST_F(WakeAllocTest,
       TheWakeNeitherAllocatesNorMapsWhenTheLookAndTheClockCheckAreDue) {
    ASSERT_TRUE(attach_io_then_web());
    std::uint32_t level = SCADA_INVALID_HANDLE;
    ASSERT_EQ(scada_tag_resolve(io(), "plant.level", &level), SCADA_OK);
    set_clock_check_interval(io(), 1);  // due at every look from now on

    const WakeCounts counts = wake_on_a_thread(
        io(), level, std::chrono::steady_clock::now() + LOOK_DUE_AFTER);
    EXPECT_EQ(counts.refused, 0);
    EXPECT_GE(counts.wakes, WAKES);
    EXPECT_EQ(counts.allocations, 0U);
    EXPECT_EQ(counts.mappings, 0U);
    // The control: scada_tag_notify, on the same context with the same look
    // due, maps the region the wakes left alone.
    EXPECT_GT(mappings_of_one_notify(io()), 0U);
}

// The look the wakes leave out is scada_tag_status's too, which is what
// scada-io's main thread calls once a second (watch_tagd; TD 8.4, D-331): after
// the same wakes with the same look due, one status maps the region.
TEST_F(WakeAllocTest, TheStatusOfAnotherThreadMapsWhatTheWakesLeftAlone) {
    ASSERT_TRUE(attach_io_then_web());
    std::uint32_t level = SCADA_INVALID_HANDLE;
    ASSERT_EQ(scada_tag_resolve(io(), "plant.level", &level), SCADA_OK);
    const WakeCounts counts = wake_on_a_thread(
        io(), level, std::chrono::steady_clock::now() + LOOK_DUE_AFTER);
    EXPECT_EQ(counts.mappings, 0U);
    EXPECT_GT(mappings_of_one_status(io()), 0U);
}

// The wake wakes what scada_tag_notify wakes: a waiter on the cycle counter
// of `io` (TD 8.4) returns when the wake increments it.
TEST_F(WakeAllocTest, TheWakeAdvancesTheCycleAndWakesItsWaiter) {
    ASSERT_TRUE(attach_io_then_web());
    scada_waitset* set = nullptr;
    ASSERT_EQ(scada_waitset_create(web(), &set), SCADA_OK);
    ASSERT_EQ(scada_waitset_add_cycle(set, PROCESS_IO), SCADA_OK);
    EXPECT_EQ(wait_woken_by_wakes(set, io()), SCADA_OK);
    scada_waitset_destroy(set);
}

// A context of none, and an observer, which wakes nobody (section 11.4).
TEST_F(WakeAllocTest, TheWakeRefusesNoContextAndAnObserver) {
    EXPECT_EQ(scada_tag_notify_wake(nullptr), SCADA_E_INVALID);
    const std::string base_dir = base().string();
    const scada_attach_opts options{
        .base_dir = base_dir.c_str(), .retain_dir = nullptr, .tagd_uid = uid()};
    scada_ctx* observer = nullptr;
    ASSERT_EQ(scada_tag_observe_opts(&options, &observer), SCADA_OK);
    EXPECT_EQ(scada_tag_notify_wake(observer), SCADA_E_INVALID);
    scada_tag_detach(observer);
}

}  // namespace
}  // namespace scada::tag::testing
