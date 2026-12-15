// Reading the version store: `active`, a version opened once, and the
// version of a generation (configuration schemas 13.2, 13.5).

#include "scada/confstore/store.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confstore {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view HASH_A =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr std::string_view HASH_B =
    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr std::int64_t SOME_TIME_MS = 1000;
constexpr std::size_t SMALL = 5;
constexpr std::size_t READ_BOUND = 64;
constexpr std::size_t STATUS_BOUND = 4096;
constexpr std::size_t LONG_TARGET = 70;

void write_text(const fs::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    ASSERT_TRUE(out.good()) << path;
}

std::string meta_text(VersionNumber number, std::string_view config_hash) {
    Meta meta;
    meta.version = number;
    meta.author = {0, "root"};
    meta.time_ms = SOME_TIME_MS;
    meta.config_id = std::string(DIGEST_TEXT_BYTES, 'c');
    meta.config_hash = std::string(config_hash);
    meta.expanded_format = "1";
    const Result<std::string> text = write_meta(meta);
    EXPECT_TRUE(text.ok());
    return text.ok() ? text.value() : std::string();
}

class StoreTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::optional<test::TempDirectory> temp =
            test::TempDirectory::create("scada-confstore-");
        if (!temp.has_value()) {
            GTEST_FAIL() << "no temporary directory";
        }
        root_ = temp.value().path();
        temp_.emplace(std::move(temp).value());
        fs::create_directory(versions());
    }

    [[nodiscard]] fs::path root() const { return root_; }
    [[nodiscard]] fs::path versions() const { return root() / "versions"; }

    // `versions/<n>` with its meta.json and a tag-set.json that names it.
    void add_version(VersionNumber number, std::string_view config_hash) {
        const fs::path dir = versions() / version_name(number);
        fs::create_directory(dir);
        write_text(dir / "meta.json", meta_text(number, config_hash));
        write_text(dir / "tag-set.json", "tag set " + version_name(number));
    }

    void set_active(VersionNumber number) { set_link(link_target(number)); }

    void set_link(const std::string& target) {
        const fs::path temporary = root() / "active.tmp";
        fs::create_symlink(target, temporary);
        fs::rename(temporary, root() / "active");
    }

    // The version of the generation of `config_hash`, the report dropped.
    [[nodiscard]] Result<Version> choose(std::string_view config_hash) const {
        ChoiceReport report;
        return open_store().version_for_generation(config_hash, report);
    }

    [[nodiscard]] Store open_store() const {
        Result<Store> store = Store::open(root().string());
        if (!store.ok()) {
            // A fixture that cannot open its own directory is broken.
            std::abort();
        }
        return std::move(store).value();
    }

private:
    std::optional<test::TempDirectory> temp_;
    fs::path root_;
};

TEST_F(StoreTest, TheRootMustBeADirectory) {
    EXPECT_EQ(Store::open((root() / "missing").string()).status().code(),
              StatusCode::NOT_FOUND);
    write_text(root() / "file", "x");
    EXPECT_EQ(Store::open((root() / "file").string()).status().code(),
              StatusCode::FAILED_PRECONDITION);
}

// A store that cannot be reached as configured is a precondition, not an
// I/O error: a retry would not open it (#437, Q14 of D-292).
TEST_F(StoreTest, AStoreThroughALinkLoopIsAPrecondition) {
    fs::create_symlink(root() / "b", root() / "a");
    fs::create_symlink(root() / "a", root() / "b");
    const Result<Store> store = Store::open((root() / "a").string());
    EXPECT_EQ(store.status().code(), StatusCode::FAILED_PRECONDITION);
    EXPECT_EQ(store.status().message(), "the version store cannot be opened");
}

// A name longer than NAME_MAX: ENAMETOOLONG on every Linux file system,
// whatever the build directory's path.
TEST_F(StoreTest, AStoreOfTooLongANameIsAPrecondition) {
    constexpr std::size_t TOO_LONG = 300;
    const std::string name(TOO_LONG, 'a');
    EXPECT_EQ(Store::open((root() / name).string()).status().code(),
              StatusCode::FAILED_PRECONDITION);
}

TEST_F(StoreTest, NoActiveBeforeTheFirstCommit) {
    const Store store = open_store();
    EXPECT_EQ(store.active_number().status().code(), StatusCode::NOT_FOUND);
    EXPECT_EQ(store.open_active().status().code(), StatusCode::NOT_FOUND);
    ChoiceReport report;
    EXPECT_EQ(store.version_for_generation(HASH_A, report).status().code(),
              StatusCode::NOT_FOUND);
}

