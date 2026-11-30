// The store lock refuses a lock file of another owner (configuration
// schemas 13.2; decision D-195): such a file could be held by its owner to
// block every commit. Changing a file's owner needs root, so this test runs
// under `sudo ctest --preset root`.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/store.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>

namespace scada::confstore {
namespace {

using std::chrono::milliseconds;

// The conventional unprivileged uid and gid of `nobody`; no user needs to
// exist for a file to belong to it.
constexpr uid_t OTHER_UID = 65534;
constexpr gid_t OTHER_GID = 65534;

TEST(StoreLockAsRoot, ALockFileOfAnotherOwnerIsRefused) {
    ASSERT_EQ(::geteuid(), 0U) << "run with sudo ctest --preset root";
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-confstore-root-");
    if (!temp.has_value()) {
        GTEST_FAIL() << "no temporary directory";
    }
    const std::filesystem::path lock_path = temp.value().path() / "lock";
    std::ofstream(lock_path) << "";
    ASSERT_EQ(::chown(lock_path.c_str(), OTHER_UID, OTHER_GID), 0);
    const Result<Store> store = Store::open(temp.value().path().string());
    ASSERT_TRUE(store.ok());
    EXPECT_EQ(StoreLock::acquire(store.value(), "first", milliseconds(0))
                  .status()
                  .code(),
              StatusCode::FAILED_PRECONDITION);

    ASSERT_EQ(::chown(lock_path.c_str(), 0, 0), 0);
    EXPECT_TRUE(
        StoreLock::acquire(store.value(), "first", milliseconds(0)).ok());
}

}  // namespace
}  // namespace scada::confstore
