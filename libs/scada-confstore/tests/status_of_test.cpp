// The status of a failed open or read of the version store, from its errno
// (#437, D-292): every errno the mapping names, so that none moves between
// a failure that passes (IO_ERROR, RESOURCE_EXHAUSTED) and one that does
// not without this test failing.

#include "../src/status_of.h"

#include "scada/common/status.h"

#include <gtest/gtest.h>

#include <array>
#include <cerrno>

namespace scada::confstore::detail {
namespace {

struct Case {
    int error;
    StatusCode code;
};

TEST(StatusOf, EachErrnoHasItsCode) {
    constexpr auto CASES = std::to_array<Case>({
        {ENOENT, StatusCode::NOT_FOUND},
        {EACCES, StatusCode::PERMISSION_DENIED},
        {EPERM, StatusCode::PERMISSION_DENIED},
        {ENOMEM, StatusCode::RESOURCE_EXHAUSTED},
        {EMFILE, StatusCode::RESOURCE_EXHAUSTED},
        {ENFILE, StatusCode::RESOURCE_EXHAUSTED},
        {ELOOP, StatusCode::FAILED_PRECONDITION},
        {ENAMETOOLONG, StatusCode::FAILED_PRECONDITION},
        {ENOTDIR, StatusCode::FAILED_PRECONDITION},
        {ENXIO, StatusCode::FAILED_PRECONDITION},
        {ENODEV, StatusCode::FAILED_PRECONDITION},
        {EIO, StatusCode::IO_ERROR},
    });
    for (const Case& expected : CASES) {
        EXPECT_EQ(status_of(expected.error, "what").code(), expected.code)
            << expected.error;
    }
}

// The default stays an I/O error, which passes: what is left on these
// paths is storage trouble a retry may outlast (D-292, #437).
TEST(StatusOf, AnyOtherErrnoIsAnIoError) {
    for (const int error : {ETIMEDOUT, EOVERFLOW, EBUSY, EAGAIN}) {
        EXPECT_EQ(status_of(error, "what").code(), StatusCode::IO_ERROR)
            << error;
    }
}

TEST(StatusOf, TheMessageIsTheCallers) {
    EXPECT_EQ(status_of(ELOOP, "the version store cannot be opened").message(),
              "the version store cannot be opened");
}

}  // namespace
}  // namespace scada::confstore::detail
