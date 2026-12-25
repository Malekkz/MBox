// The observer's source over the tag database (configuration schemas 12.5,
// 13.5; tag database 11.4; decision D-210), against a real generation: the
// side of scada-tagd is a GenerationHost in the test process, and the
// processes that report attach through the C interface, as on a unit.

#include "scada/confcommit/tag_reports.h"

#include "commit_fixture.h"
#include "consistent_reading.h"

#include "scada/common/clock.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/tag/types.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confcommit {
namespace {

namespace fs = std::filesystem;

constexpr mode_t BASE_MODE = 02750;
constexpr std::uint32_t RING = 1024;
constexpr std::uint64_t CONFIG_TAG = 0x0123456789abcdefULL;
constexpr std::int64_t APPLIED = 1;

// tagd and two drivers, each owning its `config_id` and `config_state`.
tag::TagSet tag_set() {
    const std::uint32_t uid = ::geteuid();
    tag::TagSet set;
    for (const char* process : {"tagd", "drv-modbus", "io"}) {
        set.processes.push_back({.name = process, .uid = uid});
        set.owners.push_back({.name = process,
                              .process = process,
                              .change_ring_capacity = RING});
        const std::string prefix = std::string("sys.proc.") + process;
        set.tags.push_back({.name = prefix + ".config_id",
                            .owner = process,
                            .type = tag::TagType::UINT64});
        set.tags.push_back({.name = prefix + ".config_state",
                            .owner = process,
                            .type = tag::TagType::INT64});
    }
    return set;
}

// A context of the C interface, detached at the end.
class Context {
public:
    Context() = default;
    ~Context() { scada_tag_detach(ctx_); }
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    Context(Context&&) = delete;
    Context& operator=(Context&&) = delete;
    [[nodiscard]] scada_ctx* get() const { return ctx_; }
    [[nodiscard]] scada_ctx** out() { return &ctx_; }

private:
    scada_ctx* ctx_ = nullptr;
};

class TagReportsTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<test::TempDirectory> temp =
            test::TempDirectory::create("scada-confcommit-tag-");
        if (!temp.has_value()) {
            GTEST_FAIL() << "no temporary directory";
        }
        root_ = temp.value().path();
        temp_.emplace(std::move(temp).value());
        base_ = root_ / "base";
        fs::create_directory(base_);
        ASSERT_EQ(::chmod(base_.c_str(), BASE_MODE), 0);
    }

    // `after_write`: the host's hook after each write of `set_config`.
    void start_host(std::function<void(std::uint32_t)> after_write = nullptr) {
        std::string detail;
        Result<tag::GenerationHost> host = tag::GenerationHost::start(
            tag_set(),
            {.base_dir = base_.string(),
             .tagd_uid = ::geteuid(),
             .retain_dir = {},
             .after_config_write = std::move(after_write)},
            detail);
        ASSERT_TRUE(host.ok()) << host.status().message() << ": " << detail;
        host_ = std::make_unique<tag::GenerationHost>(std::move(host).value());
        host_->heartbeat(monotonic_ns());
    }

    // `process` attaches and reports `id` with `state`, as a service does.
    void report(Context& context, const char* process, std::uint64_t config_tag,
                std::int64_t state) const {
        const scada_attach_opts options{.base_dir = base_.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{::geteuid()}};
        ASSERT_EQ(scada_tag_attach_opts(process, &options, context.out()),
                  SCADA_OK);
        ASSERT_EQ(scada_tag_heartbeat(context.get()), SCADA_OK);
        const std::string prefix = std::string("sys.proc.") + process;
        write(context, prefix + ".config_id", SCADA_TYPE_UINT64, config_tag);
        write(context, prefix + ".config_state", SCADA_TYPE_INT64,
              static_cast<std::uint64_t>(state));
    }

    // Stops the side of scada-tagd as a crash would.
    void drop_host() { host_.reset(); }
    [[nodiscard]] tag::GenerationHost& host() { return *host_; }
    // False while `start_host` runs: its hook may run before the host is
    // there (decision D-369: a restart writes its last report again).
    [[nodiscard]] bool has_host() const { return host_ != nullptr; }

    [[nodiscard]] TagDatabasePlace place() const {
        return {.base_dir = base_.string(), .tagd_uid = ::geteuid()};
    }
    [[nodiscard]] const fs::path& root() const { return root_; }