TEST_F(StoreTest, ActiveNamesAVersion) {
    add_version(1, HASH_A);
    add_version(2, HASH_B);
    set_active(2);
    const Store store = open_store();
    const Result<VersionNumber> number = store.active_number();
    ASSERT_TRUE(number.ok());
    EXPECT_EQ(number.value(), 2U);
    const Result<Version> active = store.open_active();
    ASSERT_TRUE(active.ok());
    EXPECT_EQ(active.value().number, 2U);
    EXPECT_EQ(active.value().meta.version, 2U);
    EXPECT_EQ(active.value().meta.config_hash, HASH_B);
}

TEST_F(StoreTest, AnActiveOfAnotherFormIsRefused) {
    add_version(1, HASH_A);
    const Store store = open_store();
    for (const std::string& target :
         {std::string("versions/01"), (versions() / "1").string(),
          std::string("./versions/1"), std::string("versions/1/"),
          std::string(LONG_TARGET, 'x')}) {
        set_link(target);
        EXPECT_EQ(store.active_number().status().code(),
                  StatusCode::DATA_CORRUPT)
            << target;
    }
    fs::remove(root() / "active");
    write_text(root() / "active", "versions/1");
    EXPECT_EQ(store.active_number().status().code(), StatusCode::DATA_CORRUPT);
}

TEST_F(StoreTest, AVersionMustBeWhole) {
    const Store store = open_store();
    EXPECT_EQ(store.open_version(1).status().code(), StatusCode::NOT_FOUND);
    EXPECT_EQ(store.open_version(0).status().code(),
              StatusCode::INVALID_ARGUMENT);

    fs::create_directory(versions() / "1");
    EXPECT_EQ(store.open_version(1).status().code(), StatusCode::DATA_CORRUPT);

    write_text(versions() / "1" / "meta.json", meta_text(2, HASH_A));
    EXPECT_EQ(store.open_version(1).status().code(), StatusCode::DATA_CORRUPT);

    write_text(versions() / "1" / "meta.json", "{}");
    EXPECT_EQ(store.open_version(1).status().code(), StatusCode::DATA_CORRUPT);

    add_version(2, HASH_A);
    fs::create_directory_symlink(versions() / "2", versions() / "3");
    EXPECT_EQ(store.open_version(3).status().code(), StatusCode::DATA_CORRUPT);

    fs::create_directory(versions() / "4");
    fs::create_symlink(versions() / "2" / "meta.json",
                       versions() / "4" / "meta.json");
    EXPECT_EQ(store.open_version(4).status().code(), StatusCode::DATA_CORRUPT);
}

TEST_F(StoreTest, AnOpenedVersionStaysWhenActiveSwitches) {
    add_version(1, HASH_A);
    add_version(2, HASH_B);
    set_active(1);
    const Store store = open_store();
    const Result<Version> opened = store.open_active();
    ASSERT_TRUE(opened.ok());
    set_active(2);
    const Result<std::string> tag_set =
        read_file_at(opened.value().dir.get(), "tag-set.json", READ_BOUND);
    ASSERT_TRUE(tag_set.ok());
    EXPECT_EQ(tag_set.value(), "tag set 1");
    const Result<Version> now = store.open_active();
    ASSERT_TRUE(now.ok());
    EXPECT_EQ(now.value().number, 2U);
}

TEST_F(StoreTest, TheEntriesOfVersionsAreClassified) {
    add_version(1, HASH_A);
    fs::create_directory(versions() / "2.tmp");
    fs::create_directory(versions() / "3.del");
    write_text(versions() / "notes", "x");
    const Store store = open_store();
    Result<VersionListing> listing = store.list_versions();
    ASSERT_TRUE(listing.ok());
    std::vector<std::pair<EntryKind, VersionNumber>> found;
    for (const VersionEntry& entry : listing.value().entries) {
        found.emplace_back(entry.kind, entry.number);
    }
    std::sort(found.begin(), found.end());
    const std::vector<std::pair<EntryKind, VersionNumber>> expected = {
        {EntryKind::VERSION, 1},
        {EntryKind::TEMPORARY, 2},
        {EntryKind::REMOVING, 3}};
    EXPECT_EQ(found, expected);
    EXPECT_EQ(listing.value().ignored, 1U);
    EXPECT_EQ(listing.value().ignored_names, std::vector<std::string>{"notes"});
}

