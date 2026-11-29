// Unit tests for the alive file (contract 1.2, section 12; decision D-171):
// its format and every check of it, the checks of the read, and the table
// scada-tagd keeps: when it is due, what it carries and what stops moving.

#include "alive_file.h"
#include "byte_codec.h"
#include "crc32.h"
#include "retain_file.h"
#include "temp_database.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"

#include <gtest/gtest.h>

#include <sys/stat.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace scada::tag;
using scada::Fd;
using scada::Result;
using scada::StatusCode;
using Bytes = std::vector<std::byte>;

constexpr std::int64_t TIME = 1'800'000'000'000'000'000;
constexpr std::int64_t BOOT_TIME = 3'600'000'000'000;
constexpr std::uint8_t THIS_BOOT_BYTE = 0x11;
constexpr std::uint8_t OTHER_BOOT_BYTE = 0x22;
constexpr std::int64_t PERIOD = 60;
// The boot time of the entry of io, of another boot.
constexpr std::int64_t OTHER_BOOT_TIME = 7;
constexpr unsigned BITS_PER_BYTE = 8;
// The offsets of the version, the entry count and the written time of the
// header.
constexpr std::size_t VERSION_OFFSET = 8;
constexpr std::size_t COUNT_OFFSET = 12;
constexpr std::size_t HEADER_TIME = 32;
// The last byte of a time, which holds its sign bit.
constexpr std::size_t TIME_HIGH_BYTE = 7;
constexpr std::byte SIGN_BIT{0x80};
// The first entry flag that is no flag.
constexpr std::byte UNKNOWN_ENTRY_FLAG{8};
constexpr std::size_t ENTRY_RESERVED_BYTES = 6;
// "drv-1" has 5 bytes: its padding starts there.
constexpr std::size_t FIRST_NAME_BYTES = 5;
// Times of the table tests.
constexpr std::int64_t EARLY = 10;
constexpr std::int64_t LATE = 20;
constexpr std::int64_t LATEST = 30;
constexpr std::int64_t LATER = 5;

BootId boot_of(std::uint8_t byte) {
    BootId boot{};
    boot.fill(byte);
    return boot;
}

// A file of this boot with an entry of this boot, one of another boot, and
// one TRIPPED without synchronisation.
AliveFile sample_file() {
    AliveFile file;
    file.written = {.written_time_ns = TIME,
                    .written_boottime_ns = BOOT_TIME,
                    .boot_id = boot_of(THIS_BOOT_BYTE),
                    .clock_synced = true};
    file.entries = {
        {"drv-1",
         {.written_time_ns = TIME - 1,
          .written_boottime_ns = BOOT_TIME - 1,
          .boot_id = boot_of(THIS_BOOT_BYTE),
          .clock_synced = true},
         false},
        {"io",
         {.written_time_ns = TIME - 2,
          .written_boottime_ns = OTHER_BOOT_TIME,
          .boot_id = boot_of(OTHER_BOOT_BYTE),
          .clock_synced = true},
         false},
        {"web",
         {.written_time_ns = TIME - 3,
          .written_boottime_ns = BOOT_TIME - 3,
          .boot_id = boot_of(THIS_BOOT_BYTE),
          .clock_synced = false},
         true},
    };
    return file;
}

Bytes encoded(const AliveFile& file) {
    std::string detail;
    Result<Bytes> bytes = encode_alive_file(file, detail);
    EXPECT_TRUE(bytes.ok()) << detail;
    return bytes.ok() ? std::move(bytes).value() : Bytes{};
}

// `bytes` with a new CRC, so that a test reaches the check after it.
Bytes resealed(Bytes bytes) {
    bytes.resize(bytes.size() - sizeof(std::uint32_t));
    Bytes crc;
    codec::put(crc, crc32(bytes));
    bytes.insert(bytes.end(), crc.begin(), crc.end());
    return bytes;
}

// True if `bytes` is refused with DATA_CORRUPT and a detail containing
// `why`.
::testing::AssertionResult refused(const Bytes& bytes, std::string_view why) {
    std::string detail;
    const Result<AliveFile> file = decode_alive_file(bytes, detail);
    if (file.ok()) {
        return ::testing::AssertionFailure() << "accepted";
    }
    if (file.status().code() != StatusCode::DATA_CORRUPT ||
        detail.find(why) == std::string::npos) {
        return ::testing::AssertionFailure() << "refused with: " << detail;
    }
    return ::testing::AssertionSuccess();
}

