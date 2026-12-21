// list_directory reads a directory with getdents64 into a buffer on the
// stack (D-319, #485): the same names, limit, order, completeness and
// errors as the readdir stream it replaced, and records checked against
// the bytes read.

#include "region_file.h"
#include "temp_database.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"

#include <gtest/gtest.h>

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using scada::Fd;
using scada::StatusCode;
using scada::tag::LIST_BUFFER_BYTES;
using scada::tag::list_directory;
using scada::tag::detail::dirent_record_at;
using scada::tag::detail::list_directory_up_to;
using scada::tag::testing::names_in;
using scada::tag::testing::open_directory;
using scada::tag::testing::TempDatabase;
using scada::tag::testing::touch;

using ListDirectory = TempDatabase;

// A short name: one read holds many of them.
constexpr std::size_t SHORT_LENGTH = 8;

// A name of `length` characters, unique for `number`.
std::string long_name(std::size_t number, std::size_t length) {
    std::string name = std::to_string(number) + "-";
    name.resize(length, 'n');
    return name;
}

TEST_F(ListDirectory, TheNamesAreSortedWithoutTheDotEntries) {
    for (const std::string_view name : {"b", "a", ".hidden", "c.1", "Z"}) {
        touch(base() / name);
    }
    std::filesystem::create_directory(base() / "sub");
    const Fd directory = open_directory(base());
    std::string detail;
    bool complete = false;
    const auto names = list_directory(directory.get(), detail, complete);
    ASSERT_TRUE(names.ok()) << detail;
    EXPECT_TRUE(complete);
    // Sorted by their bytes: upper case before the dot, the dot before
    // lower case.
    EXPECT_EQ(names.value(), (std::vector<std::string>{".hidden", "Z", "a", "b",
                                                       "c.1", "sub"}));
}

TEST_F(ListDirectory, AnEmptyDirectoryIsEmptyAndComplete) {
    const Fd directory = open_directory(base());
    std::string detail;
    bool complete = false;
    const auto names = list_directory(directory.get(), detail, complete);
    ASSERT_TRUE(names.ok()) << detail;
    EXPECT_TRUE(names.value().empty());
    EXPECT_TRUE(complete);
}

TEST_F(ListDirectory, ADirectoryOfManyLongNamesTakesSeveralReads) {
    // 300 names of 200 characters: about 66 KiB of records, eight or more
    // reads of LIST_BUFFER_BYTES.
    constexpr std::size_t COUNT = 300;
    constexpr std::size_t LENGTH = 200;
    static_assert(COUNT * LENGTH > 4 * LIST_BUFFER_BYTES);
    for (std::size_t number = 0; number < COUNT; ++number) {
        touch(base() / long_name(number, LENGTH));
    }
    const Fd directory = open_directory(base());
    std::string detail;
    bool complete = false;
    const auto names = list_directory(directory.get(), detail, complete);
    ASSERT_TRUE(names.ok()) << detail;
    EXPECT_TRUE(complete);
    EXPECT_EQ(names.value().size(), COUNT);
    EXPECT_EQ(names.value(), names_in(base()));
}

TEST_F(ListDirectory, TheLimitInTheMiddleOfABufferReturnsTheFirstOnly) {
    // 40 short names fit one read; a limit of 7 ends inside it.
    constexpr std::size_t COUNT = 40;
    constexpr std::size_t LIMIT = 7;
    for (std::size_t number = 0; number < COUNT; ++number) {
        touch(base() / long_name(number, SHORT_LENGTH));
    }
    const Fd directory = open_directory(base());
    std::string detail;
    bool complete = true;
    const auto names =
        list_directory_up_to(directory.get(), LIMIT, detail, complete);
    ASSERT_TRUE(names.ok()) << detail;
    EXPECT_FALSE(complete);
    ASSERT_EQ(names.value().size(), LIMIT);
    EXPECT_TRUE(std::ranges::is_sorted(names.value()));
    const std::vector<std::string> all = names_in(base());
    for (const std::string& name : names.value()) {
        EXPECT_TRUE(std::ranges::binary_search(all, name)) << name;
    }
}

TEST_F(ListDirectory, TheLimitPastTheFirstBufferReturnsTheFirstOnly) {
    // Long names, so that the limit falls in a later read than the first.
    constexpr std::size_t COUNT = 120;
    constexpr std::size_t LIMIT = 90;
    constexpr std::size_t LENGTH = 200;
    for (std::size_t number = 0; number < COUNT; ++number) {
        touch(base() / long_name(number, LENGTH));
    }
    const Fd directory = open_directory(base());
    std::string detail;
    bool complete = true;
    const auto names =
        list_directory_up_to(directory.get(), LIMIT, detail, complete);
    ASSERT_TRUE(names.ok()) << detail;
    EXPECT_FALSE(complete);
    EXPECT_EQ(names.value().size(), LIMIT);
}

TEST_F(ListDirectory, ExactlyTheLimitIsComplete) {
    constexpr std::size_t LIMIT = 10;
    for (std::size_t number = 0; number < LIMIT; ++number) {
        touch(base() / long_name(number, SHORT_LENGTH));
    }
    const Fd directory = open_directory(base());
    std::string detail;
    bool complete = false;
    const auto names =
        list_directory_up_to(directory.get(), LIMIT, detail, complete);
    ASSERT_TRUE(names.ok()) << detail;
    EXPECT_TRUE(complete);
    EXPECT_EQ(names.value(), names_in(base()));
}

