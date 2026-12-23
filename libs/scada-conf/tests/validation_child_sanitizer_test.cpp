// The real `scada-conf --validate-child` under the sanitizers (#523,
// D-343). Registered in the sanitizer builds only. The other builds compile
// it, so that the check lints it, but do not run it.
//
// The test starts the executable itself, not through libscada-confchild, so
// 13.1's limits are not set. Under them the sanitizer runtimes cannot run
// (RLIMIT_NPROC 1 stops LeakSanitizer's tracer, RLIMIT_FSIZE 0 stops
// ThreadSanitizer's start-up), and they stay in force in every build (13.1).
// The in-process tests (D-205) cover the child's code. This test covers
// what only the executable has: main() and its arguments, the stream on a
// real pipe, and the sanitizer's checks at exit. A sanitizer's exit status is
// 1, the status of a refusal, so each case also asserts the stream it
// expects and that standard error carries no sanitizer report.
// Invented names only.

#include "expand_cases.h"
#include "scada/common/fd.h"
#include "scada/conf/validation_stream.h"
#include "scada/test/child_process.h"
#include "scada/test/temp_directory.h"
#include "tag_set_cases.h"
#include "validation_child_cases.h"

#include <fcntl.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

// The child's run on the small trees below takes well under a second, or a
// few seconds under ThreadSanitizer; this bound only stops a hung child.
constexpr std::chrono::seconds CHILD_WAIT{60};

// The executable as CTest gives it.
std::string executable() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv("SCADA_CONF_EXECUTABLE");
    return path == nullptr ? std::string() : std::string(path);
}

// The child's arguments, a uid for each process of the unit.
std::vector<std::string> unit_arguments() {
    std::vector<std::string> arguments;
    for (const auto& [user, uid] : unit_users()) {
        arguments.push_back(user.substr(std::string_view("scada-").size()) +
                            "=" + std::to_string(uid));
    }
    return arguments;
}

// The kinds of a stream's parts, in order, with the process of an expanded
// part (`expanded io`), and the text of its report part. Fails the test if
// the stream does not end with the end mark right after its last part.
struct StreamParts {
    std::vector<std::string> kinds;
    std::string report;
};

StreamParts parts_of(std::string_view stream) {
    StreamParts out;
    constexpr std::string_view PART = "part ";
    while (stream.starts_with(PART)) {
        const std::size_t line_end = stream.find('\n');
        if (line_end == std::string_view::npos) {
            ADD_FAILURE() << "a header without its end of line";
            return out;
        }
        const std::string_view header =
            stream.substr(PART.size(), line_end - PART.size());
        stream.remove_prefix(line_end + 1);
        const std::size_t last_space = header.rfind(' ');
        const std::string kind(header.substr(0, last_space));
        const std::size_t size =
            std::stoul(std::string(header.substr(last_space + 1)));
        if (size > stream.size()) {
            ADD_FAILURE() << "part " << kind << " is cut short";
            return out;
        }
        if (kind == "report") {
            out.report = std::string(stream.substr(0, size));
        }
        out.kinds.push_back(kind);
        stream.remove_prefix(size);
    }
    EXPECT_EQ(stream, END_MARK);
    return out;
}

// No sanitizer reported anything, the words every runtime's report has.
void expect_no_sanitizer_report(std::string_view err) {
    EXPECT_EQ(err.find("Sanitizer"), std::string_view::npos) << err;
    EXPECT_EQ(err.find("runtime error:"), std::string_view::npos) << err;
}

// What a run of the child gave.
struct Ran {
    std::optional<int> status;
    std::string out;
    std::string err;
};

class ValidationChildSanitizer : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(temp_);
        if (!temp_) {
            return;
        }
        base_ = temp_->path();
        ASSERT_FALSE(executable().empty()) << "SCADA_CONF_EXECUTABLE is unset";
    }

    void write_tree(const Files& files) {
        const fs::path staging = base_ / "staging";
        fs::remove_all(staging);
        for (const auto& [path, content] : files) {
            const fs::path full = staging / path;
            fs::create_directories(full.parent_path());
            std::ofstream(full, std::ios::binary) << content;
        }
    }

    // The child on the tree written last, on its descriptor 3, as root's
    // side gives it (13.1), with `arguments`.
    Ran run(const std::vector<std::string>& arguments) {
        const fs::path staging = base_ / "staging";
        constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd tree(::open(staging.c_str(), FLAGS));
        EXPECT_TRUE(tree.valid()) << staging;
        std::vector<std::string> command{executable(), "--validate-child"};
        command.insert(command.end(), arguments.begin(), arguments.end());
        test::ChildOptions options;
        options.descriptor_3 = tree.get();
        std::optional<test::ChildProcess> child =
            test::ChildProcess::start(command, options);
        if (!child) {
            ADD_FAILURE() << "the child did not start";
            return {};
        }
        Ran ran;
        ran.status = child->wait_for_exit(CHILD_WAIT);
        ran.out = child->out();
        ran.err = child->err();
        return ran;
    }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-conf-validation-sanitizer-");
    fs::path base_;
};

// An accepted tree: every part, the end mark and exit 0. The leak check at
// exit has run by the time the status is known.
TEST_F(ValidationChildSanitizer, AnAcceptedTreeStreamsEveryPart) {
    write_tree(valid_tree());
    const Ran ran = run(unit_arguments());
    EXPECT_EQ(ran.status, 0) << ran.err;
    const StreamParts parts = parts_of(ran.out);
    EXPECT_EQ(parts.kinds, (std::vector<std::string>{"ids", "tag-set", "names",
                                                     "expanded drv-modbus",
                                                     "expanded io", "report"}));
    expect_no_sanitizer_report(ran.err);
}

// A refused tree: only its report, with the refusal's record, and exit 1.
// The record is what tells this refusal from a sanitizer's exit 1.
TEST_F(ValidationChildSanitizer, ARefusedTreeStreamsOnlyItsReport) {
    Files files = valid_tree();
    files.emplace("notes.txt", "");
    write_tree(files);
    const Ran ran = run(unit_arguments());
    EXPECT_EQ(ran.status, 1) << ran.err;
    const StreamParts parts = parts_of(ran.out);
    EXPECT_EQ(parts.kinds, std::vector<std::string>{"report"});
    EXPECT_TRUE(parts.report.starts_with("CF-101\tnotes.txt\t"))
        << parts.report;
    expect_no_sanitizer_report(ran.err);
}

// An argument outside its form: exit 2, nothing streamed, and main()'s one
// line on standard error.
TEST_F(ValidationChildSanitizer, AnArgumentOutsideItsFormEndsWithTwo) {
    write_tree(valid_tree());
    const Ran ran = run({"io=01"});
    EXPECT_EQ(ran.status, 2) << ran.err;
    EXPECT_EQ(ran.out, "");
    EXPECT_TRUE(ran.err.starts_with("scada-conf --validate-child: "))
        << ran.err;
    expect_no_sanitizer_report(ran.err);
}

}  // namespace
}  // namespace scada::conf