// Offsets in the file of `sample_file()`.
constexpr std::size_t HEADER_FLAGS = 48;
constexpr std::size_t HEADER_RESERVED = 52;
constexpr std::size_t FIRST_ENTRY = 56;
constexpr std::size_t ENTRY_FLAGS = 1;
constexpr std::size_t ENTRY_RESERVED = 2;
constexpr std::size_t ENTRY_TIME = 8;
constexpr std::size_t ENTRY_BOOT_ID = 24;
constexpr std::size_t ENTRY_NAME = 40;
// "drv-1": 5 bytes of name, 3 of padding.
constexpr std::size_t FIRST_ENTRY_BYTES = 48;
constexpr std::size_t SECOND_ENTRY = FIRST_ENTRY + FIRST_ENTRY_BYTES;

TEST(AliveFormat, AFileEncodesAndDecodesToItself) {
    const AliveFile file = sample_file();
    const Bytes bytes = encoded(file);
    std::string detail;
    const Result<AliveFile> decoded = decode_alive_file(bytes, detail);
    ASSERT_TRUE(decoded.ok()) << detail;
    EXPECT_EQ(decoded.value(), file);
    EXPECT_EQ(encoded(decoded.value()), bytes);
}

TEST(AliveFormat, TheHeaderAndEntriesAreAtTheirOffsets) {
    const Bytes bytes = encoded(sample_file());
    ASSERT_EQ(bytes.size(), FIRST_ENTRY + (3 * FIRST_ENTRY_BYTES) + 4);
    const std::string magic(std::bit_cast<const char*>(bytes.data()), 8);
    EXPECT_EQ(magic, "SCADAALV");
    // THIS_BOOT for drv-1, with no boot_id written; io spells its own out.
    EXPECT_EQ(bytes[FIRST_ENTRY + ENTRY_FLAGS],
              std::byte{ALIVE_ENTRY_CLOCK_SYNCED | ALIVE_ENTRY_THIS_BOOT});
    EXPECT_EQ(bytes[FIRST_ENTRY + ENTRY_BOOT_ID], std::byte{0});
    EXPECT_EQ(bytes[SECOND_ENTRY + ENTRY_FLAGS],
              std::byte{ALIVE_ENTRY_CLOCK_SYNCED});
    EXPECT_EQ(bytes[SECOND_ENTRY + ENTRY_BOOT_ID], std::byte{OTHER_BOOT_BYTE});
    EXPECT_EQ(bytes[FIRST_ENTRY + ENTRY_NAME], std::byte{'d'});
}

TEST(AliveFormat, AnEmptyFileIsValid) {
    const AliveFile file;
    const Bytes bytes = encoded(file);
    EXPECT_EQ(bytes.size(), ALIVE_HEADER_BYTES + 4);
    std::string detail;
    EXPECT_TRUE(decode_alive_file(bytes, detail).ok()) << detail;
}

TEST(AliveFormat, EveryTruncationAndEveryChangedBitIsRefused) {
    const Bytes bytes = encoded(sample_file());
    for (std::size_t size = 0; size < bytes.size(); ++size) {
        std::string detail;
        ASSERT_FALSE(
            decode_alive_file(std::span(bytes).first(size), detail).ok())
            << size;
    }
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        for (unsigned bit = 0; bit < BITS_PER_BYTE; ++bit) {
            Bytes changed = bytes;
            changed[i] ^= std::byte{static_cast<unsigned char>(1U << bit)};
            std::string detail;
            ASSERT_FALSE(decode_alive_file(changed, detail).ok())
                << i << ":" << bit;
        }
    }
}

TEST(AliveFormat, AWrongMagicOrVersionIsRefused) {
    Bytes bytes = encoded(sample_file());
    bytes[0] = std::byte{'X'};
    EXPECT_TRUE(refused(resealed(bytes), "magic"));
    bytes = encoded(sample_file());
    bytes[VERSION_OFFSET] = std::byte{2};
    EXPECT_TRUE(refused(resealed(bytes), "version"));
}

TEST(AliveFormat, ACountThatDoesNotFitIsRefused) {
    Bytes bytes = encoded(sample_file());
    bytes[COUNT_OFFSET] = std::byte{4};
    EXPECT_TRUE(refused(resealed(bytes), "count"));
    const AliveFile file;
    Bytes empty = encoded(file);
    // 1025, little-endian.
    empty[COUNT_OFFSET] = std::byte{0x01};
    empty[COUNT_OFFSET + 1] = std::byte{0x04};
    EXPECT_TRUE(refused(resealed(empty), "count"));
}

