// The validation child as a real child (configuration schemas 13.1; decision
// D-205): `scada-conf --validate-child`, run by root's side through
// libscada-confchild. Built only without a sanitizer (the review of 102c-5,
// Q5): the in-process tests cover the same code under the sanitizers. As
// root (sudo ctest), the child runs as nobody and reaches the tree only
// through its descriptor 3. Invented names only.

#include "expand_cases.h"
#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/child.h"
#include "scada/test/temp_directory.h"
#include "tag_set_cases.h"
#include "validation_child_cases.h"

#include <fcntl.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <string>
#include <utility>

namespace scada::conf {
namespace {

namespace fs = std::filesystem;

// The executable as CTest gives it.
fs::path executable() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv("SCADA_CONF_EXECUTABLE");
    return path == nullptr ? fs::path() : fs::path(path);
}

class ValidationChildProcess : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_TRUE(temp_);
        if (!temp_) {
            return;
        }
        const fs::path base = temp_->path();
        // The check user reaches its executable, as it does the install
        // tree, but not the tree by its path: `private` is root's alone.
        fs::permissions(base, fs::perms::owner_all | fs::perms::group_read |
                                  fs::perms::group_exec |
                                  fs::perms::others_read |
                                  fs::perms::others_exec);
        fs::create_directories(base / "bin");
        fs::copy_file(executable(), base / "bin" / "scada-conf");
        fs::create_directories(base / "private");
        fs::permissions(base / "private", fs::perms::owner_all);
        staging_ = base / "private" / "staging";
        out_ = base / "private" / "1.tmp";
        executable_ = base / "bin" / "scada-conf";
        write_tree(valid_tree());
        Result<std::string> lock_file = confchild::test_build_lock_file();
        ASSERT_TRUE(lock_file.ok());
        Result<confchild::HostLock> lock = confchild::take_host_lock(
            lock_file.value(), confchild::DEFAULT_LOCK_WAIT);
        ASSERT_TRUE(lock.ok()) << lock.status().message();
        lock_ = std::move(lock).value();
    }

    void write_tree(const Files& files) {
        fs::remove_all(staging_);
        for (const auto& [path, content] : files) {
            const fs::path full = staging_ / path;
            fs::create_directories(full.parent_path());
            std::ofstream(full, std::ios::binary) << content;
        }
    }

    Result<ChildValidation> validate(
        const confchild::ChildLimits& limits = validation_child_limits()) {
        fs::remove_all(out_);
        fs::create_directory(out_);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        out_dir_ = Fd(::open(out_.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
        ChildValidationSetup setup;
        setup.executable = executable_;
        setup.staging = staging_;
        setup.out_dir = out_dir_.get();
        setup.users = &lookup_;
        setup.held_lock = &lock_;
        setup.check_users = &directory_;
        setup.allow_test_build = true;
        setup.limits = limits;
        return validate_in_child(setup);
    }

    [[nodiscard]] const fs::path& out() const { return out_; }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-conf-validation-process-");
    fs::path staging_;
    fs::path out_;
    fs::path executable_;
    Fd out_dir_;
    FixedUidLookup lookup_{unit_users()};
    NobodyDirectory directory_;
    confchild::HostLock lock_;
};

TEST_F(ValidationChildProcess, AValidTreeIsAccepted) {
    const Result<ChildValidation> result = validate();
    ASSERT_TRUE(result.ok()) << result.status().message();
    ASSERT_TRUE(result.value().accepted)
        << ::testing::PrintToString(result.value().report.errors.size())
        << (result.value().report.errors.empty()
                ? std::string()
                : result.value().report.errors.front().message);
    ASSERT_EQ(result.value().expanded.size(), 2U);
    EXPECT_TRUE(fs::is_regular_file(out() / "tag-set.json"));
    EXPECT_TRUE(fs::is_regular_file(out() / "expanded" / "io.json"));
}

TEST_F(ValidationChildProcess, ARefusedTreeGivesItsReport) {
    Files files = valid_tree();
    files.emplace("notes.txt", "");
    write_tree(files);
    const Result<ChildValidation> result = validate();
    ASSERT_TRUE(result.ok()) << result.status().message();
    EXPECT_FALSE(result.value().accepted);
    ASSERT_EQ(result.value().report.errors.size(), 1U);
    EXPECT_EQ(result.value().report.errors.front().code, 101);
}

// A child that runs out of memory takes down itself, not root: CF-1012.
TEST_F(ValidationChildProcess, AChildOutOfMemoryIsCF1012) {
    // Stage 1 holds a file whole: 7 MiB of comment needs more than 8 MiB.
    constexpr std::size_t LARGE = std::size_t{7} << 20U;
    Files files = valid_tree();
    std::string comment;
    while (comment.size() < LARGE) {
        // Lines of 80 bytes, as a person would write them.
        constexpr std::size_t TEXT = 77;
        comment += "# " + std::string(TEXT, 'x') + "\n";
    }
    files.emplace("tags/large.yaml", std::move(comment));
    write_tree(files);
    confchild::ChildLimits limits = validation_child_limits();
    constexpr std::uint64_t SMALL = std::uint64_t{8} << 20U;
    limits.data_bytes = SMALL;
    const Result<ChildValidation> result = validate(limits);
    ASSERT_TRUE(result.ok()) << result.status().message();
    EXPECT_FALSE(result.value().accepted);
    ASSERT_EQ(result.value().report.errors.size(), 1U);
    EXPECT_EQ(result.value().report.errors.front().code, 1012);
    EXPECT_TRUE(result.value().report.errors.front().message.starts_with(
        "validation could not run: "));
}

TEST_F(ValidationChildProcess, AChildPastItsWallClockIsCF1012) {
    confchild::ChildLimits limits = validation_child_limits();
    limits.wall = std::chrono::milliseconds(1);
    const Result<ChildValidation> result = validate(limits);
    ASSERT_TRUE(result.ok()) << result.status().message();
    EXPECT_FALSE(result.value().accepted);
    ASSERT_EQ(result.value().report.errors.size(), 1U);
    EXPECT_EQ(result.value().report.errors.front().message,
              "validation could not run: it ran past its wall-clock limit of "
              "0 s; its standard error is in the log");
}

}  // namespace
}  // namespace scada::conf