private:
    static void write(Context& context, const std::string& name,
                      std::uint8_t type, std::uint64_t bits) {
        std::uint32_t handle = 0;
        ASSERT_EQ(scada_tag_resolve(context.get(), name.c_str(), &handle),
                  SCADA_OK);
        scada_value value{};
        value.type = type;
        value.quality = SCADA_QUALITY_GOOD;
        value.value = bits;
        ASSERT_EQ(scada_tag_write(context.get(), handle, &value), SCADA_OK);
    }

    std::optional<test::TempDirectory> temp_;
    fs::path root_;
    fs::path base_;
    std::unique_ptr<tag::GenerationHost> host_;
};

// The generation's hash is the header's: the tag set's `config_hash`.
TEST_F(TagReportsTest, TheGenerationHashIsTheTagSets) {
    start_host();
    TagReportSource reports(place());
    std::string detail;
    const Result<tag::ConfigHash> expected =
        tag::config_hash(tag_set(), detail);
    ASSERT_TRUE(expected.ok());
    std::string hex;
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned NIBBLE_BITS = 4;
    constexpr unsigned LOW_NIBBLE = 0x0FU;
    for (const std::uint8_t byte : expected.value()) {
        hex.push_back(DIGITS[byte >> NIBBLE_BITS]);
        hex.push_back(DIGITS[byte & LOW_NIBBLE]);
    }
    EXPECT_EQ(reports.generation_hash(), hex);
}

// No generation: nothing to read, no hash.
TEST_F(TagReportsTest, NoGenerationIsNothing) {
    TagReportSource reports(place());
    EXPECT_FALSE(reports.generation_hash().has_value());
    const ProcessReading reading = reports.read("io");
    EXPECT_FALSE(reading.config_id.has_value());
    EXPECT_FALSE(reading.config_state.has_value());
}

// A process's two tags as it wrote them; one that has not written reads
// as nothing; a process the tag set does not hold too.
TEST_F(TagReportsTest, AReportReadsAsWritten) {
    start_host();
    Context modbus;
    report(modbus, "drv-modbus", CONFIG_TAG, APPLIED);
    TagReportSource reports(place());
    const ProcessReading reading = reports.read("drv-modbus");
    EXPECT_EQ(reading.config_id, CONFIG_TAG);
    EXPECT_EQ(reading.config_state, APPLIED);
    const ProcessReading silent = reports.read("io");
    EXPECT_FALSE(silent.config_id.has_value());
    EXPECT_FALSE(silent.config_state.has_value());
    EXPECT_FALSE(reports.read("cmd").config_id.has_value());
}

// A process that is gone: its last value is no report.
TEST_F(TagReportsTest, ADeadOwnersValueIsNoReport) {
    start_host();
    {
        Context modbus;
        report(modbus, "drv-modbus", CONFIG_TAG, APPLIED);
    }
    TagReportSource reports(place());
    EXPECT_FALSE(reports.read("drv-modbus").config_state.has_value());
}

// The `config_id` of each reading of `readings`.
std::vector<std::optional<std::uint64_t>> ids_of(
    const std::vector<ProcessReading>& readings) {
    std::vector<std::optional<std::uint64_t>> ids;
    ids.reserve(readings.size());
    for (const ProcessReading& reading : readings) {
        ids.push_back(reading.config_id);
    }
    return ids;
}

// Decision D-369 (#136 ruling c23.1, answer Q5): scada-tagd restarts in the
// same generation while the observer of an apply waits for its report. Its
// tags are marked before it is RUNNING, so the observer never takes the
// previous life's report for this one; within the start sequence scada-tagd
// writes that report again, and the observation completes with the same
// `config_id` and state.
TEST_F(TagReportsTest,
       ATagdRestartMarksItsReportAndWritesItAgainWithinItsStart) {
    start_host();
    ASSERT_TRUE(host().set_config(CONFIG_TAG, APPLIED).ok());
    TagReportSource reports(place());
    ASSERT_EQ(reports.read("tagd").config_id, CONFIG_TAG);
    drop_host();

    std::vector<ProcessReading> during;
    start_host([&](std::uint32_t /*write*/) {
        during.push_back(reports.read("tagd"));
    });
    // The state was written first: the id still reads as no report.
    EXPECT_EQ(ids_of(during), (std::vector<std::optional<std::uint64_t>>{
                                  std::nullopt, CONFIG_TAG}));
    EXPECT_EQ(during.back().config_state, APPLIED);
    EXPECT_EQ(ids_of({reports.read("tagd")}),
              (std::vector<std::optional<std::uint64_t>>{CONFIG_TAG}));
    EXPECT_EQ(reports.read("tagd").config_state, APPLIED);
}

