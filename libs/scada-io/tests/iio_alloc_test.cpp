// The `iio` backend's read of the cycle makes no allocation (driver
// interface contract 2.5, 13.5 and conformance test 3, for an `iio`
// channel; #107 slice 107-h1, D-403): 10,000 reads of a channel of 20
// analog inputs through the I/O HAL, on a directory laid out as the IIO
// bus's, with one value that is not one, interrupted reads read again, and
// failed reads. Every allocation of this program is counted while armed, as
// gpio_alloc_test counts it: `operator new`, the C library's `malloc`,
// `calloc` and `realloc` (wrapped by the linker, D-236), and every `mmap` of
// the program's own code (D-240). Not registered in the sanitizer builds,
// whose runtime allocates on its own.

#include "io_fixture.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/io/iio_sysfs.h"
#include "scada/io/io_hal.h"
#include "scada/io/sim_state.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <sys/types.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// The C library's allocator under the linker's --wrap: every call of this
// program and of the static libraries linked into it reaches the
// `__wrap_` functions below, which count and call the `__real_` ones.
// NOLINTBEGIN(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp): the linker's names
extern "C" {
void* __real_malloc(std::size_t size);
void* __real_calloc(std::size_t count, std::size_t size);
void* __real_realloc(void* memory, std::size_t size);
void* __wrap_malloc(std::size_t size);
void* __wrap_calloc(std::size_t count, std::size_t size);
void* __wrap_realloc(void* memory, std::size_t size);
void* __real_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset);
void* __wrap_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset);
}
// NOLINTEND(readability-identifier-naming,bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)

