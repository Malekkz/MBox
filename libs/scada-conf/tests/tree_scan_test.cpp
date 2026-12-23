#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/config_id.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tree.h"
#include "scada/test/socket_path.h"
#include "scada/test/temp_directory.h"
#include "tree_internal.h"

#include <dirent.h>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

using Lines = std::vector<std::string>;

// Sizes of the small limits some tests set.
constexpr std::size_t SMALL_TREE_BYTES = 100;
constexpr std::size_t SYSTEM_BYTES = 60;
constexpr std::size_t FIRST_TAGS_BYTES = 40;
constexpr std::size_t SMALL_FILE_LIMIT = 10;
constexpr int HUGE_DIRECTORY = 100;

class TreeScan : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(temp_);
        if (temp_) {
            base_ = temp_->path();
        }
        root_ = base_ / "tree";
        fs::create_directory(root_);
    }

    // The temporary directory that holds the tree, for things outside it.
    [[nodiscard]] const fs::path& base() const { return base_; }
    [[nodiscard]] const fs::path& root() const { return root_; }
    void set_root(fs::path root) { root_ = std::move(root); }
    [[nodiscard]] const Tree& tree() const { return tree_; }
    [[nodiscard]] std::size_t error_count() const { return error_count_; }

    void write(const std::string& path, const std::string& content) {
        const fs::path full = root_ / path;
        fs::create_directories(full.parent_path());
        std::ofstream out(full, std::ios::binary);
        out << content;
        ASSERT_TRUE(out.good());
    }

    void write_size(const std::string& path, std::size_t size) {
        write(path, std::string(size, '#'));
    }

    // Scans the tree and returns the formatted errors, in report order.
    Lines scan(const ScanLimits& limits = {}) {
        Diagnostics diagnostics;
        Result<Tree> scanned = scan_tree(root_, diagnostics, limits);
        EXPECT_TRUE(scanned.ok());
        if (scanned.ok()) {
            tree_ = std::move(scanned).value();
        }
        Report report;
        diagnostics.move_into(report);
        error_count_ = report.error_count;
        Lines lines;
        lines.reserve(report.errors.size());
        for (const Diagnostic& diagnostic : report.errors) {
            lines.push_back(format(diagnostic));
        }
        return lines;
    }

    [[nodiscard]] Lines paths() const {
        Lines out;
        out.reserve(tree_.files.size());
        for (const TreeFile& file : tree_.files) {
            out.push_back(file.path);
        }
        return out;
    }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-conf-scan-");
    fs::path base_;
    fs::path root_;
    Tree tree_;
    std::size_t error_count_ = 0;
};

// Creates an empty file.
void touch(const fs::path& path) {
    const std::ofstream out(path);
    ASSERT_TRUE(out.good());
}

TEST_F(TreeScan, ReadsEveryFileOfTheTreeInPathOrder) {
    write("system.yaml", "a: 1\n");
    write("tags/b.yaml", "b");
    write("tags/a.yaml", "a");
    write("drivers/modbus/line1.yaml", "c");
    write("control/ps1_seq.st", "d");
    EXPECT_EQ(scan(), Lines{});
    EXPECT_EQ(paths(), (Lines{"control/ps1_seq.st", "drivers/modbus/line1.yaml",
                              "system.yaml", "tags/a.yaml", "tags/b.yaml"}));
    ASSERT_EQ(tree().files.size(), 5U);
    EXPECT_EQ(tree().files.at(2).content, "a: 1\n");
    EXPECT_EQ(tree().files.at(1).path_class.protocol, "modbus");
}

// Moves the position of the directory open on `dir` to its end, as a
// caller that read it would: a copy shares the position.
void read_to_the_end(int dir) {
    DIR* const stream = ::fdopendir(::dup(dir));
    ASSERT_NE(stream, nullptr);
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the stream belongs to this call alone
    while (::readdir(stream) != nullptr) {
    }
    ::closedir(stream);
}