TEST_F(StoreTest, JunkInVersionsDoesNotCountTowardItsBound) {
    // More junk than the bound of entries: it is ignored and counted, its
    // first names kept for the log, and the store still reads.
    add_version(1, HASH_A);
    set_active(1);
    for (std::size_t i = 0; i < MAX_VERSION_ENTRIES + 1; ++i) {
        write_text(versions() / ("junk-" + std::to_string(i)), "");
    }
    const Store store = open_store();
    const Result<VersionListing> listing = store.list_versions();
    ASSERT_TRUE(listing.ok());
    EXPECT_EQ(listing.value().entries.size(), 1U);
    EXPECT_EQ(listing.value().ignored, MAX_VERSION_ENTRIES + 1);
    EXPECT_EQ(listing.value().ignored_names.size(), MAX_IGNORED_NAMES);
    ChoiceReport report;
    EXPECT_TRUE(store.version_for_generation(HASH_A, report).ok());
}

TEST_F(StoreTest, TheActiveVersionServesItsOwnGeneration) {
    add_version(1, HASH_A);
    add_version(2, HASH_A);
    set_active(2);
    const Result<Version> chosen = choose(HASH_A);
    ASSERT_TRUE(chosen.ok());
    EXPECT_EQ(chosen.value().number, 2U);
}

TEST_F(StoreTest, AnOlderGenerationGetsTheNewestVersionNotNewerThanActive) {
    // Between G1 and G2 (13.5): `active` carries another config_hash than
    // the generation still current.
    add_version(1, HASH_A);
    add_version(2, HASH_A);
    add_version(3, HASH_B);
    // A refused version newer than active carries the hash too; it never
    // ran, and is not chosen.
    add_version(4, HASH_A);
    set_active(3);
    const Result<Version> chosen = choose(HASH_A);
    ASSERT_TRUE(chosen.ok());
    EXPECT_EQ(chosen.value().number, 2U);
}

TEST_F(StoreTest, ADamagedVersionFailsTheChoiceClosed) {
    // An older version with the same hash may hold other addresses or
    // fail-safe actions: the choice never falls back to it past a damaged
    // newer one.
    add_version(1, HASH_A);
    add_version(2, HASH_A);
    add_version(3, HASH_B);
    set_active(3);
    write_text(versions() / "2" / "meta.json", "damaged");
    fs::create_directory(versions() / "2.tmp");
    ChoiceReport report;
    EXPECT_EQ(
        open_store().version_for_generation(HASH_A, report).status().code(),
        StatusCode::DATA_CORRUPT);
    EXPECT_EQ(report.failed, 2U);
    EXPECT_TRUE(report.passed_over.empty());
}

// Retention as 13.2 does it: the version renamed to `<n>.del`, then
// emptied.
void remove_as_retention(const fs::path& versions, VersionNumber number) {
    const fs::path removing = versions / removing_name(number);
    fs::rename(versions / version_name(number), removing);
    fs::remove_all(removing);
}

TEST_F(StoreTest, AVersionRemovedWhileItIsReadIsPassedOver) {
    // Retention removes version 2 after its directory was opened and
    // before its meta.json is read: gone, not damaged.
    add_version(1, HASH_A);
    add_version(2, HASH_A);
    add_version(3, HASH_B);
    set_active(3);
    Store store = open_store();
    const fs::path dir = versions();
    store.set_step_hook_for_test(
        [&dir](Store::ReadStep where, VersionNumber number) {
            if (where == Store::ReadStep::BEFORE_META && number == 2) {
                remove_as_retention(dir, number);
            }
        });
    ChoiceReport report;
    const Result<Version> chosen = store.version_for_generation(HASH_A, report);
    ASSERT_TRUE(chosen.ok());
    EXPECT_EQ(chosen.value().number, 1U);
    EXPECT_EQ(report.passed_over, std::vector<VersionNumber>{2});
    EXPECT_EQ(report.failed, 0U);
}

TEST_F(StoreTest, AVersionRemovedAfterTheListingIsPassedOver) {
    add_version(1, HASH_A);
    add_version(2, HASH_A);
    add_version(3, HASH_B);
    set_active(3);
    Store store = open_store();
    const fs::path dir = versions();
    store.set_step_hook_for_test(
        [&dir](Store::ReadStep where, VersionNumber number) {
            if (where == Store::ReadStep::BEFORE_OPEN && number == 2) {
                remove_as_retention(dir, number);
            }
        });
    ChoiceReport report;
    const Result<Version> chosen = store.version_for_generation(HASH_A, report);
    ASSERT_TRUE(chosen.ok());
    EXPECT_EQ(chosen.value().number, 1U);
    EXPECT_EQ(report.passed_over, std::vector<VersionNumber>{2});
}

