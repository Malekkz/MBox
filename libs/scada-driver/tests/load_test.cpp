// The load of a generation's configuration (load.h; slice 8a-3a): the
// version of the generation from a store written in a temporary directory,
// its expanded file written by `scada-conf`'s writer, each outcome and the
// start log.

#include "scada/driver/load.h"
#include "compile_fixture.h"
#include "running_config.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/names.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/zone_table.h"
#include "scada/tag/scada_tag.h"
#include "scada/test/temp_directory.h"
#include "stop_step.h"
#include "test_hal.h"
#include "test_protocol.h"
#include "tzif_builder.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace scada::driver {
namespace {

namespace fs = std::filesystem;
using confstore::VersionNumber;

constexpr std::string_view PROCESS = "drv-modbus";
constexpr std::size_t DIGEST_HEX = 64;
constexpr std::int64_t SOME_TIME_MS = 1'700'000'000'000;
constexpr std::int64_t TEN_SECONDS_NS = 10'000'000'000;
constexpr std::int64_t THIRTY_SECONDS_NS = 30'000'000'000;
constexpr std::int64_t HALF_SECOND_NS = 500'000'000;
constexpr std::size_t LENGTH_BYTES = 8;
constexpr std::size_t BITS_PER_BYTE = 8;
constexpr std::size_t BYTE_MASK = 0xFFU;
constexpr unsigned HEX_BITS = 4;
constexpr std::uint8_t LOW_NIBBLE = 0x0FU;

// Each a full 64-digit digest (CS 12.7, 12.8).
constexpr std::string_view ID_A =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr std::string_view ID_B =
    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr std::string_view HASH_1 =
    "1111111111111111111111111111111111111111111111111111111111111111";
constexpr std::string_view HASH_2 =
    "2222222222222222222222222222222222222222222222222222222222222222";
static_assert(ID_A.size() == DIGEST_HEX && HASH_2.size() == DIGEST_HEX);

constexpr std::string_view ONE_POINT =
    "          - { name: p, address: { table: holding, register: 1, type: "
    "uint16 } }\n";

void write_text(const fs::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    ASSERT_TRUE(out.good()) << path;
}

std::string field(const StartRecord& record, std::string_view name) {
    for (const auto& [key, value] : record.fields) {
        if (key == name) {
            return value;
        }
    }
    return "<none>";
}

// TZDIR as the caller had it, back after the test (the review of PR 252,
// N1).
class KeepTzdir {
public:
    KeepTzdir() {
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the unit tests run on one thread
        const char* value = std::getenv("TZDIR");
        if (value != nullptr) {
            saved_ = value;
        }
    }
    ~KeepTzdir() {
        // NOLINTBEGIN(concurrency-mt-unsafe): the unit tests run on one thread
        if (saved_) {
            ::setenv("TZDIR", saved_->c_str(), 1);
        } else {
            ::unsetenv("TZDIR");
        }
        // NOLINTEND(concurrency-mt-unsafe)
    }
    KeepTzdir(const KeepTzdir&) = delete;
    KeepTzdir& operator=(const KeepTzdir&) = delete;
    KeepTzdir(KeepTzdir&&) = delete;
    KeepTzdir& operator=(KeepTzdir&&) = delete;

private:
    std::optional<std::string> saved_;
};

// The expanded file of `yaml` with `config_id` and `config_hash`, as
// `scada-conf` writes it.
std::string expanded_text(std::string_view yaml, std::string_view config_id,
                          std::string_view config_hash) {
    std::optional<conf::ExpandedConfig> file = test::expanded_of(yaml);
    if (!file) {
        return {};
    }
    file->config_id = std::string(config_id);
    file->config_hash = std::string(config_hash);
    // Each output's authority entry is placed where `scada-conf` found it;
    // the fixture leaves the place empty.
    for (conf::OutputAuthority& authority : file->authority) {
        authority.at.file = file->tree.document.files().front();
        authority.at.line = 1;
        authority.at.column = 1;
    }
    // As `scada-conf` writes them; the fixture leaves them empty.
    file->process_settings.generation_change_limit = "5s";
    file->process_settings.control_attach_grace = "60s";
    EXPECT_TRUE(
        conf::resolve_process_settings(file->process_settings, file->process));
    const Result<std::string> text = conf::write_expanded_config(*file);
    EXPECT_TRUE(text.ok()) << text.status().message();
    return text.ok() ? text.value() : std::string();
}

class LoadStore : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<scada::test::TempDirectory> temp =
            scada::test::TempDirectory::create("scada-driver-load-");
        if (!temp.has_value()) {
            GTEST_FAIL() << "no temporary directory";
        }
        root_ = temp.value().path();
        temp_.emplace(std::move(temp).value());
        fs::create_directory(root_ / "versions");
    }

    // `versions/<n>` with its meta.json and, unless `expanded` is nothing,
    // the process's expanded file.
    void add_version(VersionNumber number, std::string_view config_id,
                     std::string_view config_hash,
                     std::optional<std::string> expanded) {
        const fs::path dir =
            root_ / "versions" / confstore::version_name(number);
        fs::create_directories(dir / "expanded");
        confstore::Meta meta;
        meta.version = number;
        meta.author = {0, "root"};
        meta.time_ms = SOME_TIME_MS;
        meta.config_id = std::string(config_id);
        meta.config_hash = std::string(config_hash);
        meta.expanded_format = "1";
        const Result<std::string> text = confstore::write_meta(meta);
        ASSERT_TRUE(text.ok());
        write_text(dir / "meta.json", text.value());
        if (expanded) {
            write_text(dir / confstore::expanded_file_path(PROCESS), *expanded);
        }
    }

    void set_active(VersionNumber number) {
        const fs::path temporary = root_ / "active.tmp";
        fs::create_symlink(confstore::link_target(number), temporary);
        fs::rename(temporary, root_ / "active");
    }

    [[nodiscard]] confstore::Store store() const {
        Result<confstore::Store> opened =
            confstore::Store::open(root_.string());
        if (!opened.ok()) {
            std::abort();  // a fixture that cannot open its own directory
        }
        return std::move(opened).value();
    }

    [[nodiscard]] Loaded load(std::string_view config_hash,
                              const ZoneSource& zones) const {
        const test::TestProtocol protocol;
        return load_generation(store(), PROCESS, config_hash, protocol, zones);
    }

    [[nodiscard]] Loaded load(std::string_view config_hash) const {
        const DirectoryZones zones(root_.string());
        return load(config_hash, zones);
    }

    [[nodiscard]] const fs::path& root() const { return root_; }

private:
    std::optional<scada::test::TempDirectory> temp_;
    fs::path root_;
};

TEST_F(LoadStore, TheActiveVersionOfTheGenerationIsLoaded) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT), ID_A, HASH_1));
    set_active(1);
    const Loaded loaded = load(HASH_1);
    ASSERT_EQ(loaded.outcome, LoadOutcome::LOADED) << loaded.reason;
    ASSERT_NE(loaded.config, nullptr);
    EXPECT_EQ(loaded.version, 1U);
    EXPECT_EQ(loaded.config->config_id, ID_A);
    EXPECT_EQ(loaded.config->config_hash, HASH_1);
    ASSERT_EQ(loaded.config->channels.size(), 1U);
    EXPECT_EQ(loaded.config->channels[0].devices.at(0).points.size(), 1U);
}

// The generation still running after `active` moved on keeps its own
// version (CS 13.5).
TEST_F(LoadStore, AnOlderGenerationLoadsItsOwnVersion) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT), ID_A, HASH_1));
    add_version(2, ID_B, HASH_2,
                expanded_text(test::one_device(ONE_POINT), ID_B, HASH_2));
    set_active(2);
    const Loaded loaded = load(HASH_1);
    ASSERT_EQ(loaded.outcome, LoadOutcome::LOADED) << loaded.reason;
    EXPECT_EQ(loaded.version, 1U);
    EXPECT_EQ(loaded.config->config_id, ID_A);
}

TEST_F(LoadStore, NoVersionOfTheGenerationIsNoMatch) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT), ID_A, HASH_1));
    set_active(1);
    const Loaded loaded = load(HASH_2);
    EXPECT_EQ(loaded.outcome, LoadOutcome::NO_MATCH);
    EXPECT_EQ(loaded.config, nullptr);
    EXPECT_EQ(loaded.version, 0U);
    EXPECT_TRUE(loaded.config_id.empty());
    EXPECT_EQ(
        refused_records(loaded).at(0).fields.at(1),
        (std::pair<std::string, std::string>{"CASE", "no_matching_version"}));
}

// A version that does not hold what it promises is damaged, with the
// config_id of its meta.json for the record (Q3).
TEST_F(LoadStore, AVersionWithoutTheFileIsDamaged) {
    add_version(1, ID_A, HASH_1, std::nullopt);
    set_active(1);
    const Loaded loaded = load(HASH_1);
    EXPECT_EQ(loaded.outcome, LoadOutcome::DAMAGED);
    EXPECT_EQ(loaded.version, 1U);
    EXPECT_EQ(loaded.config_id, ID_A);
    EXPECT_NE(loaded.reason.find("expanded/drv-modbus.json"), std::string::npos)
        << loaded.reason;
}

TEST_F(LoadStore, MetaAndFileOfAnotherConfigIdAreDamaged) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT), ID_B, HASH_1));
    set_active(1);
    const Loaded loaded = load(HASH_1);
    EXPECT_EQ(loaded.outcome, LoadOutcome::DAMAGED);
    EXPECT_NE(loaded.reason.find("config_id"), std::string::npos)
        << loaded.reason;
}

