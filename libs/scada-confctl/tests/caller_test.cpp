// C-1 of the review of 102d (decision D-207): only root, never set-user-id,
// runs a config command.

#include "scada/confctl/caller.h"
#include "scada/common/status.h"

#include <gtest/gtest.h>
#include <unistd.h>

namespace scada::confctl {
namespace {

TEST(Caller, OnlyRootIsAllowed) {
    EXPECT_TRUE(
        require_root(
            Credentials{.real_uid = 0, .effective_uid = 0, .secure = false})
            .ok());
    for (const Credentials refused :
         {Credentials{.real_uid = 1000, .effective_uid = 1000, .secure = false},
          Credentials{.real_uid = 1000, .effective_uid = 0, .secure = false},
          Credentials{.real_uid = 0, .effective_uid = 1000, .secure = false},
          Credentials{.real_uid = 0, .effective_uid = 0, .secure = true}}) {
        const Status status = require_root(refused);
        EXPECT_EQ(status.code(), StatusCode::FAILED_PRECONDITION);
        EXPECT_EQ(status.message(),
                  "scadactl config must run as root, not set-user-id");
    }
}

TEST(Caller, TheCredentialsAreTheKernels) {
    const Credentials read = process_credentials();
    EXPECT_EQ(read.real_uid, ::getuid());
    EXPECT_EQ(read.effective_uid, ::geteuid());
    EXPECT_FALSE(read.secure);
}

}  // namespace
}  // namespace scada::confctl