TEST_F(StoreTest, AVersionThatLosesItsMetaInPlaceIsDamaged) {
    // The same loss of meta.json with the version still under its name is
    // damage, and the choice fails closed.
    add_version(1, HASH_A);
    add_version(2, HASH_A);
    add_version(3, HASH_B);
    set_active(3);
    Store store = open_store();
    const fs::path dir = versions();
    store.set_step_hook_for_test(
        [&dir](Store::ReadStep where, VersionNumber number) {
            if (where == Store::ReadStep::BEFORE_META && number == 2) {
                fs::remove(dir / version_name(number) / "meta.json");
            }
        });
    ChoiceReport report;
    EXPECT_EQ(store.version_for_generation(HASH_A, report).status().code(),
              StatusCode::DATA_CORRUPT);
    EXPECT_EQ(report.failed, 2U);
    EXPECT_TRUE(report.passed_over.empty());
}

TEST_F(StoreTest, AnyOtherErrorOfAnOlderVersionIsReturned) {
    // versions/2 is a regular file, not a directory.
    add_version(1, HASH_A);
    write_text(versions() / "2", "not a directory");
    add_version(3, HASH_B);
    set_active(3);
    ChoiceReport report;
    EXPECT_FALSE(open_store().version_for_generation(HASH_A, report).ok());
    EXPECT_EQ(report.failed, 2U);
}

TEST_F(StoreTest, AVersionGoneBehindTheLinkIsUnavailable) {
    // `active` names a version that is not there: the link was read, so it
    // is not the first start (NOT_FOUND) but a version gone since.
    add_version(1, HASH_A);
    set_link(link_target(2));
    const Store store = open_store();
    EXPECT_EQ(store.open_active().status().code(), StatusCode::UNAVAILABLE);
    ChoiceReport report;
    EXPECT_EQ(store.version_for_generation(HASH_A, report).status().code(),
              StatusCode::UNAVAILABLE);
    EXPECT_EQ(report.failed, 2U);
}

TEST_F(StoreTest, ALinkedVersionDirectoryIsRefusedWhateverItsMetaSays) {
    // versions/3 is a link to a directory whose meta.json says version 3.
    const fs::path elsewhere = versions() / "elsewhere";
    fs::create_directory(elsewhere);
    write_text(elsewhere / "meta.json", meta_text(3, HASH_A));
    fs::create_directory_symlink(elsewhere, versions() / "3");
    const Store store = open_store();
    EXPECT_EQ(store.open_version(3).status().code(), StatusCode::DATA_CORRUPT);
}

TEST_F(StoreTest, NoVersionCarriesTheGeneration) {
    add_version(1, HASH_B);
    set_active(1);
    EXPECT_EQ(choose(HASH_A).status().code(), StatusCode::NOT_FOUND);
}

TEST_F(StoreTest, ADamagedActiveVersionIsAnError) {
    add_version(1, HASH_A);
    add_version(2, HASH_A);
    set_active(2);
    write_text(versions() / "2" / "meta.json", "damaged");
    EXPECT_EQ(choose(HASH_A).status().code(), StatusCode::DATA_CORRUPT);
}

TEST_F(StoreTest, ReadingAFile) {
    const Store store = open_store();
    write_text(root() / "small", "12345");
    const Result<std::string> text =
        read_file_at(store.descriptor(), "small", SMALL);
    ASSERT_TRUE(text.ok());
    EXPECT_EQ(text.value(), "12345");
    EXPECT_EQ(
        read_file_at(store.descriptor(), "small", SMALL - 1).status().code(),
        StatusCode::OUT_OF_RANGE);
    EXPECT_EQ(read_file_at(store.descriptor(), "none", SMALL).status().code(),
              StatusCode::NOT_FOUND);
    EXPECT_EQ(
        read_file_at(store.descriptor(), "versions", SMALL).status().code(),
        StatusCode::FAILED_PRECONDITION);
    ASSERT_EQ(::mkfifo((root() / "fifo").c_str(), S_IRUSR | S_IWUSR), 0);
    EXPECT_EQ(read_file_at(store.descriptor(), "fifo", SMALL).status().code(),
              StatusCode::FAILED_PRECONDITION);
    fs::create_symlink(root() / "small", root() / "link");
    EXPECT_EQ(read_file_at(store.descriptor(), "link", SMALL).status().code(),
              StatusCode::FAILED_PRECONDITION);
}

TEST(StoreRead, AFileThatGrewWhileReadIsRefused) {
    // A /proc file reports size 0 to fstat and has content.
    const Result<Store> proc = Store::open("/proc/self");
    ASSERT_TRUE(proc.ok());
    EXPECT_EQ(read_file_at(proc.value().descriptor(), "status", STATUS_BOUND)
                  .status()
                  .code(),
              StatusCode::IO_ERROR);
}

}  // namespace
}  // namespace scada::confstore