// The processes of a version's tag set, from its `tag-set.json`; a tag set
// that does not parse gives no processes.
TEST_F(TagReportsTest, TheProcessesComeFromTheVersionsTagSet) {
    const fs::path store_root = root() / "store";
    fs::create_directory(store_root);
    const Result<confstore::Store> store =
        confstore::Store::open(store_root.string());
    ASSERT_TRUE(store.ok());
    const Result<confstore::StoreLock> lock = confstore::StoreLock::acquire(
        store.value(), "test", std::chrono::milliseconds(0));
    ASSERT_TRUE(lock.ok());
    std::string detail;
    const Result<std::string> json = tag::write_tag_set_json(tag_set(), detail);
    ASSERT_TRUE(json.ok()) << detail;
    CommitRequest request = test_support::sample_request();
    request.tag_set = json.value();
    const StoreOwner owner{::geteuid(), ::getegid()};
    ASSERT_TRUE(commit(store.value(), lock.value(), request, owner).ok());
    TagReportSource reports(place());
    const Result<std::vector<std::string>> processes =
        reports.processes(store.value(), 1);
    ASSERT_TRUE(processes.ok()) << processes.status().message();
    EXPECT_EQ(processes.value(),
              (std::vector<std::string>{"drv-modbus", "io", "tagd"}));
    confstore::ApplyRecord applied;
    applied.version = 1;
    applied.state = confstore::ApplyState::APPLIED;
    applied.finished_ms = request.time_ms;
    ASSERT_TRUE(
        record_apply_result(store.value(), lock.value(), applied, owner).ok());
    request.tag_set = R"({"not": "a tag set"})";
    ASSERT_TRUE(commit(store.value(), lock.value(), request, owner).ok());
    EXPECT_EQ(reports.processes(store.value(), 2).status().code(),
              StatusCode::DATA_CORRUPT);
}

// A report as a pair.
struct Report {
    std::uint64_t id = 0;
    std::int64_t state = 0;

    friend bool operator==(const Report&, const Report&) = default;
};

// What one read of each tag gives at one point of the writer's sequence.
struct Snapshot {
    IdRead id;
    std::optional<std::int64_t> state;
};

// The reader of #289 against scada-tagd's writer (decision D-232),
// exhaustively: for each transition, what the two tags read before the
// report and after each of its writes, and every placement of the reader's
// three reads (id, state, id) among those points. A pass the reader takes
// is always the old report or the new one, never an id with another's
// state; reading after the last write gives the new one.
class ReaderAgainstWriter : public TagReportsTest {
protected:
    void SetUp() override {
        TagReportsTest::SetUp();
        start_host(
            [this](std::uint32_t /*write*/) { points_.push_back(snapshot()); });
        const std::string base_dir = place().base_dir;
        const scada_attach_opts options{.base_dir = base_dir.c_str(),
                                        .retain_dir = nullptr,
                                        .tagd_uid = std::int64_t{::geteuid()}};
        ASSERT_EQ(scada_tag_observe_opts(&options, observer_.out()), SCADA_OK);
        resolve();
    }

    // The writes of one report from `from` (none: never reported) after
    // `after`, every placement checked. Returns the pairs a reader of one id
    // and the state would have taken that are neither report.
    int transition(std::optional<Report> from, Report after) {
        points_.clear();
        points_.push_back(snapshot());
        EXPECT_TRUE(host().set_config(after.id, after.state).ok());
        const std::size_t count = points_.size();
        int naive_mixed = 0;
        for (std::size_t first = 0; first < count; ++first) {
            for (std::size_t middle = first; middle < count; ++middle) {
                for (std::size_t last = middle; last < count; ++last) {
                    check_pass(first, middle, last, from, after);
                    naive_mixed +=
                        naive_is_mixed(first, middle, from, after) ? 1 : 0;
                }
            }
        }
        if (from.has_value()) {
            expect_pass(0, *from);
        }
        expect_pass(count - 1, after);
        return naive_mixed;
    }

    // After a restart of scada-tagd that reuses the generation.
    void restart() {
        drop_host();
        start_host(
            [this](std::uint32_t /*write*/) { points_.push_back(snapshot()); });
        ASSERT_TRUE(host().reused());
    }

private:
    void resolve() {
        ASSERT_EQ(scada_tag_resolve(observer_.get(), "sys.proc.tagd.config_id",
                                    &id_handle_),
                  SCADA_OK);
        ASSERT_EQ(
            scada_tag_resolve(observer_.get(), "sys.proc.tagd.config_state",
                              &state_handle_),
            SCADA_OK);
    }