// The paths of the tree scanned through `dir`.
Lines paths_through(int dir) {
    Diagnostics diagnostics;
    Result<Tree> scanned = scan_tree(dir, diagnostics);
    EXPECT_TRUE(scanned.ok()) << scanned.status().message();
    Lines found;
    if (scanned.ok()) {
        for (const TreeFile& file : scanned.value().files) {
            found.push_back(file.path);
        }
    }
    return found;
}

// The validation child reads the staged tree only through a directory
// descriptor it is given (13.1): the same files, in the same order, as the
// scan of the path, also after the caller has read the directory; the
// descriptor stays open. A descriptor of a file fails.
TEST_F(TreeScan, ADirectoryDescriptorReadsTheSameTree) {
    write("system.yaml", "a: 1\n");
    write("tags/b.yaml", "b");
    write("drivers/modbus/line1.yaml", "c");
    EXPECT_EQ(scan(), Lines{});
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd dir(::open(root().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    ASSERT_TRUE(dir.valid());
    read_to_the_end(dir.get());
    EXPECT_EQ(paths_through(dir.get()), paths());
    struct stat status {};
    EXPECT_EQ(::fstat(dir.get(), &status), 0);
    const std::string system_file = (root() / "system.yaml").string();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd file(::open(system_file.c_str(), O_RDONLY | O_CLOEXEC));
    Diagnostics diagnostics;
    EXPECT_EQ(scan_tree(file.get(), diagnostics).status().code(),
              StatusCode::NOT_FOUND);
}

// The digest of the tree open on `dir`, and the formatted errors of its
// stage 1.
struct Digested {
    Result<TreeDigest> digest;
    Lines lines;
};

Digested digest_through(
    int dir, const ScanLimits& limits = {},
    const std::function<void()>& between_passes = [] {}) {
    Diagnostics diagnostics;
    Digested out{
        .digest = digest_tree_with(dir, diagnostics, limits, between_passes),
        .lines = {}};
    Report report;
    diagnostics.move_into(report);
    for (const Diagnostic& diagnostic : report.errors) {
        out.lines.push_back(format(diagnostic));
    }
    return out;
}

Fd open_directory(const fs::path& path) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    return Fd(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
}

// Root computes config_id from the staged tree without holding it (13.1):
// the same problems, the same kept files and the id of the tree that
// `scan_tree` reads, also for files larger than a read.
TEST_F(TreeScan, ADigestIsTheIdOfTheTreeTheScanReads) {
    constexpr std::size_t LARGE = 200 * 1024 + 3;
    write("system.yaml", "a: 1\n");
    write_size("tags/large.yaml", LARGE);
    write("tags/a_b.yaml", "x");
    write("tags/a.yaml", "y");
    write("drivers/modbus/line1.yaml", "c");
    write("drivers/io/line1.yaml", "");
    write("notes.txt", "");
    write_size("control/big.st", MAX_STRUCTURED_TEXT_BYTES + 1);
    fs::create_symlink("a.yaml", root() / "tags" / "link.yaml");
    const Lines scanned = scan();
    ASSERT_EQ(scanned.size(), 3U) << ::testing::PrintToString(scanned);
    const Fd dir = open_directory(root());
    ASSERT_TRUE(dir.valid());
    const auto [digest, lines] = digest_through(dir.get());
    ASSERT_TRUE(digest.ok()) << digest.status().message();
    EXPECT_EQ(lines, scanned);
    EXPECT_EQ(digest.value().files, paths());
    EXPECT_EQ(digest.value().config_id, config_id(tree()));
}

TEST_F(TreeScan, ADigestKeepsTheTreeLimits) {
    write_size("system.yaml", SYSTEM_BYTES);
    write_size("tags/a.yaml", FIRST_TAGS_BYTES);
    write_size("tags/b.yaml", 1);
    const ScanLimits limits{.max_entries = MAX_TREE_FILES,
                            .max_tree_bytes = SMALL_TREE_BYTES,
                            .max_file_bytes = std::nullopt};
    const Lines scanned = scan(limits);
    ASSERT_EQ(scanned.size(), 1U);
    const Fd dir = open_directory(root());
    const auto [digest, lines] = digest_through(dir.get(), limits);
    ASSERT_TRUE(digest.ok());
    EXPECT_EQ(lines, scanned);
    EXPECT_EQ(digest.value().files, paths());
    EXPECT_EQ(digest.value().config_id, config_id(tree()));
}

// A file replaced, grown, shrunk or turned into a link between the passes
// is not hashed in place of the one stage 1 read.
TEST_F(TreeScan, ADigestFailsWhenTheTreeChangesBetweenThePasses) {
    const std::vector<std::pair<std::string, std::function<void()>>> changes{
        {"replaced",
         [this] {
             write("tags/new.yaml", "b");
             fs::rename(root() / "tags" / "new.yaml",
                        root() / "tags" / "a.yaml");
         }},
        {"grown", [this] { write("tags/a.yaml", "aa"); }},
        {"shrunk", [this] { write("tags/a.yaml", ""); }},
        {"removed", [this] { fs::remove(root() / "tags" / "a.yaml"); }},
        {"a link",
         [this] {
             fs::rename(root() / "tags", base() / "elsewhere");
             fs::create_directory_symlink(base() / "elsewhere",
                                          root() / "tags");
         }},
    };
    for (const auto& [name, change] : changes) {
        SCOPED_TRACE(name);
        fs::remove_all(root());
        fs::remove_all(base() / "elsewhere");
        fs::create_directory(root());
        write("system.yaml", "");
        write("tags/a.yaml", "a");
        const Fd dir = open_directory(root());
        const Result<TreeDigest> digest =
            digest_through(dir.get(), {}, change).digest;
        ASSERT_FALSE(digest.ok());
        EXPECT_EQ(digest.status().code(), StatusCode::IO_ERROR);
        EXPECT_EQ(digest.status().message(),
                  "the configuration tree changed while it was read");
    }
}

// What a sink was handed: each file's path, its announced length and its
// bytes; `fail_at` makes the call of that number fail.
class KeepingSink : public TreeSink {
public:
    struct File {
        std::string path;
        std::uint64_t length = 0;
        std::string bytes;
        bool ended = false;
    };

    Status begin_file(std::string_view path, std::uint64_t length) override {
        files_.push_back(File{.path = std::string(path),
                              .length = length,
                              .bytes = {},
                              .ended = false});
        return next();
    }
    Status write(std::string_view bytes) override {
        files_.back().bytes.append(bytes);
        return next();
    }
    Status end_file() override {
        files_.back().ended = true;
        return next();
    }

    [[nodiscard]] const std::vector<File>& files() const { return files_; }
    [[nodiscard]] std::size_t calls() const { return calls_; }
    void fail_at(std::size_t call) { fail_at_ = call; }

private:
    Status next() {
        ++calls_;
        return calls_ == fail_at_
                   ? Status(StatusCode::RESOURCE_EXHAUSTED, "the disk is full")
                   : Status();
    }

    std::vector<File> files_;
    std::size_t calls_ = 0;
    std::size_t fail_at_ = 0;
};

// `got` is the file `path` of `tree`, whole and ended.
void expect_kept(const KeepingSink::File& got, const std::string& path,
                 const Tree& tree) {
    SCOPED_TRACE(got.path);
    EXPECT_EQ(got.path, path);
    const auto kept = std::ranges::find_if(
        tree.files,
        [&got](const TreeFile& file) { return file.path == got.path; });
    ASSERT_NE(kept, tree.files.end());
    EXPECT_EQ(got.bytes, kept->content);
    EXPECT_EQ(got.length, kept->content.size());
    EXPECT_TRUE(got.ended);
}

// A commit copies the tree as it digests it (D-210, B1): the sink gets the
// files stage 1 kept, in byte order of their paths, each whole and ended.
TEST_F(TreeScan, ADigestHandsTheSinkWhatItDigests) {
    constexpr std::size_t LARGE = 200 * 1024 + 3;
    write("system.yaml", "a: 1\n");
    write_size("tags/large.yaml", LARGE);
    write("tags/a_b.yaml", "x");
    write("tags/a.yaml", "y");
    write("notes.txt", "");
    ASSERT_EQ(scan().size(), 1U);
    const Fd dir = open_directory(root());
    ASSERT_TRUE(dir.valid());
    Diagnostics diagnostics;
    KeepingSink sink;
    const Result<TreeDigest> digest =
        digest_tree(dir.get(), diagnostics, {}, sink);
    ASSERT_TRUE(digest.ok()) << digest.status().message();
    EXPECT_EQ(digest.value().config_id, config_id(tree()));
    ASSERT_EQ(sink.files().size(), tree().files.size());
    for (std::size_t i = 0; i < sink.files().size(); ++i) {
        expect_kept(sink.files()[i], digest.value().files[i], tree());
    }
}

// The sink's error is the result, and it is not called again.
TEST_F(TreeScan, ASinksErrorStopsTheDigest) {
    write("system.yaml", "a: 1\n");
    write("tags/a.yaml", "y");
    // Begin, write and end for each of the two files.
    constexpr std::size_t SINK_CALLS = 6;
    for (std::size_t call = 1; call <= SINK_CALLS; ++call) {
        SCOPED_TRACE(call);
        const Fd dir = open_directory(root());
        Diagnostics diagnostics;
        KeepingSink sink;
        sink.fail_at(call);
        const Result<TreeDigest> digest =
            digest_tree(dir.get(), diagnostics, {}, sink);
        ASSERT_FALSE(digest.ok());
        EXPECT_EQ(digest.status().code(), StatusCode::RESOURCE_EXHAUSTED);
        EXPECT_EQ(sink.calls(), call);
    }
}

TEST_F(TreeScan, ADigestOfAFileIsNotFound) {
    write("system.yaml", "");
    const std::string system_file = (root() / "system.yaml").string();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd file(::open(system_file.c_str(), O_RDONLY | O_CLOEXEC));
    Diagnostics diagnostics;
    EXPECT_EQ(digest_tree(file.get(), diagnostics).status().code(),
              StatusCode::NOT_FOUND);
}

TEST_F(TreeScan, AnEmptyFileIsRead) {
    write("system.yaml", "");
    EXPECT_EQ(scan(), Lines{});
    EXPECT_EQ(paths(), Lines{"system.yaml"});
}

TEST_F(TreeScan, AMissingSystemFileIsCF103) {
    write("tags/a.yaml", "a");
    EXPECT_EQ(scan(), Lines{"system.yaml:1:1: error CF-103: system.yaml is "
                            "missing"});
}

TEST_F(TreeScan, AnUnknownFileIsCF101) {
    write("system.yaml", "");
    write("notes.txt", "");
    write("tags/.a.yaml.swp", "");
    EXPECT_EQ(scan(), (Lines{"notes.txt:1:1: error CF-101: notes.txt is not a "
                             "file of the configuration tree",
                             "tags/.a.yaml.swp:1:1: error CF-101: "
                             "tags/.a.yaml.swp is not a file of the "
                             "configuration tree"}));
    EXPECT_EQ(paths(), Lines{"system.yaml"});
}

TEST_F(TreeScan, AnUnknownDirectoryIsRefusedAndNotRead) {
    write("system.yaml", "");
    write("drivers/foo/a.yaml", "");
    write("drivers/foo/b/c.yaml", "");
    write("templates/sub/a.yaml", "");
    EXPECT_EQ(scan(), (Lines{"drivers/foo:1:1: error CF-101: drivers/foo is "
                             "not a file of the configuration tree",
                             "templates/sub:1:1: error CF-101: templates/sub "
                             "is not a file of the configuration tree"}));
}

TEST_F(TreeScan, ASymbolicLinkIsRefusedAndNotFollowed) {
    write("system.yaml", "");
    const fs::path outside = base() / "outside.yaml";
    std::ofstream(outside) << "secret";
    fs::create_symlink(outside, root() / "areas.yaml");
    fs::create_directory(base() / "elsewhere");
    std::ofstream(base() / "elsewhere" / "a.yaml") << "x";
    fs::create_directory_symlink(base() / "elsewhere", root() / "tags");
    EXPECT_EQ(scan(), (Lines{"areas.yaml:1:1: error CF-101: areas.yaml is not "
                             "a file of the configuration tree",
                             "tags:1:1: error CF-101: tags is not a file of "
                             "the configuration tree"}));
    EXPECT_EQ(paths(), Lines{"system.yaml"});
}

TEST_F(TreeScan, ALinkThatPointsIntoTheTreeIsRefusedToo) {
    write("system.yaml", "");
    fs::create_symlink("system.yaml", root() / "areas.yaml");
    EXPECT_EQ(scan(), Lines{"areas.yaml:1:1: error CF-101: areas.yaml is not "
                            "a file of the configuration tree"});
}

ScanLimits stage_limits() {
    ScanLimits limits;
    limits.refuse_hard_links = true;
    return limits;
}

// `scadactl config stage` refuses a file with a second link (13.2), from
// inside the tree or outside it; validation reads a tree root staged and
// leaves the check off.
TEST_F(TreeScan, AHardLinkIsRefusedOnlyWhenAsked) {
    write("system.yaml", "");
    write("tags/a.yaml", "a");
    const fs::path outside = base() / "outside.yaml";
    std::ofstream(outside) << "secret";
    fs::create_hard_link(outside, root() / "areas.yaml");
    fs::create_hard_link(root() / "tags" / "a.yaml",
                         root() / "tags" / "b.yaml");
    EXPECT_EQ(scan(), Lines{});
    EXPECT_EQ(paths(), (Lines{"areas.yaml", "system.yaml", "tags/a.yaml",
                              "tags/b.yaml"}));
    EXPECT_EQ(scan(stage_limits()),
              (Lines{"areas.yaml:1:1: error CF-101: areas.yaml has more than "
                     "one link",
                     "tags/a.yaml:1:1: error CF-101: tags/a.yaml has more than "
                     "one link",
                     "tags/b.yaml:1:1: error CF-101: tags/b.yaml has more than "
                     "one link"}));
    EXPECT_EQ(paths(), Lines{"system.yaml"});
}

TEST_F(TreeScan, AFifoIsRefusedWithoutBlocking) {
    write("system.yaml", "");
    constexpr mode_t FIFO_MODE = 0600;
    ASSERT_EQ(mkfifo((root() / "areas.yaml").c_str(), FIFO_MODE), 0);
    EXPECT_EQ(scan(), Lines{"areas.yaml:1:1: error CF-101: areas.yaml is not "
                            "a file of the configuration tree"});
}

TEST_F(TreeScan, ASocketIsRefused) {
    write("system.yaml", "");
    const std::string path = (root() / "enums.yaml").string();
    const int socket_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(socket_fd, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    {
        const std::optional<std::string> problem =
            scada::test::unix_socket_path_problem(path);
        ASSERT_FALSE(problem.has_value()) << problem.value_or(std::string());
    }
    path.copy(static_cast<char*>(address.sun_path), path.size());
    const int bound =
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast,scada-banned): the socket interface takes every address type through a sockaddr pointer
        bind(socket_fd, reinterpret_cast<const sockaddr*>(&address),
             sizeof(address));
    close(socket_fd);
    ASSERT_EQ(bound, 0);
    EXPECT_EQ(scan(), Lines{"enums.yaml:1:1: error CF-101: enums.yaml is not "
                            "a file of the configuration tree"});
}

// /etc/scada is a link to the active tree (contract 13.2): the root itself
// may be one.
TEST_F(TreeScan, TheRootMayBeALink) {
    write("system.yaml", "x");
    const fs::path link = base() / "active";
    fs::create_directory_symlink(root(), link);
    set_root(link);
    EXPECT_EQ(scan(), Lines{});
    EXPECT_EQ(paths(), Lines{"system.yaml"});
}

TEST_F(TreeScan, AMissingRootFails) {
    Diagnostics diagnostics;
    const Result<Tree> scanned = scan_tree(base() / "absent", diagnostics);
    ASSERT_FALSE(scanned.ok());
    EXPECT_EQ(scanned.status().code(), StatusCode::NOT_FOUND);
}

TEST_F(TreeScan, ARootThatIsAFileFails) {
    write("system.yaml", "");
    Diagnostics diagnostics;
    const Result<Tree> scanned = scan_tree(root() / "system.yaml", diagnostics);
    ASSERT_FALSE(scanned.ok());
    EXPECT_EQ(scanned.status().code(), StatusCode::NOT_FOUND);
}

// Section 1.3: 8 MiB a file.
TEST_F(TreeScan, AFileOfExactlyEightMebibytesIsRead) {
    write("system.yaml", "");
    write_size("tags/a.yaml", MAX_FILE_BYTES);
    EXPECT_EQ(scan(), Lines{});
    ASSERT_EQ(tree().files.size(), 2U);
    EXPECT_EQ(tree().files.at(1).content.size(), MAX_FILE_BYTES);
}

TEST_F(TreeScan, AFileOneByteOverEightMebibytesIsCF113) {
    write("system.yaml", "");
    write_size("tags/a.yaml", MAX_FILE_BYTES + 1);
    EXPECT_EQ(scan(), Lines{"tags/a.yaml:1:1: error CF-113: the file exceeds "
                            "its limit of 8 MiB"});
    EXPECT_EQ(paths(), Lines{"system.yaml"});
}

// Section 1.3: 1 MiB a `.st` file.
TEST_F(TreeScan, AStructuredTextFileHasALimitOfOneMebibyte) {
    write("system.yaml", "");
    write_size("control/a.st", MAX_STRUCTURED_TEXT_BYTES);
    write_size("control/b.st", MAX_STRUCTURED_TEXT_BYTES + 1);
    EXPECT_EQ(scan(), Lines{"control/b.st:1:1: error CF-113: the file "
                            "exceeds its limit of 1 MiB"});
}

// Section 1.3: 20,000 files a tree. The directories of the tree do not
// count; every other entry does, refused ones too, and the scan stops at the
// limit, before the next entry is read (D-105).
TEST_F(TreeScan, TwentyThousandFilesAreReadAndOneMoreIsCF113) {
    write("system.yaml", "");
    fs::create_directory(root() / "tags");
    for (std::size_t i = 0; i + 1 < MAX_TREE_FILES; ++i) {
        touch(root() / "tags" / ("t" + std::to_string(i) + ".yaml"));
    }
    EXPECT_EQ(scan(), Lines{});
    EXPECT_EQ(tree().files.size(), MAX_TREE_FILES);
    // The tree keeps about what its files hold, all empty here: at most a
    // few bytes of room each, not a read chunk of 64 KiB (#496: 1.25 GiB).
    constexpr std::size_t ROOM_PER_FILE = 64;
    std::size_t kept = 0;
    for (const TreeFile& file : tree().files) {
        kept += file.content.capacity();
    }
    EXPECT_LE(kept, MAX_TREE_FILES * ROOM_PER_FILE);
    touch(root() / "tags" / "one_more.yaml");
    // The 20,001st file in path order is the last name of tags/.
    EXPECT_EQ(scan(), Lines{"tags/t9999.yaml:1:1: error CF-113: the tree "
                            "exceeds its limit of 20000 files"});
    EXPECT_EQ(error_count(), 1U);
}

// #496: a kept file holds about its own size, not a whole read chunk of
// 64 KiB. Each did before, so a tree of 20,000 small files took more than
// 1.2 GiB to scan (and ran a ThreadSanitizer build out of mappings).
TEST_F(TreeScan, AKeptFileHoldsAboutItsOwnSizeNotAReadChunk) {
    constexpr std::size_t SMALL_FILE = 1000;
    constexpr std::size_t KEPT_BOUND = 4096;
    write("system.yaml", "");
    write("tags/a.yaml", "a");
    write_size("tags/b.yaml", SMALL_FILE);
    EXPECT_EQ(scan(), Lines{});
    ASSERT_EQ(tree().files.size(), 3U);
    for (const TreeFile& file : tree().files) {
        EXPECT_LT(file.content.capacity(), KEPT_BOUND) << file.path;
    }
    EXPECT_EQ(tree().files.at(2).content.size(), SMALL_FILE);
}

TEST_F(TreeScan, RefusedEntriesCountTowardTheLimit) {
    write("a.txt", "");
    write("b.txt", "");
    write("c.txt", "");
    write("system.yaml", "");
    ScanLimits limits;
    limits.max_entries = 2;
    // a.txt and b.txt are counted and refused; c.txt passes the limit and
    // stops the scan, so system.yaml is never looked at and gives no CF-103.
    EXPECT_EQ(scan(limits),
              (Lines{"a.txt:1:1: error CF-101: a.txt is not a file of the "
                     "configuration tree",
                     "b.txt:1:1: error CF-101: b.txt is not a file of the "
                     "configuration tree",
                     "c.txt:1:1: error CF-113: the tree exceeds its limit of "
                     "2 files"}));
}

// A directory with far more entries than the limit is not even listed to
// its end.
TEST_F(TreeScan, AHugeDirectoryIsNotListedToItsEnd) {
    fs::create_directory(root() / "tags");
    for (int i = 0; i < HUGE_DIRECTORY; ++i) {
        touch(root() / "tags" / ("x" + std::to_string(i) + ".txt"));
    }
    ScanLimits limits;
    limits.max_entries = SMALL_FILE_LIMIT;
    EXPECT_EQ(scan(limits), Lines{"tags:1:1: error CF-113: the tree exceeds "
                                  "its limit of 10 files"});
}

TEST_F(TreeScan, TheDirectoriesOfTheTreeDoNotCount) {
    write("system.yaml", "");
    write("tags/a.yaml", "");
    write("drivers/modbus/a.yaml", "");
    write("drivers/io/a.yaml", "");
    ScanLimits limits;
    limits.max_entries = 4;
    EXPECT_EQ(scan(limits), Lines{});
}

// Section 1.3: 256 MiB a tree, made smaller here.
TEST_F(TreeScan, TheTreeSizeLimitIsCheckedBeforeAFileIsKept) {
    write("system.yaml", std::string(SYSTEM_BYTES, 'a'));
    write("tags/a.yaml", std::string(FIRST_TAGS_BYTES, 'b'));
    write("tags/b.yaml", std::string(1, 'c'));
    write("tags/c.yaml", std::string(1, 'd'));
    ScanLimits limits;
    limits.max_tree_bytes = SMALL_TREE_BYTES;
    EXPECT_EQ(scan(limits), Lines{"tags/b.yaml:1:1: error CF-113: the tree "
                                  "exceeds its limit of 100 bytes"});
    EXPECT_EQ(paths(), (Lines{"system.yaml", "tags/a.yaml"}));
}

TEST_F(TreeScan, TheDefaultTreeLimitsAreThoseOfTheContract) {
    const ScanLimits limits;
    EXPECT_EQ(limits.max_entries, MAX_TREE_FILES);
    EXPECT_EQ(limits.max_tree_bytes, MAX_TREE_BYTES);
    EXPECT_FALSE(limits.max_file_bytes);
    EXPECT_EQ(MAX_TREE_FILES, 20000U);
    EXPECT_EQ(MAX_TREE_BYTES, 256U * MIB);
    EXPECT_EQ(MAX_FILE_BYTES, 8U * MIB);
    EXPECT_EQ(MAX_STRUCTURED_TEXT_BYTES, MIB);
}

}  // namespace
}  // namespace scada::conf
