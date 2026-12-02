// The stream of the validation child (configuration schemas 13.1; decision
// D-205): root's receiver takes it as outside input, refuses it at the first
// byte out of its form, and writes each file part to a file of its own.

#include "scada/conf/validation_stream.h"
#include "scada/common/fd.h"
#include "scada/common/status.h"
#include "scada/test/temp_directory.h"

#include <fcntl.h>
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view CONFIG_ID =
    "1111111111111111111111111111111111111111111111111111111111111111";
constexpr std::string_view CONFIG_HASH =
    "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff";
constexpr mode_t PERMISSION_BITS = 07777U;
// Chunk sizes that cut headers and parts.
constexpr std::size_t SMALL_CHUNK = 5;
constexpr std::size_t LARGER_CHUNK = 64;

// Root's processes in these tests; the receiver keeps a view of them.
const std::vector<std::string>& processes() {
    static const std::vector<std::string> LIST{"drv-modbus", "io"};
    return LIST;
}

// The receiver, given `stream` in chunks of `chunk` bytes.
void receive(StreamReceiver& receiver, std::string_view stream,
             std::size_t chunk) {
    while (!stream.empty()) {
        const std::string_view next = stream.substr(0, chunk);
        stream.remove_prefix(next.size());
        if (!receiver.take(next)) {
            return;
        }
    }
}

std::string part(PartKind kind, std::string_view text,
                 std::string_view name = {}) {
    return part_header(kind, name, text.size()) + std::string(text);
}

// A whole stream of an accepted tree.
// The report last, after the files (D-205).
std::string accepted() {
    return part(PartKind::IDS, ids_part(CONFIG_ID, CONFIG_HASH)) +
           part(PartKind::TAG_SET, "{\"tag set\": 1}\n") +
           part(PartKind::NAMES, "{\"names\": 1}\n") +
           part(PartKind::EXPANDED, "drv", "drv-modbus") +
           part(PartKind::EXPANDED, "", "io") +
           part(PartKind::REPORT, "note\tCW-100\tsystem.yaml\t1\t1\tx\n") +
           std::string(END_MARK);
}