    // The two tags as TagReportSource reads them (`report_value`), with
    // scada-tagd's heartbeat fresh so that its owner is not down. During a
    // start the host is not there yet, and the start wrote its heartbeat.
    Snapshot snapshot() {
        if (has_host()) {
            host().heartbeat(monotonic_ns());
        }
        scada_value id_value{};
        const int id_code =
            scada_tag_read(observer_.get(), id_handle_, &id_value);
        scada_value state{};
        const int state_code =
            scada_tag_read(observer_.get(), state_handle_, &state);
        Snapshot point;
        point.id = {.value = report_value(id_code, id_value, SCADA_TYPE_UINT64),
                    .change_count = id_value.change_count};
        if (const std::optional<std::uint64_t> bits =
                report_value(state_code, state, SCADA_TYPE_INT64)) {
            point.state = std::bit_cast<std::int64_t>(*bits);
        }
        return point;
    }

    [[nodiscard]] ProcessReading pass(std::size_t first, std::size_t middle,
                                      std::size_t last) const {
        bool second = false;
        return consistent_reading(
            [&] {
                const std::size_t point = second ? last : first;
                second = true;
                return points_[point].id;
            },
            [&] { return points_[middle].state; }, 1);
    }

    void check_pass(std::size_t first, std::size_t middle, std::size_t last,
                    std::optional<Report> from, Report after) const {
        const ProcessReading reading = pass(first, middle, last);
        if (!reading.config_id.has_value()) {
            return;  // "not yet", or a state of no configuration
        }
        const Report taken{*reading.config_id,
                           reading.config_state.value_or(-1)};
        EXPECT_TRUE(taken == after || (from.has_value() && taken == *from))
            << "reads at " << first << ", " << middle << ", " << last
            << " took " << taken.id << " with " << taken.state;
    }

    void expect_pass(std::size_t point, Report expected) const {
        const ProcessReading reading = pass(point, point, point);
        EXPECT_EQ(reading.config_id, expected.id) << "at " << point;
        EXPECT_EQ(reading.config_state, expected.state) << "at " << point;
    }

    // A reader of the id and then the state, once, as before #289.
    [[nodiscard]] bool naive_is_mixed(std::size_t first, std::size_t middle,
                                      std::optional<Report> from,
                                      Report after) const {
        const std::optional<std::uint64_t>& id_value = points_[first].id.value;
        const std::optional<std::int64_t>& state = points_[middle].state;
        if (!id_value.has_value() || *id_value == 0 || !state.has_value()) {
            return false;
        }
        const Report taken{*id_value, *state};
        return !(taken == after || (from.has_value() && taken == *from));
    }

    Context observer_;
    std::uint32_t id_handle_ = 0;
    std::uint32_t state_handle_ = 0;
    std::vector<Snapshot> points_;
};

constexpr std::uint64_t ID_A = 0x0a0a0a0a0a0a0a0aULL;
constexpr std::uint64_t ID_B = 0x0b0b0b0b0b0b0b0bULL;
constexpr std::uint64_t ID_C = 0x0c0c0c0c0c0c0c0cULL;

TEST_F(ReaderAgainstWriter, EveryTransitionReadsWholeOrNotYet) {
    int naive_mixed = 0;
    // The start: never reported before.
    naive_mixed += transition(std::nullopt, {ID_A, STATE_LOADING});
    // The same id: the state alone (loaded, then refused by a later look).
    naive_mixed +=
        transition(Report{ID_A, STATE_LOADING}, {ID_A, STATE_APPLIED});
    naive_mixed +=
        transition(Report{ID_A, STATE_APPLIED}, {ID_A, STATE_REFUSED});
    // A new id applied, and one refused.
    naive_mixed +=
        transition(Report{ID_A, STATE_REFUSED}, {ID_B, STATE_APPLIED});
    naive_mixed +=
        transition(Report{ID_B, STATE_APPLIED}, {ID_C, STATE_REFUSED});
    // A recovery to an older id, and a switch back to the one before.
    naive_mixed +=
        transition(Report{ID_C, STATE_REFUSED}, {ID_A, STATE_APPLIED});
    naive_mixed +=
        transition(Report{ID_A, STATE_APPLIED}, {ID_B, STATE_APPLIED});
    // A restart that reuses the generation, then another id.
    restart();
    naive_mixed +=
        transition(Report{ID_B, STATE_APPLIED}, {ID_C, STATE_WAITING});
    // A single read of the id, then the state, would have taken a mixed
    // pair: the transitions above do reach the torn placements.
    EXPECT_GT(naive_mixed, 0);
}

}  // namespace
}  // namespace scada::confcommit