TEST(AliveFormat, ReservedPaddingAndUnknownFlagsAreRefused) {
    const Bytes good = encoded(sample_file());
    Bytes bytes = good;
    bytes[HEADER_FLAGS] |= std::byte{2};
    EXPECT_TRUE(refused(resealed(bytes), "unknown flag"));
    bytes = good;
    bytes[HEADER_RESERVED] = std::byte{1};
    EXPECT_TRUE(refused(resealed(bytes), "reserved"));
    bytes = good;
    bytes[FIRST_ENTRY + ENTRY_FLAGS] |= UNKNOWN_ENTRY_FLAG;
    EXPECT_TRUE(refused(resealed(bytes), "unknown flag"));
    for (std::size_t i = 0; i < ENTRY_RESERVED_BYTES; ++i) {
        bytes = good;
        bytes[FIRST_ENTRY + ENTRY_RESERVED + i] = std::byte{1};
        EXPECT_TRUE(refused(resealed(bytes), "reserved")) << i;
    }
    bytes = good;
    bytes[FIRST_ENTRY + ENTRY_NAME + FIRST_NAME_BYTES] = std::byte{1};
    EXPECT_TRUE(refused(resealed(bytes), "padding"));
}

TEST(AliveFormat, NamesThatAreNoProcessNamesOrOutOfOrderAreRefused) {
    const Bytes good = encoded(sample_file());
    Bytes bytes = good;
    bytes[FIRST_ENTRY + ENTRY_NAME] = std::byte{'D'};
    EXPECT_TRUE(refused(resealed(bytes), "process name"));
    bytes = good;
    bytes[FIRST_ENTRY] = std::byte{0};  // length 0
    EXPECT_TRUE(refused(resealed(bytes), "process name"));
    // io before drv-1: out of order.
    bytes = good;
    bytes[SECOND_ENTRY + ENTRY_NAME] = std::byte{'a'};
    bytes[SECOND_ENTRY + ENTRY_NAME + 1] = std::byte{'a'};
    EXPECT_TRUE(refused(resealed(bytes), "out of order"));
    // A name twice.
    AliveFile twice = sample_file();
    twice.entries[1].process = "drv-1";
    std::string detail;
    EXPECT_EQ(encode_alive_file(twice, detail).status().code(),
              StatusCode::INVALID_ARGUMENT);
    twice.entries[1].process = "drv-0";
    EXPECT_EQ(encode_alive_file(twice, detail).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

TEST(AliveFormat, ANegativeTimeIsRefused) {
    const Bytes good = encoded(sample_file());
    Bytes bytes = good;
    bytes[FIRST_ENTRY + ENTRY_TIME + TIME_HIGH_BYTE] = SIGN_BIT;
    EXPECT_TRUE(refused(resealed(bytes), "below 0"));
    bytes = good;
    bytes[HEADER_TIME + TIME_HIGH_BYTE] = SIGN_BIT;
    EXPECT_TRUE(refused(resealed(bytes), "below 0"));
    AliveFile file = sample_file();
    file.entries[0].stamp.written_boottime_ns = -1;
    std::string detail;
    EXPECT_EQ(encode_alive_file(file, detail).status().code(),
              StatusCode::INVALID_ARGUMENT);
}

TEST(AliveFormat, ThisBootNeedsABootIdInTheHeaderAndNoneInTheEntry) {
    // THIS_BOOT under a header without a boot_id.
    AliveFile file = sample_file();
    file.written.boot_id = {};
    for (AliveEntry& entry : file.entries) {
        entry.stamp.boot_id = boot_of(OTHER_BOOT_BYTE);
    }
    Bytes bytes = encoded(file);
    bytes[FIRST_ENTRY + ENTRY_FLAGS] |= std::byte{ALIVE_ENTRY_THIS_BOOT};
    for (std::size_t i = 0; i < BOOT_ID_BYTES; ++i) {
        bytes[FIRST_ENTRY + ENTRY_BOOT_ID + i] = std::byte{0};
    }
    EXPECT_TRUE(refused(resealed(bytes), "no boot_id"));
    // A boot_id beside THIS_BOOT.
    bytes = encoded(sample_file());
    bytes[FIRST_ENTRY + ENTRY_BOOT_ID] = std::byte{1};
    EXPECT_TRUE(refused(resealed(bytes), "beside THIS_BOOT"));
    // The header's boot_id spelled out: not the bytes the encoder writes.
    bytes = encoded(sample_file());
    bytes[FIRST_ENTRY + ENTRY_FLAGS] = std::byte{ALIVE_ENTRY_CLOCK_SYNCED};
    for (std::size_t i = 0; i < BOOT_ID_BYTES; ++i) {
        bytes[FIRST_ENTRY + ENTRY_BOOT_ID + i] = std::byte{THIS_BOOT_BYTE};
    }
    EXPECT_TRUE(refused(resealed(bytes), "spells out"));
}

TEST(AliveFormat, BytesAfterTheLastEntryAreRefused) {
    Bytes bytes = encoded(sample_file());
    bytes.insert(bytes.end() - 4, std::byte{0});
    EXPECT_TRUE(refused(resealed(bytes), "follow"));
}

TEST(AliveFormat, MoreThanTheLimitOfEntriesCannotBeWritten) {
    AliveFile file;
    // Names of one length, in order: "p" and five digits.
    constexpr std::size_t FIRST_NAME = 10000;
    for (std::size_t i = 0; i <= MAX_ALIVE_ENTRIES; ++i) {
        file.entries.push_back(
            {"p" + std::to_string(FIRST_NAME + i), {}, false});
    }
    std::string detail;
    EXPECT_EQ(encode_alive_file(file, detail).status().code(),
              StatusCode::INVALID_ARGUMENT);
    file.entries.pop_back();
    const Bytes bytes = encoded(file);
    EXPECT_LE(bytes.size(), MAX_ALIVE_FILE_BYTES);
    EXPECT_TRUE(decode_alive_file(bytes, detail).ok()) << detail;
}

class AliveRead : public scada::tag::testing::TempDatabase {
protected:
    void SetUp() override {
        TempDatabase::SetUp();
        directory_ = scada::tag::testing::open_directory(base());
    }
    [[nodiscard]] int dir() const { return directory_.get(); }

    void put(const Bytes& bytes) const {
        std::ofstream out(base() / ".alive", std::ios::binary);
        out.write(std::bit_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }

    [[nodiscard]] StatusCode read_code() const {
        std::string detail;
        return read_alive_file(dir(), uid(), detail).status().code();
    }

private:
    Fd directory_;
};

TEST_F(AliveRead, AWrittenFileIsReadBack) {
    std::string detail;
    ASSERT_TRUE(write_alive_file(dir(), sample_file(), detail).ok()) << detail;
    const Result<AliveFile> file = read_alive_file(dir(), uid(), detail);
    ASSERT_TRUE(file.ok()) << detail;
    EXPECT_EQ(file.value(), sample_file());
    struct stat info {};
    ASSERT_EQ(::stat((base() / ".alive").c_str(), &info), 0);
    EXPECT_EQ(info.st_mode & 07777U, 0640U);
    EXPECT_EQ(find_alive(file.value(), "io")->stamp.written_boottime_ns, 7);
    EXPECT_EQ(find_alive(file.value(), "nobody"), nullptr);
}

TEST_F(AliveRead, NoFileIsNotFound) {
    EXPECT_EQ(read_code(), StatusCode::NOT_FOUND);
}

TEST_F(AliveRead, ASymbolicLinkASecondNameAndAnotherOwnerAreRefused) {
    put(encoded(sample_file()));
    std::filesystem::create_hard_link(base() / ".alive", base() / "second");
    EXPECT_EQ(read_code(), StatusCode::DATA_CORRUPT);
    std::filesystem::remove(base() / "second");
    EXPECT_EQ(read_code(), StatusCode::OK);
    std::filesystem::rename(base() / ".alive", base() / "target");
    std::filesystem::create_symlink("target", base() / ".alive");
    EXPECT_EQ(read_code(), StatusCode::DATA_CORRUPT);
    std::string detail;
    EXPECT_EQ(read_alive_file(dir(), uid() + 1, detail).status().code(),
              StatusCode::DATA_CORRUPT);  // the link, before the owner
    std::filesystem::remove(base() / ".alive");
    std::filesystem::rename(base() / "target", base() / ".alive");
    EXPECT_EQ(read_alive_file(dir(), uid() + 1, detail).status().code(),
              StatusCode::PERMISSION_DENIED);
}

TEST_F(AliveRead, AFileAboveTheSizeLimitIsRefused) {
    put(Bytes(MAX_ALIVE_FILE_BYTES + 1));
    EXPECT_EQ(read_code(), StatusCode::DATA_CORRUPT);
}

TEST_F(AliveRead, TheTemporaryOfTheAliveFileIsRemovedAtStart) {
    put(encoded(sample_file()));
    { std::ofstream(base() / ".tmp.alive.12345"); }
    { std::ofstream(base() / ".tmp.alive.x"); }
    EXPECT_EQ(remove_retain_temporaries(dir()), 1U);
    EXPECT_TRUE(std::filesystem::exists(base() / ".alive"));
    EXPECT_TRUE(std::filesystem::exists(base() / ".tmp.alive.x"));
}

// The table of scada-tagd.
RetainClockSample sample_at(std::int64_t time) {
    return {.realtime_ns = time,
            .boottime_ns = time,
            .boot_id = boot_of(THIS_BOOT_BYTE),
            .clock_synced = true};
}

TEST(AliveTableTest, TheFirstLookIsDueThenOnlyAPeriodAfterAMove) {
    AliveTable table(PERIOD);
    EXPECT_TRUE(table.due(0));
    table.submitted(0);
    EXPECT_FALSE(table.due(PERIOD));  // nothing moved
    table.see("io", sample_at(1), false);
    EXPECT_FALSE(table.due(PERIOD - 1));
    EXPECT_TRUE(table.due(PERIOD));
    table.submitted(PERIOD);
    EXPECT_FALSE(table.moved());
    // The same stamp again is no move.
    table.see("io", sample_at(1), false);
    EXPECT_FALSE(table.moved());
    EXPECT_FALSE(table.due(3 * PERIOD));
}

TEST(AliveTableTest, AFailedWriteIsTriedAgainAPeriodLater) {
    AliveTable table(PERIOD);
    table.submitted(0);
    table.failed();
    EXPECT_FALSE(table.due(PERIOD - 1));
    EXPECT_TRUE(table.due(PERIOD));
}

TEST(AliveTableTest, EntriesFoundAtStartAreCarriedUntilTheirProcessIsSeen) {
    AliveTable table(PERIOD);
    table.load(sample_file());
    // The first file holds what was found, untouched.
    const AliveFile first = table.file(sample_at(TIME));
    EXPECT_EQ(first.entries, sample_file().entries);
    EXPECT_EQ(first.written.written_time_ns, TIME);
    // io is seen alive: its entry moves, the others stay.
    table.see("io", sample_at(TIME + LATER), false);
    const AliveFile second = table.file(sample_at(TIME + 6));
    EXPECT_EQ(find_alive(second, "io")->stamp.written_time_ns, TIME + LATER);
    EXPECT_EQ(*find_alive(second, "drv-1"), sample_file().entries[0]);
    EXPECT_EQ(*find_alive(second, "web"), sample_file().entries[2]);
}

TEST(AliveTableTest, AnEntryThatIsNotSeenAgainKeepsItsLastStamp) {
    AliveTable table(PERIOD);
    table.see("io", sample_at(EARLY), false);
    table.see("web", sample_at(EARLY), false);
    table.see("io", sample_at(LATE), false);  // web died after EARLY
    const AliveFile file = table.file(sample_at(LATEST));
    EXPECT_EQ(find_alive(file, "io")->stamp.written_time_ns, LATE);
    EXPECT_EQ(find_alive(file, "web")->stamp.written_time_ns, EARLY);
}

// Decision D-171: TRIPPED freezes the stamp at the last sight without it.
TEST(AliveTableTest, ATrippedSightKeepsTheLastStampWithoutTripped) {
    AliveTable table(PERIOD);
    table.see("io", sample_at(EARLY), false);
    table.submitted(0);
    table.see("io", sample_at(LATE), true);
    ASSERT_NE(table.find("io"), nullptr);
    EXPECT_TRUE(table.find("io")->tripped);
    EXPECT_EQ(table.find("io")->stamp.written_time_ns,
              sample_at(EARLY).realtime_ns);
    EXPECT_TRUE(table.moved());  // TRIPPED is new
    table.submitted(1);
    table.see("io", sample_at(LATEST), true);
    EXPECT_EQ(table.find("io")->stamp.written_time_ns,
              sample_at(EARLY).realtime_ns);
    EXPECT_FALSE(table.moved());
    // Seen without it again: stamped, TRIPPED gone.
    table.see("io", sample_at(LATEST), false);
    EXPECT_FALSE(table.find("io")->tripped);
    EXPECT_EQ(table.find("io")->stamp.written_time_ns,
              sample_at(LATEST).realtime_ns);
}

TEST(AliveTableTest, AProcessSeenOnlyTrippedGetsNoEntry) {
    AliveTable table(PERIOD);
    table.see("io", sample_at(EARLY), true);
    EXPECT_EQ(table.find("io"), nullptr);
    EXPECT_FALSE(table.moved());
}

TEST(AliveTableTest, AProcessInNoWatchedGenerationIsDropped) {
    AliveTable table(PERIOD);
    table.load(sample_file());
    table.submitted(0);
    table.keep_only([](std::string_view process) { return process != "web"; });
    EXPECT_EQ(table.size(), 2U);
    EXPECT_EQ(table.find("web"), nullptr);
    EXPECT_TRUE(table.moved());
}

}  // namespace
