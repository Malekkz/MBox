// The owner check of `commit_prepared` (the review of slice 102d, B3;
// decision D-210), which needs root to give an entry another owner: sudo
// ctest --preset root. An entry of `<n>.tmp` that is not the store owner's
// refuses the commit and `<n>.tmp` is removed.

#include "commit_fixture.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/writer.h"

#include <gtest/gtest.h>
#include <sys/types.h>
#include <unistd.h>

#include <filesystem>

namespace scada::confcommit {
namespace {

using test_support::prepared_of;
using test_support::sample_request;
using test_support::StoreFixture;
using test_support::write_prepared;
namespace fs = std::filesystem;

constexpr uid_t NOBODY_UID = 65534;

class PreparedRootTest : public StoreFixture {
protected:
    // A prepared version 2 whose `entry` (empty: `2.tmp` itself) is
    // nobody's: refused, removed, and version 1 still active.
    void expect_refused_with_owner_of(const char* entry) {
        SCOPED_TRACE(entry);
        const fs::path dir = write_prepared(versions(), 2, 1);
        ASSERT_EQ(::lchown((dir / entry).c_str(), NOBODY_UID, ::getegid()), 0);
        EXPECT_EQ(commit_prepared(store(), lock(), prepared_of(2), owner())
                      .status()
                      .code(),
                  StatusCode::DATA_CORRUPT);
        EXPECT_FALSE(fs::exists(dir));
        const Result<VersionNumber> active = store().active_number();
        ASSERT_TRUE(active.ok());
        EXPECT_EQ(active.value(), 1U);
    }
};

TEST_F(PreparedRootTest, AnEntryOfAnotherOwnerIsRefused) {
    ASSERT_EQ(::geteuid(), 0U) << "run with sudo ctest --preset root";
    ASSERT_EQ(commit_ok(sample_request()), 1U);
    mark_applied(1);
    for (const char* entry : {"tree/drivers/modbus/line1.yaml", "tree/tags",
                              "expanded/io.json", "meta.json", ""}) {
        expect_refused_with_owner_of(entry);
    }
    // Owned as the store's owner, the same version commits.
    write_prepared(versions(), 2, 1);
    EXPECT_TRUE(commit_prepared(store(), lock(), prepared_of(2), owner()).ok());
}

}  // namespace
}  // namespace scada::confcommit
