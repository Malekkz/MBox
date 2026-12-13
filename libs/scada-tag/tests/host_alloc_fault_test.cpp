// GenerationHost::start and change without memory (#331, decision D-262):
// no exception leaves them, the result is ok or RESOURCE_EXHAUSTED, and the
// database directory is left consistent: before the switch of `current`
// nothing new stays, after it `current` names a whole generation.
//
// The global `operator new` of this program throws std::bad_alloc at the
// Nth allocation of the test's own thread once armed, either that one only
// (a passing shortage) or that one and every later one (memory gone). The
// tests sweep N from 0 until a call completes without reaching it. Other
// threads are not counted: the calls under test run on the caller's
// thread. In every build but the fuzz one; under AddressSanitizer with
// alloc_dealloc_mismatch off for this test (CMakeLists.txt).

#include "scada/tag/generation_host.h"

#include "attach_fixture.h"
#include "attachment.h"
#include "region_file.h"
#include "retain_file.h"
#include "temp_database.h"

#include "scada/common/clock.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"

#include <gtest/gtest.h>

#include <sys/stat.h>
#include <sys/types.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace {

// The allocations still to pass before one fails; negative when disarmed.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): the replaced allocator's switch, per thread
thread_local long countdown = -1;
thread_local bool keep_failing = false;
thread_local bool failed = false;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

void* allocate(std::size_t size) {
    if (countdown == 0) {
        failed = true;
        if (!keep_failing) {
            countdown = -1;
        }
        throw std::bad_alloc();
    }
    if (countdown > 0) {
        --countdown;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,hicpp-no-malloc,cppcoreguidelines-owning-memory,scada-banned): the replaced allocator
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) {
        throw std::bad_alloc();
    }
    return memory;
}

// Fails the allocation after `passing` more, and with `forever` every one
// after it too, on this thread.
void arm(long passing, bool forever) {
    failed = false;
    keep_failing = forever;
    countdown = passing;
}

// Disarms; true if an allocation failed since `arm`.
bool disarm() {
    countdown = -1;
    keep_failing = false;
    return failed;
}

}  // namespace