TEST_F(LoadStore, AFileOfAnotherGenerationIsDamaged) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT), ID_A, HASH_2));
    set_active(1);
    const Loaded loaded = load(HASH_1);
    EXPECT_EQ(loaded.outcome, LoadOutcome::DAMAGED);
    EXPECT_NE(loaded.reason.find("another generation"), std::string::npos)
        << loaded.reason;
}

TEST_F(LoadStore, AFileTheReaderRefusesIsDamaged) {
    add_version(1, ID_A, HASH_1, std::string(R"({"format": "scada-exp)"));
    set_active(1);
    const Loaded loaded = load(HASH_1);
    EXPECT_EQ(loaded.outcome, LoadOutcome::DAMAGED);
    EXPECT_NE(loaded.reason.find("refused at byte"), std::string::npos)
        << loaded.reason;
    EXPECT_EQ(refused_records(loaded).at(0).fields.at(1).second,
              "damaged_version");
}

// A version written before configuration schemas 0.69 has fail-safe
// entries without the latch's three fields. The driver refuses it, and the
// start's ERROR names the missing key and the remedy (D-401): commit again
// right after the upgrade.
TEST_F(LoadStore, AVersionWithoutTheLatchFieldsNamesTheRemedy) {
    std::string text = expanded_text(
        test::one_device(ONE_POINT) +
            "outputs:\n"
            "  - { name: o1, area: a, safe_state: 0, kind: setpoint, "
            "target: d1.p, no_feedback: true }\n",
        ID_A, HASH_1);
    constexpr std::string_view LATCH = R"(,"0","10m","30m"])";
    const std::size_t latch_at = text.find(LATCH);
    ASSERT_NE(latch_at, std::string::npos) << text;
    text.replace(latch_at, LATCH.size(), "]");
    add_version(1, ID_A, HASH_1, text);
    set_active(1);
    const Loaded loaded = load(HASH_1);
    EXPECT_EQ(loaded.outcome, LoadOutcome::DAMAGED);
    const std::vector<StartRecord> records = refused_records(loaded);
    ASSERT_FALSE(records.empty());
    EXPECT_EQ(records[0].level, LogLevel::ERROR);
    for (const std::string_view words :
         {std::string_view("a fail_safe entry has no latch_after"),
          std::string_view("commit the tree again right after the upgrade"),
          std::string_view("outputs stay at their on_shutdown")}) {
        EXPECT_NE(records[0].message.find(words), std::string::npos)
            << records[0].message;
    }
}

// A link at the file's path is never followed: the version is damaged
// (the review of PR 252, S3).
TEST_F(LoadStore, ALinkAtTheFileIsDamaged) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT), ID_A, HASH_1));
    const fs::path dir = root() / "versions" / confstore::version_name(1);
    fs::rename(dir / confstore::expanded_file_path(PROCESS),
               dir / "expanded" / "real.json");
    fs::create_symlink("real.json",
                       dir / confstore::expanded_file_path(PROCESS));
    set_active(1);
    const Loaded loaded = load(HASH_1);
    EXPECT_EQ(loaded.outcome, LoadOutcome::DAMAGED);
    EXPECT_EQ(loaded.config, nullptr);
    EXPECT_EQ(loaded.version, 1U);
    EXPECT_NE(loaded.reason.find("cannot be opened"), std::string::npos)
        << loaded.reason;
    const Result<bool> has = active_has_file(store(), PROCESS);
    EXPECT_EQ(has.status().code(), StatusCode::DATA_CORRUPT);
}

// The held file loads as version 1 of ID_A, `size` bytes.
::testing::AssertionResult loads_version_1(const HeldFile& held,
                                           std::uintmax_t size,
                                           const std::string& zone_dir) {
    const test::TestProtocol protocol;
    const DirectoryZones zones(zone_dir);
    const Loaded loaded = load_held(held, PROCESS, protocol, zones);
    if (loaded.outcome != LoadOutcome::LOADED || loaded.config == nullptr) {
        return ::testing::AssertionFailure() << loaded.reason;
    }
    if (loaded.version != 1U || loaded.config->config_id != ID_A ||
        loaded.file_bytes != size) {
        return ::testing::AssertionFailure()
               << "version " << loaded.version << ", "
               << loaded.config->config_id << ", " << loaded.file_bytes
               << " bytes";
    }
    return ::testing::AssertionSuccess();
}

// D-223 (C++ note on PR 277): the running version's file, held, carries its
// version's identity and size, and loads from the descriptor alone once
// the version is gone (retention), twice alike: each load reads from the
// start.
TEST_F(LoadStore, AHeldFileLoadsAfterItsVersionIsRemoved) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT), ID_A, HASH_1));
    const fs::path file = root() / "versions" / confstore::version_name(1) /
                          confstore::expanded_file_path(PROCESS);
    const std::uintmax_t size = fs::file_size(file);
    Result<HeldFile> held = hold_version_file(store(), 1, PROCESS);
    ASSERT_TRUE(held.ok()) << held.status().message();
    EXPECT_EQ(held.value().version, 1U);
    EXPECT_EQ(held.value().config_id, ID_A);
    EXPECT_EQ(held.value().config_hash, HASH_1);
    EXPECT_EQ(held.value().bytes, size);
    fs::remove_all(root() / "versions" / confstore::version_name(1));
    EXPECT_TRUE(loads_version_1(held.value(), size, root().string()));
    // From the start again.
    EXPECT_TRUE(loads_version_1(held.value(), size, root().string()));
}

// A held file whose own `config_id` is not its version's is damaged, as
// the store's load finds it.
TEST_F(LoadStore, AHeldFileOfAnotherConfigIdIsDamaged) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT), ID_B, HASH_1));
    Result<HeldFile> held = hold_version_file(store(), 1, PROCESS);
    ASSERT_TRUE(held.ok()) << held.status().message();
    const test::TestProtocol protocol;
    const DirectoryZones zones(root().string());
    const Loaded loaded = load_held(held.value(), PROCESS, protocol, zones);
    EXPECT_EQ(loaded.outcome, LoadOutcome::DAMAGED) << loaded.reason;
    EXPECT_EQ(loaded.config, nullptr);
}

// The file is held beneath its version, never through a link, and a
// version or file that is not there cannot be held.
TEST_F(LoadStore, OnlyAVersionsOwnFileIsHeld) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT), ID_A, HASH_1));
    const fs::path dir = root() / "versions" / confstore::version_name(1);
    fs::rename(dir / confstore::expanded_file_path(PROCESS),
               dir / "expanded" / "real.json");
    fs::create_symlink("real.json",
                       dir / confstore::expanded_file_path(PROCESS));
    // ELOOP: no regular file; ENOENT: no file (the review of PR 429).
    EXPECT_EQ(hold_version_file(store(), 1, PROCESS).status().code(),
              StatusCode::DATA_CORRUPT);
    add_version(2, ID_B, HASH_2, std::nullopt);
    EXPECT_EQ(hold_version_file(store(), 2, PROCESS).status().code(),
              StatusCode::NOT_FOUND);
    EXPECT_FALSE(hold_version_file(store(), 3, PROCESS).ok());
}

// Whether the hold's open failing with `error` passes, and whether the
// load's does (it is then UNREADABLE).
bool hold_open_passes(int error) {
    const StatusCode code = hold_open_status(error).code();
    return code == StatusCode::IO_ERROR ||
           code == StatusCode::RESOURCE_EXHAUSTED;
}

bool load_open_passes(int error) {
    return open_failure(error, "expanded/p.json").outcome ==
           LoadOutcome::UNREADABLE;
}

// The messages the hold's failed opens give, as the load's do.
void expect_hold_open_messages() {
    EXPECT_EQ(hold_open_status(ENOMEM).message(), "out of memory");
    EXPECT_EQ(hold_open_status(EMFILE).message(), "no file descriptor is free");
    EXPECT_TRUE(hold_open_status(EACCES).message().starts_with("permissions"));
}

// The review of PR 429 (D-292, 12A): a hold that cannot open its file is
// classified as the load's open is, so that what passes for a load passes
// for the hold of the running file: EIO is an I/O error, no memory and no
// descriptor are exhaustion; EACCES, ENOENT, ELOOP and anything else are
// not. Before, every failed open was NOT_FOUND.
TEST(HoldOpenStatus, AsTheLoadsOpenFailure) {
    struct Case {
        int error;
        StatusCode code;
    };
    for (const Case& expected : std::to_array<Case>({
             {EIO, StatusCode::IO_ERROR},
             {ENOMEM, StatusCode::RESOURCE_EXHAUSTED},
             {EMFILE, StatusCode::RESOURCE_EXHAUSTED},
             {ENFILE, StatusCode::RESOURCE_EXHAUSTED},
             {EACCES, StatusCode::PERMISSION_DENIED},
             {ENOENT, StatusCode::NOT_FOUND},
             {ELOOP, StatusCode::DATA_CORRUPT},
             {ENOTDIR, StatusCode::DATA_CORRUPT},
         })) {
        EXPECT_EQ(hold_open_status(expected.error).code(), expected.code)
            << expected.error;
    }
    expect_hold_open_messages();
    // The same split as the load's: what is UNREADABLE there is IO_ERROR or
    // RESOURCE_EXHAUSTED here, and nothing else is.
    for (const int error : {EIO, ENOMEM, EMFILE, ENFILE, EACCES, ENOENT, ELOOP,
                            ENOTDIR, EPERM, ENAMETOOLONG}) {
        EXPECT_EQ(hold_open_passes(error), load_open_passes(error)) << error;
    }
}

// `active` naming a version that is not there (the store says UNAVAILABLE)
// is a damaged load naming that version, never "no matching version" (S3).
TEST_F(LoadStore, AnActiveVersionThatIsGoneIsDamaged) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT), ID_A, HASH_1));
    set_active(2);
    const Loaded loaded = load(HASH_1);
    EXPECT_EQ(loaded.outcome, LoadOutcome::DAMAGED) << loaded.reason;
    EXPECT_EQ(loaded.version, 2U);
}

