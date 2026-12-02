// `scadactl config validate` with real children (configuration schemas 13.1;
// decision D-208): the staged tree validated by `scada-conf
// --validate-child` and checked by the test checker as each protocol's
// driver, nothing written in the store. As root the children run as nobody;
// otherwise as the caller (13.1, "A test build"). Not in a sanitizer build.
// Invented names only.

#include "confctl_fixture.h"
#include "expand_cases.h"
#include "tag_set_cases.h"
#include "validation_child_cases.h"

#include "scada/common/result.h"
#include "scada/conf/tag_set.h"
#include "scada/confchild/child.h"
#include "scada/confctl/commands.h"

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace scada::confctl {
namespace {

using test_support::ConfctlFixture;
using test_support::tree_at;
namespace fs = std::filesystem;

fs::path from_environment(const char* name) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* path = std::getenv(name);
    return path == nullptr ? fs::path() : fs::path(path);
}

// The test build's lock is left as it is (unlinking a lock another process
// may be about to take would let two hold it at once; the review of #245);
// its fallback directory goes at the end of the tests if it is then empty,
// never $XDG_RUNTIME_DIR.
class LockRemover {
public:
    explicit LockRemover(std::string path) : path_(std::move(path)) {}
    ~LockRemover() {
        std::error_code error;
        if (path_.parent_path().filename().string().starts_with(
                "scada-check-")) {
            fs::remove(path_.parent_path(), error);
        }
    }
    LockRemover(const LockRemover&) = delete;
    LockRemover& operator=(const LockRemover&) = delete;
    LockRemover(LockRemover&&) = delete;
    LockRemover& operator=(LockRemover&&) = delete;

private:
    fs::path path_;
};

// valid_tree() with each channel, and its file, named for what the test
// checker is to do on it.
conf::Files tree_checked_as(const std::string& modbus_mode,
                            const std::string& io_mode) {
    // Channel names differ across the tree; the checker reads the mode up
    // to the `_`.
    const auto renamed = [](conf::Files& files, const std::string& path,
                            std::string_view old_name,
                            const std::string& channel,
                            const std::string& directory) {
        std::string text = files.at(path);
        const std::string old_key = "name: " + std::string(old_name);
        text.replace(text.find(old_key), old_key.size(), "name: " + channel);
        files.erase(path);
        files.emplace(directory + channel + ".yaml", text);
    };
    conf::Files files = conf::valid_tree();
    renamed(files, "drivers/modbus/line1.yaml", "line1", modbus_mode + "_rtu",
            "drivers/modbus/");
    renamed(files, "drivers/io/local.yaml", "local", io_mode + "_io",
            "drivers/io/");
    return files;
}

class ValidateProcess : public ConfctlFixture {
protected:
    void SetUp() override {
        ConfctlFixture::SetUp();
        const fs::path base = store().parent_path();
        // The check user reaches the executables, as it does the install
        // tree; copies, since it may not enter the build tree.
        fs::permissions(base, fs::perms::owner_all | fs::perms::group_read |
                                  fs::perms::group_exec |
                                  fs::perms::others_read |
                                  fs::perms::others_exec);
        fs::create_directories(base / "bin");
        fs::copy_file(from_environment("SCADA_CONF_EXECUTABLE"),
                      base / "bin" / "scada-conf");
        fs::copy_file(from_environment("SCADA_CONF_TEST_CHECKER"),
                      base / "bin" / "scada-drv-modbus");
        fs::copy_file(from_environment("SCADA_CONF_TEST_CHECKER"),
                      base / "bin" / "scada-io");
        context().validation_executable = base / "bin" / "scada-conf";
        context().driver_dir = base / "bin";
        const Result<std::string> lock = confchild::test_build_lock_file();
        ASSERT_TRUE(lock.ok());
        context().host_lock = lock.value();
        static const LockRemover REMOVER(lock.value());
        context().host_lock_wait = confchild::DEFAULT_LOCK_WAIT;
        context().users = &lookup_;
        context().check_users = &directory_;
        // As root the children are nobody, who reads `staging/` by its group.
        if (::geteuid() == 0) {
            context().staging_group = conf::NOBODY_GID;
        }
    }

    // Stages `files`, then validates: the exit code of validate, its output
    // in `out_`.
    int stage_and_validate(const conf::Files& files) {
        write_source(
            std::map<std::string, std::string>(files.begin(), files.end()));
        std::ostringstream staged;
        std::ostringstream staged_err;
        EXPECT_EQ(run_config(ConfigRequest{.command = ConfigCommand::STAGE,
                                           .source = source().string(),
                                           .json = false},
                             context(), staged, staged_err),
                  EXIT_OK)
            << staged.str() << staged_err.str();
        out_.str({});
        err_.str({});
        return run_config(ConfigRequest{.command = ConfigCommand::VALIDATE,
                                        .source = {},
                                        .json = false},
                          context(), out_, err_);
    }

    [[nodiscard]] std::string out() const { return out_.str(); }
    [[nodiscard]] std::string err() const { return err_.str(); }

    // What the store holds besides `lock` and `staging/`.
    [[nodiscard]] std::map<std::string, std::string> written() const {
        std::map<std::string, std::string> left;
        for (const fs::directory_entry& entry :
             fs::directory_iterator(store())) {
            const std::string name = entry.path().filename().string();
            if (name == "lock" || name == "staging") {
                continue;
            }
            if (name == "check" && fs::is_empty(entry.path())) {
                continue;
            }
            left.emplace(name, "");
        }
        return left;
    }

private:
    conf::FixedUidLookup lookup_{conf::unit_users()};
    conf::NobodyDirectory directory_;
    std::ostringstream out_;
    std::ostringstream err_;
};

TEST_F(ValidateProcess, AnAcceptedTreeWritesNothing) {
    const conf::Files files = tree_checked_as("accept", "accept");
    ASSERT_EQ(stage_and_validate(files), EXIT_OK) << out() << err();
    // The warnings, then the verdict.
    EXPECT_NE(out().find("warning CW-712"), std::string::npos) << out();
    EXPECT_NE(out().find("\naccepted: config_id "), std::string::npos) << out();
    EXPECT_NE(out().find(", 2 warnings\n"), std::string::npos) << out();
    EXPECT_TRUE(written().empty());
    EXPECT_EQ(tree_at(staging()).size(), files.size());
}

// Stage 7 runs on the files the child wrote: a check's refusal refuses the
// tree.
TEST_F(ValidateProcess, ACheckThatRefusesRefusesTheTree) {
    ASSERT_EQ(stage_and_validate(tree_checked_as("refuse", "accept")),
              EXIT_FAILED)
        << out() << err();
    EXPECT_NE(out().find("error CF-650: no block plan for this channel"),
              std::string::npos)
        << out();
    EXPECT_NE(out().find("refused: 1 errors"), std::string::npos) << out();
    EXPECT_TRUE(written().empty());
}

// On the unit a driver that is not installed is CF-1012: a commit always
// runs stage 7.
TEST_F(ValidateProcess, ADriverThatIsNotInstalledIsCf1012) {
    fs::remove(context().driver_dir / "scada-io");
    ASSERT_EQ(stage_and_validate(tree_checked_as("accept", "accept")),
              EXIT_FAILED)
        << out() << err();
    EXPECT_NE(out().find("error CF-1012: protocol io: the check could not run"),
              std::string::npos)
        << out();
}

// A tree validation refuses is not checked.
TEST_F(ValidateProcess, ARefusedTreeIsNotChecked) {
    conf::Files files = tree_checked_as("crash", "crash");
    files.at("outputs/ps1.yaml") += "  - { name: ps1.x }\n";
    ASSERT_EQ(stage_and_validate(files), EXIT_FAILED) << out() << err();
    EXPECT_NE(out().find("refused: "), std::string::npos) << out();
    EXPECT_EQ(out().find("protocol modbus"), std::string::npos) << out();
    EXPECT_TRUE(written().empty());
}

}  // namespace
}  // namespace scada::confctl