// NOLINTBEGIN(cppcoreguidelines-no-malloc,hicpp-no-malloc,misc-new-delete-overloads,readability-inconsistent-declaration-parameter-name,cppcoreguidelines-owning-memory): the replaced global allocator of this test program
void* operator new(std::size_t size) {
    return allocate(size);
}
void* operator new[](std::size_t size) {
    return allocate(size);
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

namespace {

using namespace scada::tag;
using scada::Result;
using scada::Status;
using scada::StatusCode;
using scada::tag::testing::names_in;

// More than any call under test allocates: a sweep that reaches it has
// lost its way.
constexpr long MAX_ALLOCATIONS = 100'000;

// The call a sweep makes.
enum class Call : std::uint8_t { START, CHANGE };

// One call with the fault armed: whether it reached the fault, whether it
// failed before the switch of `current`, and whether all checks held.
struct Round {
    bool reached = false;
    bool before_switch = false;
    ::testing::AssertionResult verdict = ::testing::AssertionSuccess();
};

class HostAllocFault : public scada::tag::testing::TempDatabase {
protected:
    // scada-tagd and a process `io` with one owner and one tag.
    [[nodiscard]] static TagSet tag_set() {
        TagSet set;
        set.processes = {{.name = "tagd", .uid = uid()},
                         {.name = "io", .uid = uid()}};
        set.owners = {{.name = "io",
                       .process = "io",
                       .change_ring_capacity = MIN_CHANGE_RING_CAPACITY}};
        set.tags = {{.name = "plant.level", .owner = "io"}};
        return set;
    }

    // The same with one tag more, so that a change makes a new header.
    [[nodiscard]] static TagSet changed_tag_set() {
        TagSet set = tag_set();
        set.tags.push_back({.name = "plant.flow", .owner = "io"});
        return set;
    }

    [[nodiscard]] HostOptions options() const {
        return {.base_dir = base().string(),
                .tagd_uid = uid(),
                .retain_dir = {},
                .retain_interval_ms = DEFAULT_RETAIN_INTERVAL_MS};
    }

    // Empties the base directory for the next round of a sweep.
    void clear_base() const {
        std::error_code ignored;
        for (const auto& entry :
             std::filesystem::directory_iterator(base(), ignored)) {
            std::filesystem::remove_all(entry.path(), ignored);
        }
    }

    [[nodiscard]] std::string current_target() const {
        std::error_code error;
        return std::filesystem::read_symlink(base() / "current", error)
            .string();
    }

    // Starts without a fault; null on an error.
    [[nodiscard]] std::unique_ptr<GenerationHost> started() const {
        std::string detail;
        Result<GenerationHost> host =
            GenerationHost::start(tag_set(), options(), detail);
        EXPECT_TRUE(host.ok()) << detail;
        return host.ok()
                   ? std::make_unique<GenerationHost>(std::move(host).value())
                   : nullptr;
    }

    [[nodiscard]] Round start_round(long passing, bool forever) const;
    [[nodiscard]] Round change_round(long passing, bool forever) const;
    [[nodiscard]] Round one_round(Call call, long passing, bool forever) const {
        return call == Call::START ? start_round(passing, forever)
                                   : change_round(passing, forever);
    }
    void sweep(Call call, bool forever);
};

// A failure, with what went wrong.
::testing::AssertionResult broken(const std::string& what) {
    return ::testing::AssertionFailure() << what;
}

// One start with the fault after `passing` allocations: checks that no
// exception left it, that its result is ok or RESOURCE_EXHAUSTED, that the
// base directory holds nothing new or a whole generation 1 that `current`
// names, and that the next start, with memory, runs generation 1.
Round HostAllocFault::start_round(long passing, bool forever) const {
    clear_base();
    const TagSet set = tag_set();
    const HostOptions wanted = options();
    std::string detail;
    std::optional<Result<GenerationHost>> host;
    arm(passing, forever);
    try {
        host.emplace(GenerationHost::start(set, wanted, detail));
    } catch (...) {
        static_cast<void>(disarm());
        return {.reached = true, .verdict = broken("an exception left start")};
    }
    Round round{.reached = disarm()};
    if (!round.reached) {
        round.verdict = host->ok() ? ::testing::AssertionSuccess()
                                   : broken("start failed: " + detail);
        return round;
    }
    if (!host->ok() &&
        host->status().code() != StatusCode::RESOURCE_EXHAUSTED) {
        round.verdict = broken("start gave another error: " + detail);
        return round;
    }
    host.reset();
    const std::vector<std::string> left = names_in(base());
    const std::vector<std::string> whole{"current", "gen-1"};
    if (!left.empty() && left != whole) {
        round.verdict = broken(std::to_string(left.size()) + " names left");
        return round;
    }
    round.before_switch = left.empty();
    const std::unique_ptr<GenerationHost> again = started();
    if (again == nullptr || again->generation() != 1U ||
        current_target() != "gen-1") {
        round.verdict = broken("the next start does not run generation 1");
    }
    return round;
}

// One change from generation 1 with the fault after `passing` allocations:
// checks that no exception left it; that a failed change is
// RESOURCE_EXHAUSTED and leaves this host, `current` and the base directory
// as they were (D-228), and that a change that succeeded stands; and that
// the next change, with memory, succeeds.
Round HostAllocFault::change_round(long passing, bool forever) const {
    clear_base();
    const std::unique_ptr<GenerationHost> host = started();
    if (host == nullptr) {
        return {.reached = true, .verdict = broken("no start")};
    }
    const TagSet changed = changed_tag_set();
    std::string detail;
    Status status;
    arm(passing, forever);
    try {
        status = host->change(changed, detail);
    } catch (...) {
        static_cast<void>(disarm());
        return {.reached = true, .verdict = broken("an exception left change")};
    }
    Round round{.reached = disarm(), .before_switch = !status.ok()};
    const std::uint64_t expected = status.ok() ? 2U : 1U;
    if (!status.ok() && status.code() != StatusCode::RESOURCE_EXHAUSTED) {
        round.verdict = broken("change gave another error: " + detail);
    } else if (!round.reached && !status.ok()) {
        round.verdict = broken("change failed: " + detail);
    } else if (host->generation() != expected ||
               current_target() != generation_dir_name(expected)) {
        round.verdict =
            broken("generation " + std::to_string(host->generation()) +
                   ", current " + current_target());
    } else if (!status.ok() && names_in(base()) != std::vector<std::string>{
                                                       "current", "gen-1"}) {
        round.verdict = broken("something of the new generation stays");
    } else {
        std::string again;
        if (!host->change(changed_tag_set(), again).ok() ||
            host->generation() != expected + 1) {
            round.verdict = broken("the next change failed: " + again);
        }
    }
    return round;
}

// Runs `call` with the fault after 0, 1, 2, ... allocations until a call
// no longer reaches it. The sweep must meet failures on both sides of the
// switch of `current`.
void HostAllocFault::sweep(Call call, bool forever) {
    int before = 0;
    int after = 0;
    for (long passing = 0; passing < MAX_ALLOCATIONS; ++passing) {
        const Round done = one_round(call, passing, forever);
        ASSERT_TRUE(done.verdict)
            << "fault after " << passing << " allocations";
        if (!done.reached) {
            EXPECT_TRUE(before > 0 && after > 0)
                << before << " failures before the switch, " << after
                << " after it";
            return;
        }
        ++(done.before_switch ? before : after);
    }
    FAIL() << "more than " << MAX_ALLOCATIONS << " allocations";
}

TEST_F(HostAllocFault, StartSurvivesOneFailedAllocation) {
    sweep(Call::START, /*forever=*/false);
}

TEST_F(HostAllocFault, StartSurvivesMemoryRunningOut) {
    sweep(Call::START, /*forever=*/true);
}

TEST_F(HostAllocFault, ChangeSurvivesOneFailedAllocation) {
    sweep(Call::CHANGE, /*forever=*/false);
}

TEST_F(HostAllocFault, ChangeSurvivesMemoryRunningOut) {
    sweep(Call::CHANGE, /*forever=*/true);
}

// --- Retained values across a change that runs out of memory ------------

constexpr mode_t RETAIN_DIR_MODE = 02750;
constexpr std::int64_t CHECK_NS = 250'000'000;
// Checks after the change: enough for the FINAL file and the removal that
// follows it, with the watches tried again at the first.
constexpr int ROUNDS = 6;
constexpr std::uint64_t MODE_BEFORE = 2;
constexpr std::uint64_t MODE_AFTER = 3;
constexpr std::uint64_t MODE_NEW = 4;

using Attached = std::unique_ptr<Attachment>;

// `io` writes a RETAIN tag in generation 1; a change makes generation 2,
// with the fault after N allocations; then `io` writes again in
// generation 1, now retired, and leaves it. Whatever the change could not
// do for want of memory, the checks after it must still write `io`'s FINAL
// file with the last value and remove generation 1 (#331, review of PR 343;
// tag database contract 11.3, step 3).
class HostAllocRetain : public scada::tag::testing::AttachFixture {
protected:
    void SetUp() override {
        AttachFixture::SetUp();
        retain_ = root() / "retain";
        ASSERT_EQ(
            ::mkdir(retain_.c_str(), scada::tag::testing::PRIVATE_DIR_MODE), 0);
        ASSERT_EQ(::chmod(retain_.c_str(), RETAIN_DIR_MODE), 0);
        use_retain_dir(retain_.string());
    }

    [[nodiscard]] static TagSet retained_set() {
        TagSet set = tag_set();
        set.tags = {{.name = "plant.mode",
                     .owner = "io",
                     .type = TagType::INT64,
                     .retain = true,
                     .retain_now = true}};
        return set;
    }

    [[nodiscard]] static TagSet changed_set() {
        TagSet set = retained_set();
        set.tags.push_back(
            {.name = "plant.extra", .owner = "io", .type = TagType::BOOL});
        return set;
    }

    // A second change: one tag more again.
    [[nodiscard]] static TagSet changed_again_set() {
        TagSet set = changed_set();
        set.tags.push_back(
            {.name = "plant.other", .owner = "io", .type = TagType::BOOL});
        return set;
    }

    // `wait_ns`: the longest wait for FINAL retain files; 0, the library's.
    [[nodiscard]] Attached attached(std::string_view process = "io",
                                    std::int64_t wait_ns = 0) const {
        std::string detail;
        Result<Attached> result =
            Attachment::attach(process,
                               {.base_dir = base().string(),
                                .retain_dir = retain_.string(),
                                .tagd_uid = uid(),
                                .retain_final_wait_ns = wait_ns},
                               detail);
        return result.ok() ? std::move(result).value() : nullptr;
    }

    [[nodiscard]] static bool write_mode(Attachment& feeder,
                                         std::uint64_t value) {
        std::uint32_t handle = SCADA_INVALID_HANDLE;
        if (feeder.resolve("plant.mode", handle) != SCADA_OK) {
            return false;
        }
        scada_value written{};
        written.type = SCADA_TYPE_INT64;
        written.quality = SCADA_QUALITY_GOOD;
        written.value = value;
        written.source_time_ns = static_cast<std::int64_t>(value) + 1;
        return feeder.write(handle, written) == SCADA_OK;
    }

    // A check, and the writes it started.
    // One check and the write it starts; keeps the highest count of failed
    // retain watches a report gave, which scada-tagd logs (D-277).
    void round(std::int64_t now) {
        const CheckReport report = host().check(now);
        watch_failures_seen_ =
            std::max(watch_failures_seen_, report.retain_watch_failures);
        static_cast<void>(host().wait_retained_written());
    }

    // `io`'s retain file: from `generation`, FINAL or not, holding `value`.
    [[nodiscard]] ::testing::AssertionResult file_holds(
        std::uint64_t generation, bool final, std::uint64_t value) const {
        const scada::Fd directory =
            scada::tag::testing::open_directory(retain_);
        std::string detail;
        const Result<RetainFile> file = read_retain_file(
            directory.get(), retain_file_name("io"), uid(), detail);
        if (!file.ok()) {
            return broken("no retain file: " + detail);
        }
        const RetainedValue* mode = find_retained(file.value(), "plant.mode");
        if (file.value().final != final ||
            file.value().source.generation != generation || mode == nullptr ||
            mode->value != value) {
            return broken("the retain file is from generation " +
                          std::to_string(file.value().source.generation) +
                          (file.value().final ? ", FINAL" : "") +
                          ", plant.mode " +
                          (mode == nullptr ? std::string("none")
                                           : std::to_string(mode->value)));
        }
        return ::testing::AssertionSuccess();
    }

    // The retain file of `owner` holds `value`.
    [[nodiscard]] ::testing::AssertionResult file_value_is(
        std::uint64_t value, std::string_view owner = "io") const {
        const scada::Fd directory =
            scada::tag::testing::open_directory(retain_);
        std::string detail;
        const Result<RetainFile> file = read_retain_file(
            directory.get(), retain_file_name(owner), uid(), detail);
        if (!file.ok()) {
            return broken("no retain file: " + detail);
        }
        const RetainedValue* mode = find_retained(file.value(), "plant.mode");
        if (mode == nullptr || mode->value != value) {
            return broken("plant.mode on file is " +
                          (mode == nullptr ? std::string("none")
                                           : std::to_string(mode->value)));
        }
        return ::testing::AssertionSuccess();
    }

    // Checks `ROUNDS` times from `now` on; the time after the last.
    std::int64_t rounds(std::int64_t now) {
        for (int i = 0; i < ROUNDS; ++i) {
            now += CHECK_NS;
            round(now);
        }
        return now;
    }

    void clear() const {
        std::error_code ignored;
        for (const std::filesystem::path& directory : {base(), retain_}) {
            for (const auto& entry :
                 std::filesystem::directory_iterator(directory, ignored)) {
                std::filesystem::remove_all(entry.path(), ignored);
            }
        }
    }

    [[nodiscard]] Round change_round(long passing, bool forever, bool twice);
    [[nodiscard]] ::testing::AssertionResult after_change(
        Attached feeder, std::int64_t now, std::uint64_t current);
    [[nodiscard]] Round check_round(long passing, bool forever);
    [[nodiscard]] Round flush_round(long passing, bool forever);
    void sweep_flush(bool forever);
    void sweep(bool forever, bool twice);
    void sweep_check(bool forever);

    // At the end of a change sweep: some round failed after the switch, and
    // a failed watch reached the check reports, where scada-tagd logs it
    // (D-277).
    [[nodiscard]] ::testing::AssertionResult faults_after_the_switch(
        int after) const {
        if (after == 0) {
            return broken("no fault after the switch");
        }
        if (watch_failures_seen_ == 0) {
            return broken("no check report counted a failed retain watch");
        }
        return ::testing::AssertionSuccess();
    }

private:
    std::filesystem::path retain_;
    std::uint64_t watch_failures_seen_ = 0;
};

// One change with the fault after `passing` allocations, and with `twice`
// a second one, without a fault, before any check: what the first left
// to retry passes to the host of the second.
Round HostAllocRetain::change_round(long passing, bool forever, bool twice) {
    clear();
    start_host(retained_set());
    Attached feeder = attached();
    if (feeder == nullptr || !write_mode(*feeder, MODE_BEFORE)) {
        return {.reached = true, .verdict = broken("no io")};
    }
    const std::int64_t now = scada::monotonic_ns();
    round(now);
    const TagSet changed = changed_set();
    std::string detail;
    Status status;
    arm(passing, forever);
    try {
        status = host().change(changed, detail);
    } catch (...) {
        static_cast<void>(disarm());
        return {.reached = true, .verdict = broken("an exception left change")};
    }
    Round done{.reached = disarm(), .before_switch = !status.ok()};
    if (!status.ok()) {
        // Before the switch: covered by HostAllocFault.
        drop_host();
        return done;
    }
    if (twice && !host().change(changed_again_set(), detail).ok()) {
        done.verdict = broken("the second change failed: " + detail);
        drop_host();
        return done;
    }
    done.verdict = after_change(std::move(feeder), now, twice ? 3U : 2U);
    drop_host();
    return done;
}

// After the change to `current`: `io` writes again in generation 1 and
// leaves it. Generation 1 (and 2, if retired too) must be removed, `io`'s
// file must be generation 1's FINAL one with the last value; then `io`
// attaches to `current` and writes, and that must reach its file.
::testing::AssertionResult HostAllocRetain::after_change(
    Attached feeder, std::int64_t now, std::uint64_t current) {
    // Changed after the last write: only the FINAL file can have it.
    if (!write_mode(*feeder, MODE_AFTER)) {
        return broken("no write in generation 1");
    }
    feeder.reset();  // leaves generation 1
    now = rounds(now);
    for (std::uint64_t retired = 1; retired < current; ++retired) {
        if (std::filesystem::exists(generation_dir(retired))) {
            return broken("generation " + std::to_string(retired) +
                          " was not removed");
        }
    }
    // FINAL with the last value, from generation 1 or, after two changes,
    // from generation 2, which `io` never attached and which is finished
    // with the values carried: whichever of the retired ones finished last.
    ::testing::AssertionResult final = file_holds(1U, true, MODE_AFTER);
    for (std::uint64_t retired = 2; !final && retired < current; ++retired) {
        final = file_holds(retired, true, MODE_AFTER);
    }
    if (!final) {
        return final;
    }
    // The new generation's values reach the disk: its watch was made.
    const Attached again = attached();
    if (again == nullptr || !write_mode(*again, MODE_NEW)) {
        return broken("no write in the new generation");
    }
    static_cast<void>(rounds(now));
    // The value only: a FINAL file stays marked FINAL, with its source,
    // when later values are written (RetainKeeper's design, D-45).
    return file_value_is(MODE_NEW);
}

// One check with the fault after `passing` allocations, while `io` runs:
// no exception leaves it, and the checks after it, with memory, still
// write `io`'s value.
Round HostAllocRetain::check_round(long passing, bool forever) {
    clear();
    start_host(retained_set());
    const Attached feeder = attached();
    if (feeder == nullptr || !write_mode(*feeder, MODE_BEFORE)) {
        return {.reached = true, .verdict = broken("no io")};
    }
    const std::int64_t now = scada::monotonic_ns();
    CheckReport report;
    arm(passing, forever);
    try {
        report = host().check(now);
    } catch (...) {
        static_cast<void>(disarm());
        return {.reached = true, .verdict = broken("an exception left check")};
    }
    Round done{.reached = disarm()};
    done.before_switch = report.out_of_memory;
    static_cast<void>(host().wait_retained_written());
    static_cast<void>(rounds(now));
    done.verdict = file_holds(1U, false, MODE_BEFORE);
    drop_host();
    return done;
}

void HostAllocRetain::sweep(bool forever, bool twice) {
    int after = 0;
    for (long passing = 0; passing < MAX_ALLOCATIONS; ++passing) {
        const Round done = change_round(passing, forever, twice);
        ASSERT_TRUE(done.verdict)
            << "fault after " << passing << " allocations";
        if (!done.reached) {
            EXPECT_TRUE(faults_after_the_switch(after));
            return;
        }
        after += done.before_switch ? 0 : 1;
    }
    FAIL() << "more than " << MAX_ALLOCATIONS << " allocations";
}

void HostAllocRetain::sweep_check(bool forever) {
    int refused = 0;
    for (long passing = 0; passing < MAX_ALLOCATIONS; ++passing) {
        const Round done = check_round(passing, forever);
        ASSERT_TRUE(done.verdict)
            << "fault after " << passing << " allocations";
        if (!done.reached) {
            EXPECT_GT(refused, 0) << "no check reported out_of_memory";
            return;
        }
        refused += done.before_switch ? 1 : 0;
    }
    FAIL() << "more than " << MAX_ALLOCATIONS << " allocations";
}

TEST_F(HostAllocRetain, ARetiredGenerationIsFinishedAfterOneFailedAllocation) {
    sweep(/*forever=*/false, /*twice=*/false);
}

TEST_F(HostAllocRetain, ARetiredGenerationIsFinishedAfterMemoryRanOut) {
    sweep(/*forever=*/true, /*twice=*/false);
}

TEST_F(HostAllocRetain, ARetryPassesToTheHostOfASecondChange) {
    sweep(/*forever=*/false, /*twice=*/true);
}

TEST_F(HostAllocRetain, ARetryPassesOnAfterMemoryRanOut) {
    sweep(/*forever=*/true, /*twice=*/true);
}

// One change with the fault after `passing` allocations; then `io`
// attaches to generation 2 and writes, and scada-tagd stops cleanly before
// any check: the stop's flush must write that value, a watch the change
// could not make being made first.
Round HostAllocRetain::flush_round(long passing, bool forever) {
    clear();
    start_host(retained_set());
    Attached feeder = attached();
    if (feeder == nullptr || !write_mode(*feeder, MODE_BEFORE)) {
        return {.reached = true, .verdict = broken("no io")};
    }
    round(scada::monotonic_ns());
    feeder.reset();
    const TagSet changed = changed_set();
    std::string detail;
    Status status;
    arm(passing, forever);
    try {
        status = host().change(changed, detail);
    } catch (...) {
        static_cast<void>(disarm());
        return {.reached = true, .verdict = broken("an exception left change")};
    }
    Round done{.reached = disarm(), .before_switch = !status.ok()};
    if (status.ok()) {
        // No check runs, so no FINAL file comes: a short wait for it.
        constexpr std::int64_t NO_FINAL_WAIT_NS = 1'000'000;
        const Attached again = attached("io", NO_FINAL_WAIT_NS);
        if (again == nullptr || !write_mode(*again, MODE_NEW)) {
            done.verdict = broken("no write in generation 2");
        } else {
            static_cast<void>(host().flush_retained());
            done.verdict = file_value_is(MODE_NEW);
        }
    }
    drop_host();
    return done;
}

void HostAllocRetain::sweep_flush(bool forever) {
    int after = 0;
    for (long passing = 0; passing < MAX_ALLOCATIONS; ++passing) {
        const Round done = flush_round(passing, forever);
        ASSERT_TRUE(done.verdict)
            << "fault after " << passing << " allocations";
        if (!done.reached) {
            EXPECT_GT(after, 0) << "no fault after the switch";
            return;
        }
        after += done.before_switch ? 0 : 1;
    }
    FAIL() << "more than " << MAX_ALLOCATIONS << " allocations";
}

// The stop and check sweeps as a suite of their own, so that they are a
// CTest test of their own (decision D-279, PR 373: the whole binary took
// 69 s against its 60 s limit on a loaded host).
class HostAllocStop : public HostAllocRetain {};

TEST_F(HostAllocStop, AStopBeforeTheFirstCheckWritesTheNewGeneration) {
    sweep_flush(/*forever=*/false);
}

TEST_F(HostAllocStop, AStopAfterMemoryRanOutWritesTheNewGeneration) {
    sweep_flush(/*forever=*/true);
}

TEST_F(HostAllocStop, ACheckOutOfMemoryReportsItAndThrowsNothing) {
    sweep_check(/*forever=*/false);
}

TEST_F(HostAllocStop, ACheckAfterMemoryRanOutThrowsNothing) {
    sweep_check(/*forever=*/true);
}

}  // namespace