// A meta.json that cannot be read makes the version damaged, and the store
// fails closed: no older version is taken instead (CS 13.5; S3).
TEST_F(LoadStore, ABrokenMetaIsDamaged) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT), ID_A, HASH_1));
    add_version(2, ID_B, HASH_2,
                expanded_text(test::one_device(ONE_POINT), ID_B, HASH_2));
    write_text(root() / "versions" / confstore::version_name(2) / "meta.json",
               R"({"version": 2, "config_id": )");
    set_active(2);
    const Loaded loaded = load(HASH_1);
    EXPECT_EQ(loaded.outcome, LoadOutcome::DAMAGED);
    EXPECT_EQ(loaded.config, nullptr);
    EXPECT_EQ(loaded.version, 2U);
    EXPECT_TRUE(loaded.config_id.empty());
    const std::vector<StartRecord> records = refused_records(loaded);
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].level, LogLevel::ERROR);
    EXPECT_EQ(records[0].fields.at(1).second, "damaged_version");
}

// The compile refuses a zone the directory does not hold: REFUSED, with
// the file's config_id and the compile's errors.
TEST_F(LoadStore, ACompileRefusalIsRefused) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT,
                                               "        device_time: { zone: "
                                               "local, tz: Nowhere/Zone, "
                                               "trust: synced }\n"),
                              ID_A, HASH_1));
    set_active(1);
    const Loaded loaded = load(HASH_1);
    EXPECT_EQ(loaded.outcome, LoadOutcome::REFUSED);
    EXPECT_EQ(loaded.config_id, ID_A);
    EXPECT_EQ(loaded.version, 1U);
    ASSERT_EQ(loaded.report.errors.size(), 1U);
    EXPECT_EQ(loaded.report.error_count, 1U);
    EXPECT_EQ(loaded.reason, "the compile refused the file with 1 errors");
    const std::vector<StartRecord> records = refused_records(loaded);
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records[0].fields.at(1).second, "compile_refused");
    EXPECT_EQ(records[1].level, LogLevel::ERROR);
    EXPECT_EQ(records[1].message, conf::format(loaded.report.errors.front()));
    EXPECT_NE(records[1].message.find("Nowhere/Zone"), std::string::npos);
}

// `count` devices, each with a local time in a zone no directory holds: one
// compile error each.
std::string devices_in_no_zone(std::size_t count) {
    constexpr std::string_view LOCAL =
        "        device_time: { zone: local, tz: Nowhere/Zone, trust: "
        "synced }\n";
    std::string yaml = test::one_device(ONE_POINT, LOCAL);
    for (std::size_t device = 2; device <= count; ++device) {
        yaml += "      - name: d" + std::to_string(device) +
                "\n        unit_id: " + std::to_string(device) + "\n";
        yaml += LOCAL;
        yaml += "        points:\n";
        yaml += ONE_POINT;
    }
    return yaml;
}

// `driver-config-refused-error` number `index` of ID_A, with `text`.
::testing::AssertionResult is_error_record(const StartRecord& record,
                                           std::size_t index,
                                           const std::string& text) {
    if (field(record, "MESSAGE_ID") != "driver-config-refused-error" ||
        field(record, "CONFIG_ID") != ID_A ||
        field(record, "INDEX") != std::to_string(index) ||
        record.message != text || record.level != LogLevel::ERROR ||
        !fits_logger(record)) {
        return ::testing::AssertionFailure()
               << "record " << index << ": " << record.message;
    }
    return ::testing::AssertionSuccess();
}

// Each record after the first is `driver-config-refused-error` of the
// matching error, numbered from 1.
::testing::AssertionResult are_error_records(
    const std::vector<StartRecord>& records,
    const std::vector<conf::Diagnostic>& errors) {
    for (std::size_t index = 1; index < records.size(); ++index) {
        const ::testing::AssertionResult one = is_error_record(
            records[index], index, conf::format(errors.at(index - 1)));
        if (!one) {
            return one;
        }
    }
    return ::testing::AssertionSuccess();
}

// More errors than are kept: the first MAX_LOAD_ERRORS, each a record of
// its own, and the count of all (S1, S3).
TEST_F(LoadStore, MoreThanTwentyErrorsKeepTwenty) {
    constexpr std::size_t DEVICES = MAX_LOAD_ERRORS + 5;
    add_version(1, ID_A, HASH_1,
                expanded_text(devices_in_no_zone(DEVICES), ID_A, HASH_1));
    set_active(1);
    const Loaded loaded = load(HASH_1);
    ASSERT_EQ(loaded.outcome, LoadOutcome::REFUSED) << loaded.reason;
    // Every error is kept; the log carries the first MAX_LOAD_ERRORS (the
    // review of 8a-4).
    EXPECT_EQ(loaded.report.errors.size(), DEVICES);
    EXPECT_EQ(loaded.report.error_count, DEVICES);
    const std::vector<StartRecord> records = refused_records(loaded);
    ASSERT_EQ(records.size(), 1 + MAX_LOAD_ERRORS);
    EXPECT_EQ(field(records[0], "ERRORS"), std::to_string(DEVICES));
    EXPECT_TRUE(are_error_records(records, loaded.report.errors));
}

// A local device time takes its table from the zone directory, through the
// bounded reader; the digest covers what was read (Q4).
TEST_F(LoadStore, AZoneIsReadFromTheDirectoryAndDigested) {
    const fs::path zones_dir = root() / "zones";
    fs::create_directories(zones_dir / "Test");
    const std::vector<std::byte> tzif = test::build_tzif(
        test::TzifSpec{.transitions = {}, .type_of = {}, .offsets = {0}});
    std::string bytes;
    for (const std::byte byte : tzif) {
        bytes += static_cast<char>(std::to_integer<unsigned char>(byte));
    }
    write_text(zones_dir / "Test" / "Zone", bytes);
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT,
                                               "        device_time: { zone: "
                                               "local, tz: Test/Zone, trust: "
                                               "synced }\n"),
                              ID_A, HASH_1));
    set_active(1);
    const DirectoryZones zones(zones_dir.string());
    const Loaded loaded = load(HASH_1, zones);
    ASSERT_EQ(loaded.outcome, LoadOutcome::LOADED) << loaded.reason;
    EXPECT_EQ(loaded.config->zones.size(), 1U);
    // The name, a NUL, the length in 8 bytes (big-endian), the bytes.
    const std::string_view name = "Test/Zone";
    std::vector<std::uint8_t> message(name.begin(), name.end());
    message.push_back(0);
    for (std::size_t place = LENGTH_BYTES; place-- > 0;) {
        message.push_back(static_cast<std::uint8_t>(
            (tzif.size() >> (place * BITS_PER_BYTE)) & BYTE_MASK));
    }
    for (const std::byte byte : tzif) {
        message.push_back(std::to_integer<std::uint8_t>(byte));
    }
    std::string hex;
    for (const std::uint8_t byte : sha256(message)) {
        constexpr std::string_view DIGITS = "0123456789abcdef";
        hex += DIGITS[byte >> HEX_BITS];
        hex += DIGITS[byte & LOW_NIBBLE];
    }
    EXPECT_EQ(zones.digest(), hex);
}

// The lead's ruling on slice 9, Q6 (D-213): a version whose file is not
// found is tried once more, since retention may have removed the version
// chosen; a file there by the second try loads.
TEST_F(LoadStore, AFileMissingAtTheFirstTryIsTriedOnceMore) {
    // Version 1, older than `active`, is listed and opened through the
    // store's steps, where the test's hook runs.
    add_version(1, ID_A, HASH_1, std::nullopt);
    add_version(2, ID_B, HASH_2,
                expanded_text(test::one_device(ONE_POINT), ID_B, HASH_2));
    set_active(2);
    confstore::Store opened = store();
    int opens = 0;
    const fs::path file = root() / "versions" / confstore::version_name(1) /
                          confstore::expanded_file_path(PROCESS);
    opened.set_step_hook_for_test([&](confstore::Store::ReadStep step,
                                      VersionNumber number) {
        if (step != confstore::Store::ReadStep::BEFORE_OPEN || number != 1) {
            return;
        }
        if (++opens == 2) {
            write_text(
                file, expanded_text(test::one_device(ONE_POINT), ID_A, HASH_1));
        }
    });
    const test::TestProtocol protocol;
    const DirectoryZones zones(root().string());
    const Loaded loaded =
        load_generation(opened, PROCESS, HASH_1, protocol, zones);
    EXPECT_EQ(opens, 2);
    EXPECT_EQ(loaded.outcome, LoadOutcome::LOADED) << loaded.reason;
}

// Q6: a file not found is tried once more, then damaged.
TEST(OpenFailure, NotFoundIsTriedOnceMoreThenDamaged) {
    const OpenFailure missing = open_failure(ENOENT, "expanded/p.json");
    EXPECT_EQ(missing.outcome, LoadOutcome::DAMAGED);
    EXPECT_TRUE(missing.retry_once);
}

// Q6: a file the driver may not read is damaged, and says "permissions".
TEST(OpenFailure, PermissionsAreDamaged) {
    const OpenFailure denied = open_failure(EACCES, "expanded/p.json");
    EXPECT_EQ(denied.outcome, LoadOutcome::DAMAGED);
    EXPECT_FALSE(denied.retry_once);
    EXPECT_TRUE(denied.reason.starts_with("permissions")) << denied.reason;
}

// Q6: EIO, no memory and no descriptor pass: the load is retried; any
// other errno is damage.
TEST(OpenFailure, WhatPassesIsUnreadable) {
    for (const int passing : {EIO, ENOMEM, EMFILE, ENFILE}) {
        EXPECT_EQ(open_failure(passing, "expanded/p.json").outcome,
                  LoadOutcome::UNREADABLE)
            << passing;
    }
    EXPECT_FALSE(open_failure(EIO, "expanded/p.json").retry_once);
    EXPECT_EQ(open_failure(ELOOP, "expanded/p.json").outcome,
              LoadOutcome::DAMAGED);
}

