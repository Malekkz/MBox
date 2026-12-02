// The observer's source over the tag database (configuration schemas 12.5,
// 13.5; tag database 11.4; decision D-210), against a real generation: the
// side of scada-tagd is a GenerationHost in the test process, and the
// processes that report attach through the C interface, as on a unit.

#include "scada/confcommit/tag_reports.h"

#include "commit_fixture.h"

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

#include <chrono>
#include <cstdint>
#include <filesystem>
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

    void start_host() {
        std::string detail;
        Result<tag::GenerationHost> host =
            tag::GenerationHost::start(tag_set(),
                                       {.base_dir = base_.string(),
                                        .tagd_uid = ::geteuid(),
                                        .retain_dir = {}},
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

}  // namespace
}  // namespace scada::confcommit
