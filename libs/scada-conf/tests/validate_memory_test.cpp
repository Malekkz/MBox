// Validation under a data limit (#102, slice 102c-2): memory that runs out in
// any stage, the YAML parser's included, is RESOURCE_EXHAUSTED from
// `validate_tree` and `validate_and_expand`, and the process goes on. Each run
// is in a child process with its own RLIMIT_DATA, so only in a build without
// a sanitizer, whose shadow memory the limit would refuse.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <sys/resource.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

constexpr std::size_t MIB = std::size_t{1} << 20U;
// What the child adds to the data it has when it starts: far below what
// the tree below needs to be parsed, far above what the call needs to
// start.
constexpr std::size_t HEADROOM = 24 * MIB;
// Tables of enums.yaml and the codes of each: about 400,000 nodes, a file
// of about 6 MiB, within the parser's limits (8 MiB, 1,000,000 nodes) and
// a collection's (65,536 entries).
constexpr int TABLES = 5;
constexpr int CODES = 40'000;

constexpr std::string_view SYSTEM =
    "unit: { id: site-0042, name: Test unit }\n"
    "time: { timezone: Etc/UTC, sync: { mode: none } }\n";

// VmData of this process, in KiB, or -1.
std::int64_t data_kib() {
    std::ifstream status("/proc/self/status");
    std::string line;
    constexpr std::string_view FIELD = "VmData:";
    while (std::getline(status, line)) {
        if (line.starts_with(FIELD)) {
            std::istringstream values(line.substr(FIELD.size()));
            std::int64_t kib = -1;
            values >> kib;
            return kib;
        }
    }
    return -1;
}

// A valid tree whose enums.yaml holds large tables.
void write_tree(const fs::path& root) {
    std::ofstream(root / "system.yaml", std::ios::binary) << SYSTEM;
    std::ofstream enums(root / "enums.yaml", std::ios::binary);
    enums << "enums:\n";
    for (int table = 0; table < TABLES; ++table) {
        enums << "  t" << table << ":\n";
        for (int code = 0; code < CODES; ++code) {
            enums << "    " << code << ": s" << code << "\n";
        }
    }
}

// How the child ended and the code it reported: the status code of the
// call, or -1 if it reported none.
struct Outcome {
    bool exited = false;
    int exit_code = -1;
    int code = -1;
};

// Runs `call` in a child process under an RLIMIT_DATA of its VmData at the
// start plus `headroom` (no limit if 0), and returns the status code it
// gave. The child writes no core file and leaves by `_exit`.
Outcome run_in_child(const std::function<StatusCode()>& call,
                     std::size_t headroom) {
    std::array<int, 2> ends{-1, -1};
    if (::pipe(ends.data()) != 0) {
        return {};
    }
    const pid_t child = ::fork();
    if (child == 0) {
        ::close(ends[0]);
        const rlimit no_core{.rlim_cur = 0, .rlim_max = 0};
        if (::setrlimit(RLIMIT_CORE, &no_core) != 0) {
            ::_exit(2);
        }
        if (headroom != 0) {
            const std::int64_t kib = data_kib();
            if (kib < 0) {
                ::_exit(2);
            }
            const std::size_t limit =
                (static_cast<std::size_t>(kib) * 1024) + headroom;
            const rlimit data{.rlim_cur = limit, .rlim_max = limit};
            if (::setrlimit(RLIMIT_DATA, &data) != 0) {
                ::_exit(2);
            }
        }
        // The call throws nothing; an exception here ends the child by
        // std::terminate, which the parent sees as a signal.
        const auto code = static_cast<unsigned char>(call());
        const ssize_t written = ::write(ends[1], &code, 1);
        ::_exit(written == 1 ? 0 : 1);
    }
    ::close(ends[1]);
    Outcome outcome;
    unsigned char code = 0;
    if (child > 0 && ::read(ends[0], &code, 1) == 1) {
        outcome.code = code;
    }
    ::close(ends[0]);
    int status = 0;
    if (child > 0 && ::waitpid(child, &status, 0) == child &&
        WIFEXITED(status)) {
        outcome.exited = true;
        outcome.exit_code = WEXITSTATUS(status);
    }
    return outcome;
}

class ValidateMemory : public ::testing::Test {
protected:
    void SetUp() override {
        if (!temp_.has_value()) {
            FAIL() << "no temporary directory";
        }
        root_ = temp_.value().path();
        write_tree(root_);
    }

    [[nodiscard]] const fs::path& root() const { return root_; }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-conf-memory-");
    fs::path root_;
};

StatusCode code_of_tree(const fs::path& root) {
    const Result<Report> report = validate_tree(root, Users::offline());
    if (!report.ok()) {
        return report.status().code();
    }
    return report.value().error_count == 0 ? StatusCode::OK
                                           : StatusCode::INVALID_ARGUMENT;
}

StatusCode code_of_expand(const fs::path& root) {
    const Result<Validation> validation =
        validate_and_expand(root, Users::offline());
    if (!validation.ok()) {
        return validation.status().code();
    }
    return validation.value().report.error_count == 0
               ? StatusCode::OK
               : StatusCode::INVALID_ARGUMENT;
}

// Without a limit the tree is valid: the refusal below is the memory's.
TEST_F(ValidateMemory, WithoutALimitTheTreeIsValid) {
    const Outcome outcome =
        run_in_child([&] { return code_of_tree(root()); }, 0);
    EXPECT_TRUE(outcome.exited);
    EXPECT_EQ(outcome.exit_code, 0);
    EXPECT_EQ(outcome.code, static_cast<int>(StatusCode::OK));
}

TEST_F(ValidateMemory, ValidateTreeUnderADataLimitIsResourceExhausted) {
    const Outcome outcome =
        run_in_child([&] { return code_of_tree(root()); }, HEADROOM);
    EXPECT_TRUE(outcome.exited) << "the call threw or crashed";
    EXPECT_EQ(outcome.exit_code, 0);
    EXPECT_EQ(outcome.code, static_cast<int>(StatusCode::RESOURCE_EXHAUSTED));
}

TEST_F(ValidateMemory, ValidateAndExpandUnderADataLimitIsResourceExhausted) {
    const Outcome outcome =
        run_in_child([&] { return code_of_expand(root()); }, HEADROOM);
    EXPECT_TRUE(outcome.exited) << "the call threw or crashed";
    EXPECT_EQ(outcome.exit_code, 0);
    EXPECT_EQ(outcome.code, static_cast<int>(StatusCode::RESOURCE_EXHAUSTED));
}

}  // namespace
}  // namespace scada::conf