// A zone source whose files cannot be read now.
class UnreadableZones final : public ZoneSource {
public:
    [[nodiscard]] Result<ZoneTable> zone(
        std::string_view /*name*/) const noexcept override {
        return Status{StatusCode::UNAVAILABLE, "not readable now"};
    }
    [[nodiscard]] bool transient_failure() const noexcept override {
        return true;
    }
};

// Q6: a zone file not readable now (EIO, no memory, no descriptor) makes
// the load UNREADABLE, retried, never a refusal of the tree (CF-641).
TEST_F(LoadStore, AZoneNotReadableNowIsUnreadableNotRefused) {
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT,
                                               "        device_time: { zone: "
                                               "local, tz: Test/Zone, trust: "
                                               "synced }\n"),
                              ID_A, HASH_1));
    set_active(1);
    const UnreadableZones zones;
    const Loaded loaded = load(HASH_1, zones);
    EXPECT_EQ(loaded.outcome, LoadOutcome::UNREADABLE) << loaded.reason;
    EXPECT_EQ(loaded.config, nullptr);
    EXPECT_EQ(refused_records(loaded).at(0).fields.at(1),
              (std::pair<std::string, std::string>{"CASE", "unreadable"}));
}

// Q6: a zone file that cannot be opened for want of a descriptor
// (EMFILE) is not readable now: the source says so, and the load that
// asked is UNREADABLE, not refused. The descriptor limit is lowered to the
// lowest free descriptor for the one call, then restored.
TEST_F(LoadStore, AZoneFileWithoutADescriptorIsATransientFailure) {
    const fs::path zones_dir = root() / "zones";
    fs::create_directories(zones_dir / "Test");
    write_text(zones_dir / "Test" / "Zone", "TZif");
    const DirectoryZones zones(zones_dir.string());
    EXPECT_FALSE(zones.transient_failure());
    rlimit kept{};
    ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &kept), 0);
    const int lowest = ::dup(0);
    ASSERT_GE(lowest, 0);
    ASSERT_EQ(::close(lowest), 0);
    rlimit lowered = kept;
    lowered.rlim_cur = static_cast<rlim_t>(lowest);
    ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &lowered), 0);
    const Result<ZoneTable> table = zones.zone("Test/Zone");
    ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &kept), 0);
    ASSERT_FALSE(table.ok());
    EXPECT_EQ(table.status().code(), StatusCode::UNAVAILABLE)
        << table.status().message();
    EXPECT_TRUE(zones.transient_failure());
}