namespace {

// Allocations made while `armed`, by any thread: the counter of this test
// program, which the replaced allocator below must reach.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<bool> armed{false};
std::atomic<std::uint64_t> allocations{0};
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
// A mapping counts as an allocation: LargeAllocator's blocks of 64 KiB or
// more (D-240). Only the calls of this program's code are wrapped; the C
// library's own mappings (thread stacks, its allocator) are not.
void* __wrap_mmap(void* address, std::size_t length, int protection, int flags,
                  int descriptor, off_t offset) {
    count_if_armed();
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

namespace scada::io {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

constexpr std::uint32_t READS = 10'000;
constexpr std::uint32_t POINTS = 20;
constexpr std::uint32_t INVALID_POINT = 5;  // its value is not one

// Keeps an allocation the optimiser could otherwise drop.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
void* volatile escaped = nullptr;

// Allocations counted while `work` runs on a thread of its own, armed
// only inside its body: the thread's start and end are not counted.
template <typename Work>
std::uint64_t allocations_on_a_thread(Work work) {
    const std::uint64_t before = allocations.load();
    std::thread thread([&work] {
        armed.store(true);
        work();
        armed.store(false);
    });
    thread.join();
    return allocations.load() - before;
}

// The directory's bus, its reads failing as the read count says: every 13th
// read interrupted once (read again), every 97th failing with EIO.
class FailingReads final : public iio::Sysfs {
public:
    explicit FailingReads(const iio::Sysfs& real) noexcept : real_(&real) {}
    [[nodiscard]] int devices(
        std::vector<std::string>& names) const noexcept override {
        return real_->devices(names);
    }
    [[nodiscard]] int read_attribute(
        std::string_view device, std::string_view attribute,
        std::string& text) const noexcept override {
        return real_->read_attribute(device, attribute, text);
    }
    [[nodiscard]] int open_attribute(std::string_view device,
                                     std::string_view attribute,
                                     int& descriptor) const noexcept override {
        return real_->open_attribute(device, attribute, descriptor);
    }
    void close(int descriptor) const noexcept override {
        real_->close(descriptor);
    }
    SCADA_RT [[nodiscard]] int read_value(
        int descriptor, std::span<char> buffer,
        std::size_t& bytes) const noexcept override {
        const std::uint64_t call = calls_++;
        if (call % 13 == 0) {
            return EINTR;  // the next call is the same read's second
        }
        if (call % 97 == 1) {
            return EIO;
        }
        return real_->read_value(descriptor, buffer, bytes);
    }

private:
    const iio::Sysfs* real_;
    mutable std::uint64_t calls_ = 0;
};

TEST(IioAllocation, TheCounterSeesAnAllocation) {
    const std::uint64_t counted = allocations_on_a_thread([] {
        auto held = std::make_unique<std::array<std::byte, 64>>();
        escaped = held.get();
    });
    escaped = nullptr;
    EXPECT_EQ(counted, 1U);
}

// A device `adc` in `root` with POINTS channels, each holding its index,
// but INVALID_POINT, whose text is not a value; the points of a channel on
// them.
std::string lay_out(const std::filesystem::path& root) {
    const std::filesystem::path device = root / "iio:device0";
    std::filesystem::create_directories(device);
    std::ofstream(device / "name") << "adc\n";
    std::string points;
    for (std::uint32_t each = 0; each < POINTS; ++each) {
        const std::string channel = "in_voltage" + std::to_string(each);
        std::ofstream(device / (channel + "_raw"))
            << (each == INVALID_POINT ? "x\n" : std::to_string(each) + "\n");
        points += "          - { name: p" + std::to_string(each) +
                  ", address: { channel: " + channel + " } }\n";
    }
    return points;
}

// What READS reads gave.
struct ReadCounts {
    std::uint64_t good = 0;
    std::uint64_t failed = 0;
    std::uint64_t values = 0;   // VALUE samples of their point's index
    std::uint64_t invalid = 0;  // DEVICE_INVALID samples
};

ReadCounts read_many(const IoHal& hal, const driver::CompiledChannel& channel,
                     driver::HalChannelState& state) {
    ReadCounts counts;
    std::array<driver::DeliveredSample, POINTS> storage{};
    for (std::uint32_t read = 0; read < READS; ++read) {
        driver::SampleSink sink(storage);
        if (hal.read_inputs(channel, state, sink) != driver::HalStatus::OK) {
            ++counts.failed;
            continue;
        }
        ++counts.good;
        for (const driver::DeliveredSample& each : sink.samples()) {
            const driver::Outcome outcome = each.sample.outcome;
            counts.values += outcome == driver::Outcome::VALUE &&
                                     each.sample.raw.number_f == each.point
                                 ? 1U
                                 : 0U;
            counts.invalid +=
                outcome == driver::Outcome::DEVICE_INVALID ? 1U : 0U;
        }
    }
    return counts;
}

// Every kind of read ran, whole and failed, and every sample was right.
::testing::AssertionResult every_read_ran(const ReadCounts& counts) {
    if (counts.good > 0 && counts.failed > 0 &&
        counts.values == counts.good * (POINTS - 1) &&
        counts.invalid == counts.good) {
        return ::testing::AssertionSuccess();
    }
    return ::testing::AssertionFailure()
           << counts.good << " good, " << counts.failed << " failed, "
           << counts.values << " values, " << counts.invalid << " invalid";
}

TEST(IioAllocation, TenThousandReadsAllocateNothing) {
    const std::optional<scada::test::TempDirectory> temp =
        scada::test::TempDirectory::create("scada-io-iio-alloc-");
    ASSERT_TRUE(temp.has_value());
    const std::filesystem::path root =
        temp ? temp->path() : std::filesystem::path("/nonexistent");
    const test::IoCompiled compiled = test::compile_io(
        test::io_tree("backend: iio, device: adc", lay_out(root)));
    ASSERT_TRUE(compiled.status.ok()) << compiled.errors;
    const driver::CompiledChannel& channel = compiled.config.channels.at(0);
    const iio::SysfsTree tree(root.string());
    const FailingReads sysfs(tree);
    const test::TestClock clock;
    const IoHal hal(clock, nullptr, sim::SimWriter::IO, nullptr, &sysfs);
    std::unique_ptr<driver::HalChannelState> state;
    ASSERT_EQ(hal.open_channel(channel, driver::OpenKind::START, state),
              driver::HalStatus::OK);

    ReadCounts counts;
    const std::uint64_t counted = allocations_on_a_thread(
        [&] { counts = read_many(hal, channel, *state); });
    EXPECT_EQ(counted, 0U);
    EXPECT_TRUE(every_read_ran(counts));
    hal.close_channel(channel, *state);
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::io