class ValidationStream : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(temp_);
        if (temp_) {
            out_ = temp_->path() / "1.tmp";
            fs::create_directory(out_);
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
            dir_ = Fd(::open(out_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        }
    }

    [[nodiscard]] const fs::path& out() const { return out_; }
    [[nodiscard]] int dir() const { return dir_.get(); }

    // The refusal of `stream`, given whole.
    std::string refusal_of(std::string_view stream) {
        fs::remove_all(out_);
        fs::create_directory(out_);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        dir_ = Fd(::open(out_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        StreamReceiver receiver(dir(), processes());
        receive(receiver, stream, stream.size() + 1);
        EXPECT_FALSE(receiver.complete());
        EXPECT_TRUE(receiver.failure().ok());
        return receiver.refusal();
    }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-conf-stream-");
    fs::path out_;
    Fd dir_;
};

std::string read_file(const fs::path& path) {
    // Through a string stream: GCC's release build warns of a null
    // dereference in istreambuf_iterator, a false positive.
    const std::ifstream file(path, std::ios::binary);
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}

mode_t mode_of(const fs::path& path) {
    struct stat status {};
    EXPECT_EQ(::lstat(path.c_str(), &status), 0);
    return status.st_mode & PERMISSION_BITS;
}

// The parts of `accepted()`, received whole.
void expect_parts(const ReceivedStream& got) {
    EXPECT_EQ(got.report, "note\tCW-100\tsystem.yaml\t1\t1\tx\n");
    EXPECT_TRUE(got.has_ids && got.has_tag_set && got.has_names);
    EXPECT_EQ(got.config_id, CONFIG_ID);
    EXPECT_EQ(got.config_hash, CONFIG_HASH);
    EXPECT_EQ(got.expanded, processes());
}

// The files of `accepted()`, received whole into `out`.
void expect_files(const fs::path& out) {
    EXPECT_EQ(read_file(out / "tag-set.json"), "{\"tag set\": 1}\n");
    EXPECT_EQ(read_file(out / "tag-set-names.json"), "{\"names\": 1}\n");
    EXPECT_EQ(read_file(out / "expanded" / "drv-modbus.json"), "drv");
    EXPECT_EQ(read_file(out / "expanded" / "io.json"), "");
}

// Root's alone: the modes of those files.
void expect_modes(const fs::path& out) {
    EXPECT_EQ(mode_of(out / "tag-set.json"), 0600U);
    EXPECT_EQ(mode_of(out / "expanded"), 0700U);
    EXPECT_EQ(mode_of(out / "expanded" / "io.json"), 0600U);
}

// In chunks of any size, from one byte up, the same parts and files.
TEST_F(ValidationStream, AWholeStreamInChunksOfAnySize) {
    const std::string stream = accepted();
    for (const std::size_t chunk :
         {std::size_t{1}, std::size_t{2}, std::size_t{7}, stream.size()}) {
        SCOPED_TRACE(chunk);
        fs::remove_all(out());
        fs::create_directory(out());
        SetUp();
        StreamReceiver receiver(dir(), processes());
        receive(receiver, stream, chunk);
        ASSERT_TRUE(receiver.complete()) << receiver.refusal();
        expect_parts(receiver.received());
        expect_files(out());
        expect_modes(out());
    }
}

TEST_F(ValidationStream, ARefusedTreeHasTheReportAndTheEndOnly) {
    StreamReceiver receiver(dir(), processes());
    receive(receiver,
            part(PartKind::REPORT, "error\tCF-101\ta.txt\t1\t1\tx\n") +
                std::string(END_MARK),
            3);
    ASSERT_TRUE(receiver.complete());
    EXPECT_FALSE(receiver.received().has_ids);
    EXPECT_TRUE(fs::is_empty(out()));
}

TEST_F(ValidationStream, AStreamCutShortIsNotComplete) {
    const std::string stream = accepted();
    for (std::size_t size = 0; size < stream.size(); ++size) {
        fs::remove_all(out());
        fs::create_directory(out());
        SetUp();
        StreamReceiver receiver(dir(), processes());
        receive(receiver, std::string_view(stream).substr(0, size), size + 1);
        EXPECT_FALSE(receiver.complete()) << size;
        EXPECT_EQ(receiver.refusal(), "") << size;
    }
}

// Each part's bound, by one byte: the bound itself passes the header.
TEST_F(ValidationStream, EachBoundByOneByte) {
    const std::vector<std::pair<std::string, std::size_t>> kinds{
        {"report", MAX_REPORT_PART},
        {"ids", MAX_IDS_PART},
        {"tag-set", MAX_TAG_SET_PART},
        {"names", MAX_NAMES_PART},
        {"expanded io", MAX_EXPANDED_PART}};
    for (const auto& [kind, bound] : kinds) {
        SCOPED_TRACE(kind);
        StreamReceiver at_bound(dir(), processes());
        // Out of place but within its bound: refused for its place, not its
        // size, except the report, which is in place.
        static_cast<void>(
            at_bound.take("part " + kind + " " + std::to_string(bound) + "\n"));
        EXPECT_EQ(at_bound.refusal().find("bound"), std::string::npos)
            << at_bound.refusal();
        const std::string over =
            refusal_of("part " + kind + " " + std::to_string(bound + 1) + "\n");
        EXPECT_NE(
            over.find("up to its bound of " + std::to_string(bound) + " bytes"),
            std::string::npos)
            << over;
    }
    EXPECT_EQ(max_stream_bytes(2),
              4 * MAX_PART_HEADER + MAX_REPORT_PART + MAX_IDS_PART +
                  MAX_TAG_SET_PART + MAX_NAMES_PART +
                  2 * (MAX_PART_HEADER + MAX_EXPANDED_PART) + END_MARK.size());
}

TEST_F(ValidationStream, EveryBreakOfTheFormIsRefused) {
    const std::string report = part(PartKind::REPORT, "");
    const std::string ids =
        part(PartKind::IDS, ids_part(CONFIG_ID, CONFIG_HASH));
    const std::string files =
        part(PartKind::TAG_SET, "t") + part(PartKind::NAMES, "n");
    const std::string head = ids + files;
    const std::string io_part = part(PartKind::EXPANDED, "", "io");
    const std::vector<std::pair<std::string, std::string>> cases{
        {std::string(END_MARK), "the end mark before the report"},
        {ids + ids, "a part ids out of its place"},
        {report + report, "a part report out of its place"},
        {part(PartKind::TAG_SET, "t"), "a part tag-set out of its place"},
        {report + ids, "a part ids out of its place"},
        {ids + part(PartKind::NAMES, "n"), "a part names out of its place"},
        {ids + report, "a part report out of its place"},
        {ids + part(PartKind::TAG_SET, "t") + report,
         "a part report out of its place"},
        {head + std::string(END_MARK), "the end mark before the report"},
        {io_part, "a part expanded out of its place"},
        {head + report + io_part, "a part expanded out of its place"},
        {head + io_part + part(PartKind::EXPANDED, "", "drv-modbus"),
         "a part expanded out of its place"},
        {head + io_part + io_part, "a part expanded out of its place"},
        {head + part(PartKind::EXPANDED, "", "../io"),
         "an expanded part of a process that is not one of the unit's: "
         "../io"},
        {head + part(PartKind::EXPANDED, "", "drv-other"),
         "an expanded part of a process that is not one of the unit's: "
         "drv-other"},
        {report + std::string(END_MARK) + "x", "bytes after the end mark"},
        {"part report 01\n",
         "a part report with a size that is not a number "
         "up to its bound of 1048576 bytes: 01"},
        {"part report -1\n",
         "a part report with a size that is not a number "
         "up to its bound of 1048576 bytes: -1"},
        {"part report 1 \n",
         "a part report with a size that is not a number "
         "up to its bound of 1048576 bytes: 1 "},
        {"part report 99999999999999999999999\n",
         "a part report with a size that is not a number up to its bound of "
         "1048576 bytes: 99999999999999999999999"},
        {"part reports 1\n", "a part of an unknown kind: reports"},
        {"part report\n", "a header without a size: part report"},
        {"Part report 0\n", "a header that is not a part: Part report 0"},
        {"part report 0\r\n",
         "a part report with a size that is not a number "
         "up to its bound of 1048576 bytes: 0\\x0d"},
        {"end \n", "a header that is not a part: end "},
        {std::string(MAX_PART_HEADER + 1, 'p'),
         "a header longer than 64 bytes"},
        {head + "part expanded 0\n", "an expanded part without a process"},
        {part(PartKind::IDS, "config_id\t" + std::string(CONFIG_ID) + "\n"),
         "an ids part outside its form"},
        {part(PartKind::IDS,
              ids_part(CONFIG_HASH, std::string(CONFIG_ID) + "1")),
         "an ids part outside its form"},
        {part(PartKind::IDS,
              ids_part(CONFIG_ID, std::string(CONFIG_HASH.size(), 'F'))),
         "an ids part outside its form"},
        {part(PartKind::IDS, ids_part(CONFIG_ID, CONFIG_HASH) + "\n"),
         "an ids part outside its form"},
    };
    for (const auto& [stream, reason] : cases) {
        SCOPED_TRACE(stream.substr(0, 80));
        EXPECT_EQ(refusal_of(stream), reason);
    }
}

// A header exactly at its bound is taken.
TEST_F(ValidationStream, AHeaderAtItsBound) {
    std::string header = "part report 0";
    StreamReceiver receiver(dir(), processes());
    // 63 bytes and the line feed: spaces make it not a valid size, so the
    // refusal is about the size, not the length.
    header.append(MAX_PART_HEADER - 1 - header.size(), ' ');
    EXPECT_FALSE(receiver.take(header + "\n"));
    EXPECT_NE(receiver.refusal().find("size"), std::string::npos);
}

// Root's own failure is not the child's: a file already there is not
// written over, and is ALREADY_EXISTS, not a refusal.
TEST_F(ValidationStream, AFileAlreadyThereIsRootsFailure) {
    {
        std::ofstream existing(out() / "tag-set.json");
        existing << "kept";
    }
    StreamReceiver receiver(dir(), processes());
    receive(receiver, accepted(), SMALL_CHUNK);
    EXPECT_FALSE(receiver.complete());
    EXPECT_EQ(receiver.refusal(), "");
    EXPECT_EQ(receiver.failure().code(), StatusCode::ALREADY_EXISTS);
    EXPECT_EQ(read_file(out() / "tag-set.json"), "kept");
}

TEST_F(ValidationStream, ALinkIsNotFollowed) {
    fs::create_symlink(out().parent_path() / "elsewhere",
                       out() / "tag-set-names.json");
    StreamReceiver receiver(dir(), processes());
    receive(receiver, accepted(), LARGER_CHUNK);
    EXPECT_FALSE(receiver.failure().ok());
    EXPECT_FALSE(fs::exists(out().parent_path() / "elsewhere"));
}

}  // namespace
}  // namespace scada::conf