TEST(DirectoryZones, NoZoneReadIsTheDigestOfNothing) {
    const DirectoryZones zones("/nowhere");
    EXPECT_EQ(
        zones.digest(),
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    EXPECT_EQ(zones.zone("../etc/passwd").status().code(),
              StatusCode::INVALID_ARGUMENT);
    EXPECT_EQ(zones.zone("Europe/Nowhere").status().code(),
              StatusCode::NOT_FOUND);
    EXPECT_EQ(
        zones.digest(),
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

// One directory for the running driver and its check mode (S2): the
// build's, whatever TZDIR says (the amendment of D-185 in 8a-3a).
TEST(DirectoryZones, TheZoneDirectoryIsTheBuilds) {
    const KeepTzdir keep;
    EXPECT_EQ(zone_directory(), std::string_view(SCADA_ZONEINFO_DIR));
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the unit tests run on one thread
    ::setenv("TZDIR", "/another/zoneinfo", 1);
    EXPECT_EQ(zone_directory(), std::string_view(SCADA_ZONEINFO_DIR));
}

// A zone file of UTC alone, as text.
std::string utc_zone_file() {
    const std::vector<std::byte> tzif = test::build_tzif(
        test::TzifSpec{.transitions = {}, .type_of = {}, .offsets = {0}});
    std::string bytes;
    for (const std::byte byte : tzif) {
        bytes += static_cast<char>(std::to_integer<unsigned char>(byte));
    }
    return bytes;
}

// Through a whole load: with TZDIR naming a directory whose zone file
// differs, the start record digests the build directory's file (N1).
TEST_F(LoadStore, ALoadReadsTheBuildsZonesWhateverTzdirSays) {
    constexpr std::string_view ZONE = "Europe/Berlin";
    const DirectoryZones build{std::string(zone_directory())};
    ASSERT_TRUE(build.zone(ZONE).ok())
        << "the build's zone directory has no " << ZONE;
    const fs::path other = root() / "zones";
    fs::create_directories(other / "Europe");
    write_text(other / "Europe" / "Berlin", utc_zone_file());
    const DirectoryZones other_zones(other.string());
    ASSERT_TRUE(other_zones.zone(ZONE).ok());
    ASSERT_NE(other_zones.digest(), build.digest());
    add_version(1, ID_A, HASH_1,
                expanded_text(test::one_device(ONE_POINT,
                                               "        device_time: { zone: "
                                               "local, tz: Europe/Berlin, "
                                               "trust: synced }\n"),
                              ID_A, HASH_1));
    set_active(1);
    const KeepTzdir keep;
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the unit tests run on one thread
    ::setenv("TZDIR", other.c_str(), 1);
    // As the start makes it.
    const DirectoryZones zones{std::string(zone_directory())};
    const Loaded loaded = load(HASH_1, zones);
    ASSERT_EQ(loaded.outcome, LoadOutcome::LOADED) << loaded.reason;
    const std::vector<StartRecord> records =
        start_log(*loaded.config,
                  LoadContext{.version = loaded.version,
                              .zone_directory = std::string(zone_directory()),
                              .zone_digest = zones.digest()});
    EXPECT_EQ(field(records.at(0), "ZONE_SHA256"), build.digest());
    EXPECT_EQ(field(records.at(0), "ZONE_DIR"), SCADA_ZONEINFO_DIR);
    EXPECT_TRUE(fits_logger(records.at(0)));
}

// B1: whether `active` holds the process's file, before any attach.
TEST_F(LoadStore, ActiveTellsWhetherTheProcessHasAFile) {
    EXPECT_EQ(active_has_file(store(), PROCESS).status().code(),
              StatusCode::NOT_FOUND);
    add_version(1, ID_A, HASH_1, std::nullopt);
    set_active(1);
    const Result<bool> without = active_has_file(store(), PROCESS);
    ASSERT_TRUE(without.ok());
    EXPECT_FALSE(without.value());
    add_version(2, ID_A, HASH_2,
                expanded_text(test::one_device(ONE_POINT), ID_A, HASH_2));
    set_active(2);
    const Result<bool> with = active_has_file(store(), PROCESS);
    ASSERT_TRUE(with.ok());
    EXPECT_TRUE(with.value());
}

// Something other than a file at the path is a damaged version, never "no
// file, so idle" (the review of PR 252, S2).
TEST_F(LoadStore, ADirectoryAtTheFileIsDamagedNotIdle) {
    add_version(1, ID_A, HASH_1, std::nullopt);
    fs::create_directory(root() / "versions" / confstore::version_name(1) /
                         confstore::expanded_file_path(PROCESS));
    set_active(1);
    EXPECT_EQ(active_has_file(store(), PROCESS).status().code(),
              StatusCode::DATA_CORRUPT);
}

// The active version's file held from one open of the version (the
// systems review of PR 361): nothing for no file, the file of the version
// `active` named at the open, and a damaged version for anything but a
// regular file.
TEST_F(LoadStore, TheActiveFileIsHeldFromOneOpenOfTheVersion) {
    EXPECT_EQ(hold_active_file(store(), PROCESS).status().code(),
              StatusCode::NOT_FOUND);
    add_version(1, ID_A, HASH_1, std::nullopt);
    set_active(1);
    const Result<std::optional<HeldFile>> none =
        hold_active_file(store(), PROCESS);
    ASSERT_TRUE(none.ok()) << none.status().message();
    EXPECT_FALSE(none.value().has_value());
    add_version(2, ID_B, HASH_2,
                expanded_text(test::one_device(ONE_POINT), ID_B, HASH_2));
    fs::remove(root() / "active");
    set_active(2);
    const Result<std::optional<HeldFile>> held =
        hold_active_file(store(), PROCESS);
    ASSERT_TRUE(held.ok()) << held.status().message();
    const std::optional<HeldFile>& file = held.value();
    if (!file.has_value()) {
        ADD_FAILURE() << "no file held";
        return;
    }
    EXPECT_EQ(file->version, 2U);
    EXPECT_EQ(file->config_id, ID_B);
}

// Something other than a regular file at the active version's path is a
// damaged version, never "no file".
TEST_F(LoadStore, ADirectoryAtTheActiveFileIsNotHeld) {
    add_version(1, ID_A, HASH_1, std::nullopt);
    fs::create_directory(root() / "versions" / confstore::version_name(1) /
                         confstore::expanded_file_path(PROCESS));
    set_active(1);
    EXPECT_EQ(hold_active_file(store(), PROCESS).status().code(),
              StatusCode::DATA_CORRUPT);
}

TEST(ConfigIdTag, TheFirstSixtyFourBits) {
    EXPECT_EQ(config_id_tag("0123456789abcdef" + std::string(48, '0')),
              0x0123'4567'89ab'cdefU);
    EXPECT_EQ(config_id_tag("ffffffffffffffff"), 0xFFFF'FFFF'FFFF'FFFFU);
    EXPECT_FALSE(config_id_tag("0123456789abcde").has_value());
    EXPECT_FALSE(config_id_tag("0123456789ABCDEF").has_value());
    EXPECT_FALSE(config_id_tag("0123456789abcdeg").has_value());
    EXPECT_FALSE(config_id_tag("").has_value());
}

// An output of device `d1` on point `p`, with `fail_safe`.
CompiledOutput output_with(const std::string& name, OutputFailSafe fail_safe) {
    CompiledOutput output;
    output.name = name;
    output.point = 0;
    output.fail_safe = fail_safe;
    return output;
}

CompiledConfig config_of(std::vector<CompiledOutput> outputs) {
    CompiledConfig config;
    config.config_id = ID_A;
    config.config_hash = HASH_1;
    CompiledChannel channel;
    channel.name = "c1";
    CompiledDevice device;
    device.name = "d1";
    CompiledPoint point;
    point.name = "p";
    device.points.push_back(std::move(point));
    device.outputs = std::move(outputs);
    channel.devices.push_back(std::move(device));
    config.channels.push_back(std::move(channel));
    return config;
}

const OutputFailSafe HOLDS{.on_shutdown = FailSafeAction::HOLD,
                           .on_control_loss = FailSafeAction::HOLD,
                           .on_generation_change = FailSafeAction::HOLD};

// The loaded record first; then each output R-22 holds, naming the rules
// and actions, and saying the driver refuses (Q3); then on_control_loss.
TEST(StartLog, TheLoadedRecordAndTheOutputsR22Holds) {
    OutputFailSafe shutdown_safe = HOLDS;
    shutdown_safe.on_shutdown = FailSafeAction::SAFE;
    shutdown_safe.refresh_ns = TEN_SECONDS_NS;
    OutputFailSafe generation = HOLDS;
    generation.on_generation_change = FailSafeAction::RELEASE;
    OutputFailSafe loss = HOLDS;
    loss.on_control_loss = FailSafeAction::SAFE;
    loss.control_loss_after_ns = THIRTY_SECONDS_NS + HALF_SECOND_NS;
    const CompiledConfig config =
        config_of({output_with("o1", shutdown_safe), output_with("o2", HOLDS),
                   output_with("o3", generation), output_with("o4", loss)});
    const std::vector<StartRecord> records =
        start_log(config, LoadContext{.version = 7,
                                      .zone_directory = "/zones",
                                      .zone_digest = "d"});
    ASSERT_EQ(records.size(), 4U);
    EXPECT_EQ(field(records[0], "MESSAGE_ID"), "driver-config-loaded");
    EXPECT_EQ(field(records[0], "CONFIG_ID"), ID_A);
    EXPECT_EQ(field(records[0], "CONFIG_HASH"), HASH_1);
    EXPECT_EQ(field(records[0], "VERSION"), "7");
    EXPECT_EQ(field(records[0], "CHANNELS"), "1");
    EXPECT_EQ(field(records[0], "OUTPUTS"), "4");
    EXPECT_EQ(field(records[0], "ZONE_DIR"), "/zones");
    EXPECT_EQ(field(records[0], "ZONE_SHA256"), "d");
    EXPECT_EQ(field(records[1], "MESSAGE_ID"), "driver-output-held");
    EXPECT_EQ(field(records[1], "OUTPUT"), "o1");
    EXPECT_EQ(field(records[1], "TARGET"), "d1.p");
    EXPECT_EQ(field(records[1], "RULE"), "on_shutdown,refresh");
    EXPECT_EQ(field(records[1], "ACTION"), "on_shutdown: safe, refresh: 10s");
    EXPECT_NE(records[1].message.find("the driver refuses commands"),
              std::string::npos);
    EXPECT_NE(records[1].message.find("the device is not asked"),
              std::string::npos);
    EXPECT_EQ(field(records[2], "OUTPUT"), "o3");
    EXPECT_EQ(field(records[2], "RULE"), "on_generation_change");
    EXPECT_EQ(field(records[2], "ACTION"), "on_generation_change: release");
    EXPECT_EQ(field(records[3], "MESSAGE_ID"), "driver-control-loss-not-acted");
    EXPECT_EQ(field(records[3], "OUTPUT"), "o4");
    EXPECT_EQ(field(records[3], "ACTION"), "safe");
    EXPECT_EQ(field(records[3], "AFTER"), "30500ms");
    EXPECT_NE(records[3].message.find("not acted on until phase 6"),
              std::string::npos);
}

// Never DEBUG: the loaded record is a notice, held outputs and unacted
// losses are warnings, their summaries too (SCADA's note on PR 252).
TEST(StartLog, TheLevelsOfTheRecords) {
    OutputFailSafe both = HOLDS;
    both.on_shutdown = FailSafeAction::SAFE;
    both.on_control_loss = FailSafeAction::SAFE;
    std::vector<CompiledOutput> outputs(MAX_OUTPUT_RECORDS + 1,
                                        output_with("o", both));
    const std::vector<StartRecord> records =
        start_log(config_of(std::move(outputs)), {});
    ASSERT_EQ(records.size(), 1 + ((MAX_OUTPUT_RECORDS + 1) * 2));
    EXPECT_EQ(records.front().level, LogLevel::NOTICE);
    const auto warnings = std::count_if(
        records.begin(), records.end(), [](const StartRecord& record) {
            return record.level == LogLevel::WARNING;
        });
    EXPECT_EQ(static_cast<std::size_t>(warnings), records.size() - 1);
}

// The start log at the longest names the configuration allows and the
// longest durations, with both summaries.
std::vector<StartRecord> longest_start_log() {
    const std::string output(conf::MAX_TAG_NAME - std::string(".mode").size(),
                             'o');
    OutputFailSafe all = HOLDS;
    all.on_shutdown = FailSafeAction::RELEASE;
    all.on_generation_change = FailSafeAction::RELEASE;
    constexpr std::int64_t LONGEST = std::numeric_limits<std::int64_t>::max();
    all.refresh_ns = LONGEST;
    all.on_control_loss = FailSafeAction::RELEASE;
    all.control_loss_after_ns = LONGEST;
    OutputFailSafe not_compiled{};
    not_compiled.refresh_ns = LONGEST;
    std::vector<CompiledOutput> outputs(MAX_OUTPUT_RECORDS + 1,
                                        output_with(output, all));
    outputs.push_back(output_with(output, not_compiled));
    CompiledConfig config = config_of(std::move(outputs));
    CompiledDevice& device = config.channels.at(0).devices.at(0);
    device.name = std::string(conf::MAX_DEVICE_NAME, 'd');
    device.points.at(0).name =
        std::string(conf::MAX_TAG_NAME - conf::MAX_DEVICE_NAME - 1, 'p');
    return start_log(
        config,
        LoadContext{.version = std::numeric_limits<VersionNumber>::max(),
                    .zone_directory = std::string(zone_directory()),
                    .zone_digest = std::string(DIGEST_HEX, 'f')});
}

// A refusal with a reason longer than a message, an error in three parts,
// one longer than MAX_ERROR_PARTS parts, and a short one.
// An error of the compile with `text` as its message.
conf::Diagnostic compile_error(std::string text) {
    conf::Diagnostic error;
    error.code = FRAMEWORK_REFUSAL_VALUE;
    error.location = {.file = "drivers/modbus/c1.yaml", .line = 1, .column = 1};
    error.message = std::move(text);
    return error;
}

Loaded long_refusal() {
    Loaded refused;
    refused.outcome = LoadOutcome::REFUSED;
    refused.config_id = ID_A;
    refused.config_hash = HASH_1;
    refused.version = std::numeric_limits<VersionNumber>::max();
    refused.reason = std::string(LOG_MAX_MESSAGE_BYTES * 2, 'r');
    refused.report.errors = {
        compile_error(std::string(LOG_MAX_MESSAGE_BYTES * 2 + 1, 'e')),
        compile_error(
            std::string(LOG_MAX_MESSAGE_BYTES * MAX_ERROR_PARTS * 2, 'x')),
        compile_error("short")};
    refused.report.error_count = refused.report.errors.size();
    return refused;
}

// The longest names the configuration allows, and long errors, still fit
// the Logger: what a field cannot hold the message names whole (S1).
// G6 would send a hold output with a safe write safe at a late change;
// phase 2 does not, and the start log says so per output (Q2; D-213).
TEST(StartLog, AHoldOutputWithASafeWriteIsNotActedOnAtALateChange) {
    OutputFailSafe safe = HOLDS;
    safe.safe = OrderChoice{};
    const std::vector<StartRecord> records = start_log(
        config_of({output_with("o1", safe), output_with("o2", HOLDS)}), {});
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(field(records[1], "MESSAGE_ID"), "driver-late-change-not-acted");
    EXPECT_EQ(field(records[1], "OUTPUT"), "o1");
    EXPECT_EQ(records[1].level, LogLevel::WARNING);
    EXPECT_NE(records[1].message.find("until phase 5"), std::string::npos);
}

// A local output's control lost and late generation change are carried
// out by the scan engine (D-272): no "not acted on" record for it, unless
// its backend holds it (the SCADA review of PR 358, S2).
TEST(StartLog, ALocalOutputsControlLostAndLateChangeAreNotWarnedOf) {
    OutputFailSafe both = HOLDS;
    both.on_control_loss = FailSafeAction::SAFE;
    both.control_loss_after_ns = 0;
    both.safe = OrderChoice{};
    CompiledOutput local = output_with("local", both);
    local.local = true;
    CompiledOutput held = output_with("held", both);
    held.local = true;
    held.held = "the backend cannot write it";
    const CompiledOutput remote = output_with("remote", both);
    const std::vector<StartRecord> records = start_log(
        config_of({local, held, remote}),
        LoadContext{
            .version = 1, .zone_directory = "/zones", .zone_digest = "d"});
    std::vector<std::string> loss;
    std::vector<std::string> late;
    for (const StartRecord& record : records) {
        if (field(record, "MESSAGE_ID") == "driver-control-loss-not-acted") {
            loss.push_back(field(record, "OUTPUT"));
        }
        if (field(record, "MESSAGE_ID") == "driver-late-change-not-acted") {
            late.push_back(field(record, "OUTPUT"));
        }
    }
    EXPECT_EQ(loss, (std::vector<std::string>{"held", "remote"}));
    EXPECT_EQ(late, (std::vector<std::string>{"held", "remote"}));
}

// R-22 for a local output (D-274): its fail-safe actions are carried out,
// so only a `refresh` or an action not compiled holds it, and the record
// names only those rules. A remote output with the same actions is held as
// before.
TEST(StartLog, ALocalOutputIsHeldOnlyForRefreshOrAnActionNotCompiled) {
    OutputFailSafe acting = HOLDS;
    acting.on_shutdown = FailSafeAction::SAFE;
    acting.on_generation_change = FailSafeAction::RELEASE;
    acting.safe = OrderChoice{};
    acting.release = OrderChoice{};
    CompiledOutput carried = output_with("carried", acting);
    carried.local = true;
    OutputFailSafe refreshing = acting;
    refreshing.refresh_ns = TEN_SECONDS_NS;
    CompiledOutput refresh = output_with("refresh", refreshing);
    refresh.local = true;
    OutputFailSafe missing = acting;
    missing.on_control_loss = FailSafeAction::NOT_COMPILED;
    CompiledOutput uncompiled = output_with("uncompiled", missing);
    uncompiled.local = true;
    const CompiledOutput remote = output_with("remote", acting);
    const std::vector<StartRecord> records = start_log(
        config_of({carried, refresh, uncompiled, remote}),
        LoadContext{
            .version = 1, .zone_directory = "/zones", .zone_digest = "d"});
    std::vector<std::pair<std::string, std::string>> held;
    for (const StartRecord& record : records) {
        if (field(record, "MESSAGE_ID") == "driver-output-held") {
            held.emplace_back(field(record, "OUTPUT"), field(record, "RULE"));
            if (field(record, "OUTPUT") == "refresh") {
                EXPECT_NE(record.message.find("until refresh exists"),
                          std::string::npos)
                    << record.message;
            }
        }
    }
    EXPECT_EQ(held, (std::vector<std::pair<std::string, std::string>>{
                        {"refresh", "refresh"},
                        {"uncompiled", "on_control_loss"},
                        {"remote", "on_shutdown,on_generation_change"}}));
}

// A local output that is removed was written by scada-io before the change
// (DI 13.5, D-355), not by phase 5: the record says so.
TEST(ChangeRecords, ARemovedLocalOutputWasWrittenBeforeTheChange) {
    OutputFailSafe safe = HOLDS;
    safe.on_shutdown = FailSafeAction::SAFE;
    CompiledOutput gone = output_with("gone", safe);
    gone.local = true;
    const std::vector<OutputShutdown> old =
        output_shutdowns(config_of({output_with("kept", HOLDS), gone}));
    const std::vector<StartRecord> records =
        removed_output_records(old, config_of({output_with("kept", HOLDS)}));
    ASSERT_EQ(records.size(), 1U);
    EXPECT_EQ(records[0].message.find("phase 5"), std::string::npos);
    EXPECT_NE(records[0].message.find("applied before the change"),
              std::string::npos);
}

// Past the limit a local output is sent safe by its writer, which logs it:
// it is not among those left held (G6; D-355).
TEST(ChangeRecords, ALateChangeNamesNoLocalOutput) {
    OutputFailSafe safe = HOLDS;
    safe.safe = OrderChoice{};
    CompiledOutput local = output_with("local", safe);
    local.local = true;
    const std::vector<StartRecord> records = late_change_records(
        output_shutdowns(config_of({local, output_with("remote", safe)})),
        5'000'000'000);
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(field(records[0], "OUTPUTS"), "1");
    EXPECT_EQ(field(records[1], "OUTPUT"), "remote");
}

// DI 8.13.1: an output the new configuration no longer has gets its old
// on_shutdown at G3, which phase 2 logs and does not carry out (D-213).
TEST(ChangeRecords, ARemovedOutputNamesItsOnShutdown) {
    OutputFailSafe safe = HOLDS;
    safe.on_shutdown = FailSafeAction::SAFE;
    const std::vector<OutputShutdown> old = output_shutdowns(
        config_of({output_with("kept", HOLDS), output_with("gone", safe),
                   output_with("held", HOLDS)}));
    ASSERT_EQ(old.size(), 3U);
    const std::vector<StartRecord> records =
        removed_output_records(old, config_of({output_with("kept", HOLDS)}));
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(field(records[0], "MESSAGE_ID"), "driver-output-removed");
    EXPECT_EQ(field(records[0], "OUTPUT"), "gone");
    EXPECT_EQ(field(records[0], "ON_SHUTDOWN"), "safe");
    EXPECT_EQ(records[0].level, LogLevel::WARNING);
    EXPECT_EQ(field(records[1], "OUTPUT"), "held");
    EXPECT_EQ(records[1].level, LogLevel::NOTICE);
}

// Past the limit: one WARNING with the count, then one per hold output with
// a safe write, capped with a summary (Q2; D-213).
TEST(ChangeRecords, ALateChangeNamesTheHoldOutputsLeftHeld) {
    OutputFailSafe safe = HOLDS;
    safe.safe = OrderChoice{};
    std::vector<CompiledOutput> outputs(MAX_OUTPUT_RECORDS + 2,
                                        output_with("o", safe));
    outputs.push_back(output_with("plain", HOLDS));
    const std::vector<OutputShutdown> old =
        output_shutdowns(config_of(std::move(outputs)));
    const std::vector<StartRecord> records =
        late_change_records(old, 5'000'000'000);
    ASSERT_EQ(records.size(), 1 + MAX_OUTPUT_RECORDS + 1);
    EXPECT_EQ(field(records[0], "MESSAGE_ID"), "driver-generation-change-late");
    EXPECT_EQ(field(records[0], "LIMIT_MS"), "5000");
    EXPECT_EQ(field(records[0], "OUTPUTS"),
              std::to_string(MAX_OUTPUT_RECORDS + 2));
    EXPECT_EQ(field(records[1], "MESSAGE_ID"),
              "driver-generation-change-late-output");
    EXPECT_EQ(field(records.back(), "MESSAGE_ID"),
              "driver-generation-change-late-more");
    EXPECT_EQ(field(records.back(), "COUNT"), "2");
    EXPECT_TRUE(std::all_of(
        records.begin(), records.end(), [](const StartRecord& record) {
            return record.level == LogLevel::WARNING && fits_logger(record);
        }));
}

// An output its protocol holds (DI 0.15; D-258) is listed with the
// protocol's reason; with a fail-safe action that is not `hold` or a
// refresh, the record says it cannot be carried out, and so do the control
// loss and late-change records of a held output.
constexpr HeldReason HELD_REASON = "writes are not in this build";

CompiledOutput held_output(const std::string& name, OutputFailSafe fail_safe) {
    CompiledOutput output = output_with(name, fail_safe);
    output.held = HELD_REASON;
    return output;
}

TEST(StartLog, AnOutputItsProtocolHoldsIsListedWithItsReason) {
    OutputFailSafe shutdown_safe = HOLDS;
    shutdown_safe.on_shutdown = FailSafeAction::SAFE;
    shutdown_safe.refresh_ns = TEN_SECONDS_NS;
    const std::vector<StartRecord> records = start_log(
        config_of({held_output("o1", HOLDS), held_output("o2", shutdown_safe),
                   output_with("o3", HOLDS)}),
        {});
    ASSERT_EQ(records.size(), 3U);
    EXPECT_EQ(field(records[1], "MESSAGE_ID"), "driver-output-held");
    EXPECT_EQ(field(records[1], "OUTPUT"), "o1");
    EXPECT_EQ(field(records[1], "TARGET"), "d1.p");
    EXPECT_EQ(field(records[1], "RULE"), "protocol");
    EXPECT_EQ(field(records[1], "ACTION"), "");
    EXPECT_EQ(field(records[1], "REASON"), HELD_REASON.text());
    EXPECT_NE(records[1].message.find(HELD_REASON.text()), std::string::npos);
    EXPECT_NE(records[1].message.find("the device is not asked"),
              std::string::npos);
    EXPECT_EQ(records[1].message.find("cannot be carried out"),
              std::string::npos);
    EXPECT_EQ(field(records[2], "OUTPUT"), "o2");
    EXPECT_EQ(field(records[2], "RULE"), "protocol,on_shutdown,refresh");
    EXPECT_EQ(field(records[2], "ACTION"), "on_shutdown: safe, refresh: 10s");
    EXPECT_EQ(field(records[2], "REASON"), HELD_REASON.text());
    EXPECT_NE(records[2].message.find(
                  "its on_shutdown: safe, refresh: 10s cannot be carried out"),
              std::string::npos);
    EXPECT_TRUE(std::all_of(
        records.begin(), records.end(),
        [](const StartRecord& record) { return fits_logger(record); }));
}

TEST(StartLog, AHeldOutputsControlLossAndLateChangeCannotBeCarriedOut) {
    OutputFailSafe both = HOLDS;
    both.on_control_loss = FailSafeAction::SAFE;
    both.control_loss_after_ns = THIRTY_SECONDS_NS;
    both.safe = OrderChoice{};
    const std::vector<StartRecord> records =
        start_log(config_of({held_output("o1", both)}), {});
    ASSERT_EQ(records.size(), 4U);
    EXPECT_EQ(field(records[1], "MESSAGE_ID"), "driver-output-held");
    EXPECT_EQ(field(records[2], "MESSAGE_ID"), "driver-control-loss-not-acted");
    EXPECT_NE(records[2].message.find("cannot be carried out: " +
                                      std::string(HELD_REASON.text())),
              std::string::npos);
    EXPECT_EQ(field(records[3], "MESSAGE_ID"), "driver-late-change-not-acted");
    EXPECT_NE(records[3].message.find("cannot be carried out: " +
                                      std::string(HELD_REASON.text())),
              std::string::npos);
}

TEST(ChangeRecords, AHeldOutputsFailSafeWriteCannotBeCarriedOut) {
    OutputFailSafe safe = HOLDS;
    safe.on_shutdown = FailSafeAction::SAFE;
    OutputFailSafe late = HOLDS;
    late.safe = OrderChoice{};
    const std::vector<OutputShutdown> old = output_shutdowns(
        config_of({held_output("gone", safe), held_output("late", late),
                   output_with("plain", safe)}));
    ASSERT_EQ(old.size(), 3U);
    EXPECT_EQ(old[0].held, HELD_REASON);
    EXPECT_TRUE(old[2].held.empty());
    const std::vector<StartRecord> removed =
        removed_output_records(old, config_of({output_with("late", HOLDS)}));
    ASSERT_EQ(removed.size(), 2U);
    EXPECT_NE(removed[0].message.find("cannot be carried out: " +
                                      std::string(HELD_REASON.text())),
              std::string::npos);
    EXPECT_NE(removed[1].message.find("not acted on until phase 5"),
              std::string::npos);
    const std::vector<StartRecord> left =
        late_change_records(old, 5'000'000'000);
    ASSERT_EQ(left.size(), 2U);
    EXPECT_EQ(field(left[1], "OUTPUT"), "late");
    EXPECT_NE(left[1].message.find("cannot be carried out: " +
                                   std::string(HELD_REASON.text())),
              std::string::npos);
}

TEST(StartLog, EveryRecordFitsTheLogger) {
    std::vector<StartRecord> records = longest_start_log();
    EXPECT_EQ(records.size(), 1 + ((MAX_OUTPUT_RECORDS + 1) * 2));
    const std::vector<StartRecord> refusal = refused_records(long_refusal());
    records.insert(records.end(), refusal.begin(), refusal.end());
    for (const StartRecord& record : records) {
        EXPECT_TRUE(fits_logger(record))
            << field(record, "MESSAGE_ID") << ": " << record.message;
    }
}

// The first error in three parts, the second cut at MAX_ERROR_PARTS, the
// reason cut to fit its message, all at ERROR.
TEST(StartLog, LongErrorsAreSplitIntoParts) {
    const Loaded refused = long_refusal();
    const std::vector<StartRecord> refusal = refused_records(refused);
    ASSERT_EQ(refusal.size(), 1 + 3 + MAX_ERROR_PARTS + 1);
    EXPECT_EQ(field(refusal[0], "REASON").size(),
              LOG_MAX_MESSAGE_BYTES -
                  std::string_view("configuration refused: ").size());
    EXPECT_EQ(field(refusal[1], "PART"), "1/3");
    EXPECT_EQ(field(refusal[3], "PART"), "3/3");
    EXPECT_EQ(refusal[1].message + refusal[2].message + refusal[3].message,
              conf::format(refused.report.errors[0]));
    EXPECT_EQ(field(refusal[4], "INDEX"), "2");
    EXPECT_EQ(field(refusal[4], "PART"),
              "1/" + std::to_string(MAX_ERROR_PARTS));
    EXPECT_EQ(field(refusal.back(), "PART"), "<none>");
    EXPECT_EQ(refusal.back().message,
              conf::format(refused.report.errors.back()));
    EXPECT_TRUE(std::all_of(refusal.begin(), refusal.end(),
                            [](const StartRecord& record) {
                                return record.level == LogLevel::ERROR;
                            }));
}

// A multi-byte character is never split.
TEST(StartLog, AnErrorIsSplitAtCharacters) {
    Loaded refused;
    refused.outcome = LoadOutcome::REFUSED;
    // The record's text is the formatted error: its prefix comes first.
    const std::size_t prefix = conf::format(compile_error("")).size();
    std::string text(LOG_MAX_MESSAGE_BYTES - 1 - prefix, 'a');
    text += "\u00e9tat";  // two bytes across the boundary
    refused.report.errors = {compile_error(text)};
    refused.report.error_count = 1;
    const std::vector<StartRecord> records = refused_records(refused);
    ASSERT_EQ(records.size(), 3U);
    EXPECT_EQ(records[1].message.size(), LOG_MAX_MESSAGE_BYTES - 1);
    EXPECT_EQ(records[2].message, "\u00e9tat");
}

// A record that fits.
StartRecord fitting() {
    return StartRecord{.level = LogLevel::NOTICE,
                       .message = "m",
                       .fields = {{"MESSAGE_ID", "x"}}};
}

// What the Logger would omit or cut, and that the message does not carry,
// does not fit.
TEST(StartLog, AMessageLongerThanTheLoggerDoesNotFit) {
    EXPECT_TRUE(fits_logger(fitting()));
    StartRecord record = fitting();
    record.message = std::string(LOG_MAX_MESSAGE_BYTES, 'm');
    EXPECT_TRUE(fits_logger(record));
    record.message += 'm';
    EXPECT_FALSE(fits_logger(record));
}

TEST(StartLog, TooManyFieldsOrABadKeyDoNotFit) {
    StartRecord record = fitting();
    record.fields.resize(LOG_MAX_FIELDS, {"KEY", "v"});
    EXPECT_TRUE(fits_logger(record));
    record.fields.emplace_back("KEY", "v");
    EXPECT_FALSE(fits_logger(record));
    record = fitting();
    record.fields.emplace_back("key", "v");
    EXPECT_FALSE(fits_logger(record));
}

TEST(StartLog, ALongValueFitsOnlyWhenTheMessageNamesIt) {
    StartRecord record = fitting();
    const std::string long_value(LOG_MAX_VALUE_BYTES + 1, 'v');
    record.fields.emplace_back("LONG", long_value);
    EXPECT_FALSE(fits_logger(record));
    record.message = "named whole: " + long_value;
    EXPECT_TRUE(fits_logger(record));
    record.fields.back().second.pop_back();
    record.message = "m";
    EXPECT_TRUE(fits_logger(record));
}

// --- The stop step's file (DI 13.4; D-274) ---------------------------------

// A channel of the test HAL with one output whose on_shutdown is safe.
std::string io_tree() {
    return test::one_device(
               "          - { name: lamp, access: rw, storage: volatile, "
               "address: { line: 5, direction: output, at_start: hold } }\n") +
           "outputs:\n"
           "  - { name: lamp_cmd, area: a, safe_state: off, kind: single, "
           "target: d1.lamp, no_feedback: true, on_shutdown: safe, "
           "on_control_loss: { action: hold }, on_generation_change: hold }\n";
}

using detail::GenerationLook;
using detail::RunningConfig;
using detail::RunningFailure;
using detail::RunningRead;
using detail::StepLoad;
using detail::stop_step_load;

class StopStepLoad : public LoadStore {
protected:
    // Without a record of what ran, unless `running` is one.
    [[nodiscard]] StepLoad load_for(
        const GenerationLook& look,
        const RunningRead& running = RunningFailure::MISSING) const {
        const DirectoryZones zones(root().string());
        return stop_step_load(store(), PROCESS, running, look, hal_, zones);
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming): the test HAL the loads compile with
    test::TestLines lines_;
    test::TestHal hal_{lines_};
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes,readability-identifier-naming)
};

GenerationLook found(std::string_view config_hash) {
    return GenerationLook{.kind = GenerationLook::Kind::FOUND,
                          .config_hash = std::string(config_hash),
                          .reason = {}};
}

const GenerationLook NO_GENERATION{
    .kind = GenerationLook::Kind::NONE, .config_hash = {}, .reason = {}};

// With no generation, the active version's file, compiled with the HAL:
// its outputs are local (the SCADA review of the 287-d plan, E).
TEST_F(StopStepLoad, WithNoGenerationTheActiveVersionIsLoaded) {
    add_version(1, ID_A, HASH_1, expanded_text(io_tree(), ID_A, HASH_1));
    add_version(2, ID_B, HASH_2, expanded_text(io_tree(), ID_B, HASH_2));
    set_active(2);
    const StepLoad loaded = load_for(NO_GENERATION);
    ASSERT_EQ(loaded.source, StepLoad::Source::ACTIVE) << loaded.reason;
    ASSERT_NE(loaded.config, nullptr);
    EXPECT_EQ(loaded.config->config_id, ID_B);
    const CompiledOutput& output =
        loaded.config->channels.at(0).devices.at(0).outputs.at(0);
    EXPECT_TRUE(output.local);
    EXPECT_EQ(output.fail_safe.on_shutdown, FailSafeAction::SAFE);
}

// A generation runs: its own version, not the active one.
TEST_F(StopStepLoad, AGenerationLoadsItsOwnVersionNotTheActive) {
    add_version(1, ID_A, HASH_1, expanded_text(io_tree(), ID_A, HASH_1));
    add_version(2, ID_B, HASH_2, expanded_text(io_tree(), ID_B, HASH_2));
    set_active(2);
    const StepLoad loaded = load_for(found(HASH_1));
    ASSERT_EQ(loaded.source, StepLoad::Source::GENERATION) << loaded.reason;
    EXPECT_EQ(loaded.config->config_id, ID_A);
}

// The active version has no file of the process: no channel, nothing to
// do (13.4 "exits 0 when scada-io has no channel").
TEST_F(StopStepLoad, AnActiveVersionWithoutTheFileIsNoFile) {
    add_version(1, ID_A, HASH_1, std::nullopt);
    set_active(1);
    const StepLoad loaded = load_for(NO_GENERATION);
    EXPECT_EQ(loaded.source, StepLoad::Source::NO_FILE);
    EXPECT_EQ(loaded.config, nullptr);
}

RunningConfig ran(std::string_view config_id, std::string_view config_hash) {
    return RunningConfig{.config_id = std::string(config_id),
                         .config_hash = std::string(config_hash),
                         .generation = 1};
}

// What `scada-io` recorded wins over the generation and over `active`, also
// when they carry the same config_hash: disabling a device keeps the tag
// set, so the hash alone would name the newer version (D-354).
TEST_F(StopStepLoad, TheRecordedConfigurationWinsOverANewerOfTheSameHash) {
    add_version(1, ID_A, HASH_1, expanded_text(io_tree(), ID_A, HASH_1));
    add_version(2, ID_B, HASH_1, expanded_text(io_tree(), ID_B, HASH_1));
    set_active(2);
    const StepLoad loaded = load_for(found(HASH_1), ran(ID_A, HASH_1));
    ASSERT_EQ(loaded.source, StepLoad::Source::RUNNING) << loaded.reason;
    EXPECT_EQ(loaded.config->config_id, ID_A);
    EXPECT_TRUE(loaded.running_unusable.empty());
}

// A record that is missing, not usable, or of no version leaves the rule
// without one, and says why.
TEST_F(StopStepLoad, WithoutAUsableRecordTheOldRuleHoldsAndSaysWhy) {
    add_version(1, ID_A, HASH_1, expanded_text(io_tree(), ID_A, HASH_1));
    add_version(2, ID_B, HASH_2, expanded_text(io_tree(), ID_B, HASH_2));
    set_active(2);
    struct Case {
        RunningRead running;
        std::string_view reason;
    };
    for (const Case& each :
         {Case{RunningFailure::MISSING, "missing"},
          Case{RunningFailure::REFUSED, "refused"},
          Case{RunningFailure::VERSION, "version"},
          Case{ran(ID_A, HASH_2), "no_match"},     // each hash known, not
          Case{ran(ID_B, HASH_1), "no_match"}}) {  // of one version
        const StepLoad loaded = load_for(found(HASH_1), each.running);
        ASSERT_EQ(loaded.source, StepLoad::Source::GENERATION) << each.reason;
        EXPECT_EQ(loaded.config->config_id, ID_A);
        EXPECT_EQ(loaded.running_unusable, each.reason);
    }
}

// The recorded configuration that cannot be loaded is not replaced by
// another one: nothing is written.
TEST_F(StopStepLoad, ARecordedConfigurationThatCannotBeLoadedLoadsNothing) {
    add_version(1, ID_A, HASH_1, std::string("{ not an expanded file"));
    add_version(2, ID_B, HASH_2, expanded_text(io_tree(), ID_B, HASH_2));
    add_version(3, ID_A, HASH_2, std::nullopt);
    set_active(2);
    StepLoad loaded = load_for(found(HASH_2), ran(ID_A, HASH_1));
    EXPECT_EQ(loaded.source, StepLoad::Source::NOTHING);
    EXPECT_EQ(loaded.config, nullptr);
    EXPECT_EQ(loaded.case_name, "damaged");
    // Its file is gone.
    loaded = load_for(found(HASH_2), ran(ID_A, HASH_2));
    EXPECT_EQ(loaded.source, StepLoad::Source::NOTHING);
    EXPECT_EQ(loaded.case_name, "running_unreadable");
}

// A version that cannot be read may be the recorded one, so nothing stands
// in for it; one that is not needed does no harm.
TEST_F(StopStepLoad, ADamagedVersionStopsTheSearchOnlyWhenNoneMatches) {
    add_version(1, ID_A, HASH_1, expanded_text(io_tree(), ID_A, HASH_1));
    add_version(2, ID_B, HASH_2, expanded_text(io_tree(), ID_B, HASH_2));
    set_active(1);
    std::ofstream(root() / "versions" / confstore::version_name(2) /
                  "meta.json")
        << "{";
    EXPECT_EQ(load_for(found(HASH_1), ran(ID_A, HASH_1)).source,
              StepLoad::Source::RUNNING);
    const StepLoad loaded = load_for(found(HASH_1), ran(ID_B, HASH_2));
    EXPECT_EQ(loaded.source, StepLoad::Source::NOTHING);
    EXPECT_EQ(loaded.case_name, "running_unreadable");
}

// A generation whose version cannot be loaded is never replaced by the
// active version, nor is a refused look (D-274): the active version may be
// another configuration whose lines differ.
TEST_F(StopStepLoad, NoOtherVersionStandsInForTheGenerations) {
    add_version(1, ID_A, HASH_1, expanded_text(io_tree(), ID_A, HASH_1));
    set_active(1);
    const StepLoad missing = load_for(found(HASH_2));
    EXPECT_EQ(missing.source, StepLoad::Source::NOTHING);
    EXPECT_EQ(missing.config, nullptr);
    EXPECT_EQ(missing.case_name, "no_match");
    EXPECT_FALSE(missing.reason.empty());
    const StepLoad refused =
        load_for(GenerationLook{.kind = GenerationLook::Kind::REFUSED,
                                .config_hash = {},
                                .reason = "the generation is not running"});
    EXPECT_EQ(refused.source, StepLoad::Source::NOTHING);
    EXPECT_EQ(refused.case_name, "observe_refused");
    EXPECT_EQ(refused.reason, "the generation is not running");
}

// A generation whose file is damaged, or refused by the compile, loads
// nothing either, and says which (the lead's ruling; D-274).
TEST_F(StopStepLoad, ADamagedOrRefusedGenerationFileLoadsNothing) {
    add_version(1, ID_A, HASH_1, std::string("{ not an expanded file"));
    add_version(2, ID_B, HASH_2, expanded_text(io_tree(), ID_B, HASH_2));
    set_active(2);
    const StepLoad damaged = load_for(found(HASH_1));
    EXPECT_EQ(damaged.source, StepLoad::Source::NOTHING);
    EXPECT_EQ(damaged.case_name, "damaged");
    lines_.forgets_at_start = true;  // the compile then refuses (CF-642)
    const StepLoad refused = load_for(found(HASH_2));
    EXPECT_EQ(refused.source, StepLoad::Source::NOTHING);
    EXPECT_EQ(refused.case_name, "refused");
}

// `current` is there but names a generation that is gone: the tag library
// answers ENOENT as for no generation, and the step must not take it for
// one (the SCADA review of PR 361). It loads nothing, case `damaged`.
TEST_F(StopStepLoad, ACurrentNamingAGoneGenerationIsDamagedNotNoGeneration) {
    add_version(1, ID_A, HASH_1, expanded_text(io_tree(), ID_A, HASH_1));
    set_active(1);
    const fs::path base = root() / "shm";
    fs::create_directory(base);
    // The base directory's owner and mode, as scada-tagd makes it (TD 3.1).
    ASSERT_EQ(::chmod(base.c_str(), 02750), 0);
    fs::create_symlink("gen-7", base / "current");
    const std::string base_text = base.string();
    const scada_attach_opts opts{.base_dir = base_text.c_str(),
                                 .retain_dir = nullptr,
                                 .tagd_uid = static_cast<int64_t>(::getuid())};
    const GenerationLook look = detail::look_at_generation(&opts);
    ASSERT_EQ(look.kind, GenerationLook::Kind::DAMAGED) << look.reason;
    const StepLoad loaded = load_for(look);
    EXPECT_EQ(loaded.source, StepLoad::Source::NOTHING);
    EXPECT_EQ(loaded.case_name, "damaged");
    EXPECT_EQ(loaded.config, nullptr);
}

// Any other I/O failure of the look is REFUSED, and the active version
// does not stand in (the C++ review of PR 361). Here ENOTDIR: a valid base
// directory whose `current` names a regular file where the generation
// directory should be, which holds when the tests run as root too. (A base
// directory that is itself a file is refused for its permissions, not as
// an I/O error.)
TEST_F(StopStepLoad, AnotherIoFailureOfTheLookIsRefusedWithNoFallback) {
    add_version(1, ID_A, HASH_1, expanded_text(io_tree(), ID_A, HASH_1));
    set_active(1);
    const fs::path base = root() / "shm";
    fs::create_directory(base);
    ASSERT_EQ(::chmod(base.c_str(), 02750), 0);
    { std::ofstream(base / "gen-7") << "x"; }
    fs::create_symlink("gen-7", base / "current");
    const std::string base_text = base.string();
    const scada_attach_opts opts{.base_dir = base_text.c_str(),
                                 .retain_dir = nullptr,
                                 .tagd_uid = static_cast<int64_t>(::getuid())};
    const GenerationLook look = detail::look_at_generation(&opts);
    ASSERT_EQ(look.kind, GenerationLook::Kind::REFUSED) << look.reason;
    EXPECT_NE(look.reason.find("errno " + std::to_string(ENOTDIR)),
              std::string::npos)
        << look.reason;
    const StepLoad loaded = load_for(look);
    EXPECT_EQ(loaded.source, StepLoad::Source::NOTHING);
    EXPECT_EQ(loaded.case_name, "observe_refused");
    EXPECT_EQ(loaded.config, nullptr);
}

// No base directory: no generation (ENOENT), so the active version.
TEST_F(StopStepLoad, NoBaseDirectoryIsNoGeneration) {
    const std::string missing = (root() / "no-shm").string();
    const scada_attach_opts opts{.base_dir = missing.c_str(),
                                 .retain_dir = nullptr,
                                 .tagd_uid = static_cast<int64_t>(::getuid())};
    const GenerationLook look = detail::look_at_generation(&opts);
    EXPECT_EQ(look.kind, GenerationLook::Kind::NONE) << look.reason;
}

}  // namespace
}  // namespace scada::driver
