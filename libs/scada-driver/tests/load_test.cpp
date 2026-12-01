// The load of a generation's configuration (load.h; slice 8a-3a): the
// version of the generation from a store written in a temporary directory,
// its expanded file written by `scada-conf`'s writer, each outcome and the
// start log.

#include "scada/driver/load.h"
#include "compile_fixture.h"
#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/common/status.h"
#include "scada/conf/expanded_config.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/test/temp_directory.h"
#include "test_protocol.h"
#include "tzif_builder.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
        refused_record(loaded).fields.at(1),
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
    EXPECT_EQ(refused_record(loaded).fields.at(1).second, "damaged_version");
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
    ASSERT_FALSE(loaded.errors.empty());
    EXPECT_EQ(loaded.reason, loaded.errors.front());
    const StartRecord record = refused_record(loaded);
    EXPECT_EQ(record.fields.at(1).second, "compile_refused");
    EXPECT_EQ(record.fields.back().first, "ERROR");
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
    EXPECT_EQ(zone_directory(), std::string_view(SCADA_ZONEINFO_DIR));
    // NOLINTBEGIN(concurrency-mt-unsafe): the unit tests run on one thread
    ::setenv("TZDIR", "/another/zoneinfo", 1);
    const std::string_view with_tzdir = zone_directory();
    ::unsetenv("TZDIR");
    // NOLINTEND(concurrency-mt-unsafe)
    EXPECT_EQ(with_tzdir, std::string_view(SCADA_ZONEINFO_DIR));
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

std::string field(const StartRecord& record, std::string_view name) {
    for (const auto& [key, value] : record.fields) {
        if (key == name) {
            return value;
        }
    }
    return "<none>";
}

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

// Fail-safe data not compiled holds the output too, and says so.
TEST(StartLog, AnOutputWithoutFailSafeDataIsHeld) {
    const CompiledConfig config = config_of({output_with("o1", {})});
    const std::vector<StartRecord> records = start_log(config, {});
    ASSERT_EQ(records.size(), 3U);
    EXPECT_EQ(field(records[1], "RULE"), "on_shutdown,on_generation_change");
    EXPECT_EQ(field(records[1], "ACTION"),
              "on_shutdown: not_compiled, on_generation_change: not_compiled");
    EXPECT_EQ(field(records[2], "ACTION"), "not_compiled");
}

// Past MAX_OUTPUT_RECORDS of a kind, one line counts the rest.
TEST(StartLog, OutputRecordsAreCapped) {
    OutputFailSafe both = HOLDS;
    both.refresh_ns = TEN_SECONDS_NS;
    both.on_control_loss = FailSafeAction::RELEASE;
    std::vector<CompiledOutput> outputs;
    constexpr std::size_t MORE = 6;
    for (std::size_t index = 0; index < MAX_OUTPUT_RECORDS + MORE; ++index) {
        outputs.push_back(output_with("o" + std::to_string(index), both));
    }
    const std::vector<StartRecord> records =
        start_log(config_of(std::move(outputs)), {});
    ASSERT_EQ(records.size(), 1 + ((MAX_OUTPUT_RECORDS + 1) * 2));
    const StartRecord& held_more = records.at(1 + MAX_OUTPUT_RECORDS);
    EXPECT_EQ(field(held_more, "MESSAGE_ID"), "driver-output-held-more");
    EXPECT_EQ(field(held_more, "COUNT"), std::to_string(MORE));
    EXPECT_EQ(field(records.back(), "MESSAGE_ID"), "driver-control-loss-more");
    EXPECT_EQ(field(records.back(), "COUNT"), std::to_string(MORE));
}

}  // namespace
}  // namespace scada::driver