TEST_F(ListDirectory, TheDotEntriesDoNotCountAgainstTheLimit) {
    // Two names and a limit of two: complete, though "." and ".." are read.
    touch(base() / "x");
    touch(base() / "y");
    const Fd directory = open_directory(base());
    std::string detail;
    bool complete = false;
    const auto names =
        list_directory_up_to(directory.get(), 2, detail, complete);
    ASSERT_TRUE(names.ok()) << detail;
    EXPECT_TRUE(complete);
    EXPECT_EQ(names.value(), (std::vector<std::string>{"x", "y"}));
}

TEST_F(ListDirectory, ADirectoryRemovedBeforeTheReadIsEmptyAndComplete) {
    // getdents64 fails with ENOENT on a removed directory; the C library's
    // readdir read that as the end (POSIX), and so does list_directory.
    const std::filesystem::path gone = base() / "gone";
    std::filesystem::create_directory(gone);
    const Fd directory = open_directory(gone);
    ASSERT_EQ(::rmdir(gone.c_str()), 0);
    std::string detail;
    bool complete = false;
    const auto names = list_directory(directory.get(), detail, complete);
    ASSERT_TRUE(names.ok()) << detail;
    EXPECT_TRUE(names.value().empty());
    EXPECT_TRUE(complete);
}

TEST_F(ListDirectory, ADescriptorThatIsNotADirectoryCannotBeOpened) {
    // Every error of the open maps the same way: ENOTDIR here, EACCES
    // too, which a test run as root cannot cause.
    touch(base() / "file");
    const Fd parent = open_directory(base());
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    const Fd regular(::openat(parent.get(), "file", O_RDONLY | O_CLOEXEC));
    ASSERT_TRUE(regular.valid());
    std::string detail;
    const auto names = list_directory(regular.get(), detail);
    ASSERT_FALSE(names.ok());
    EXPECT_EQ(names.status().code(), StatusCode::IO_ERROR);
    EXPECT_EQ(names.status().message(), "cannot open a directory");
    EXPECT_NE(detail.find("cannot open the directory: "), std::string::npos);
}

// --- The records of one read -------------------------------------------------

constexpr std::size_t LENGTH_AT = offsetof(dirent64, d_reclen);
constexpr std::size_t NAME_AT = offsetof(dirent64, d_name);
using RecordLength = decltype(dirent64{}.d_reclen);
// A buffer of bytes for the records, and a record that fits it twice.
constexpr std::size_t BYTES = 64;
constexpr std::size_t RECORD = 32;

// Writes a record of `length` bytes at `offset` of `bytes`, its name `name`,
// with a NUL after the name when `terminated`.
void put_record(std::span<char> bytes, std::size_t offset, std::size_t length,
                std::string_view name, bool terminated = true) {
    const auto raw = std::bit_cast<std::array<char, sizeof(RecordLength)>>(
        static_cast<RecordLength>(length));
    std::ranges::copy(raw, bytes.subspan(offset + LENGTH_AT).begin());
    std::ranges::copy(name, bytes.subspan(offset + NAME_AT).begin());
    if (terminated) {
        bytes[offset + NAME_AT + name.size()] = '\0';
    }
}

TEST(DirentRecords, AWellFormedRecordGivesItsLengthAndName) {
    std::array<char, BYTES> bytes{};
    put_record(bytes, 0, RECORD, "abc");
    const auto record = dirent_record_at(bytes, 0);
    ASSERT_TRUE(record.has_value());
    // NOLINTBEGIN(bugprone-unchecked-optional-access): asserted above
    EXPECT_EQ(record->length, RECORD);
    EXPECT_EQ(record->name, "abc");
    // The next record starts where this one's length says.
    put_record(bytes, RECORD, RECORD, "de");
    const auto next = dirent_record_at(bytes, record->length);
    ASSERT_TRUE(next.has_value());
    EXPECT_EQ(next->name, "de");
    // NOLINTEND(bugprone-unchecked-optional-access)
}

TEST(DirentRecords, ARecordShorterThanItsHeaderIsRefused) {
    std::array<char, BYTES> bytes{};
    put_record(bytes, 0, NAME_AT, "");
    EXPECT_FALSE(dirent_record_at(bytes, 0).has_value());
}

TEST(DirentRecords, ARecordRunningPastTheBytesReadIsRefused) {
    std::array<char, BYTES> bytes{};
    put_record(bytes, 0, BYTES + 1, "abc");
    EXPECT_FALSE(dirent_record_at(bytes, 0).has_value());
    // Fewer bytes left than a header.
    EXPECT_FALSE(
        dirent_record_at(std::span<const char>(bytes).first(NAME_AT), 0)
            .has_value());
    EXPECT_FALSE(dirent_record_at(bytes, bytes.size()).has_value());
    EXPECT_FALSE(dirent_record_at(bytes, bytes.size() + 1).has_value());
}

TEST(DirentRecords, ANameWithoutItsNulInsideTheRecordIsRefused) {
    std::array<char, BYTES> bytes{};
    bytes.fill('x');
    put_record(bytes, 0, RECORD, std::string(RECORD - NAME_AT, 'n'), false);
    EXPECT_FALSE(dirent_record_at(bytes, 0).has_value());
}

}  // namespace
