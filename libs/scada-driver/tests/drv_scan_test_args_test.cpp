// The command line of scada-drv-scan-test (D-421): `--call-bound-ms` is
// read as `--slow-read-ms` is, 1 to 60000 ms, and absent keeps the test
// HAL's 10 ms.

#include "drv_scan_test_support.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace scada::driver::test {
namespace {

// The options of `scada-drv-scan-test --store s --base-dir b` with `extra`,
// and what the parser wrote to its error stream.
struct Parsed {
    std::optional<ScanTestOptions> options;
    std::string err;
};
Parsed parse(const std::vector<const char*>& extra) {
    std::vector<const char*> args{"scada-drv-scan-test", "--store", "s",
                                  "--base-dir", "b"};
    args.insert(args.end(), extra.begin(), extra.end());
    std::ostringstream err;
    Parsed parsed;
    parsed.options = parse_scan_test_args(args, err);
    parsed.err = err.str();
    return parsed;
}

// The call bound parsed, or nothing for a refused command line.
std::optional<std::uint32_t> call_bound(const Parsed& parsed) {
    if (!parsed.options) {
        return std::nullopt;
    }
    return parsed.options->call_bound_ms;
}

TEST(ScanTestArgs, ACallBoundIsTheTestHalsUnlessGiven) {
    const Parsed plain = parse({});
    EXPECT_EQ(call_bound(plain), std::optional<std::uint32_t>{0U}) << plain.err;
    const Parsed given = parse({"--call-bound-ms", "300"});
    EXPECT_EQ(call_bound(given), std::optional<std::uint32_t>{300U})
        << given.err;
    const Parsed most = parse({"--call-bound-ms", "60000"});
    EXPECT_EQ(call_bound(most), std::optional<std::uint32_t>{60'000U})
        << most.err;
}

TEST(ScanTestArgs, ACallBoundOutOfRangeIsRefusedWithTheUsage) {
    for (const char* bad : {"0", "60001", "-1", "ms", ""}) {
        const Parsed parsed = parse({"--call-bound-ms", bad});
        EXPECT_FALSE(parsed.options.has_value()) << bad;
        EXPECT_NE(parsed.err.find("usage: scada-drv-scan-test"),
                  std::string::npos)
            << bad << ": " << parsed.err;
    }
    const Parsed missing = parse({"--call-bound-ms"});
    EXPECT_FALSE(missing.options.has_value());
}

TEST(ScanTestArgs, TheUsageNamesTheCallBound) {
    EXPECT_NE(scan_test_usage().find("--call-bound-ms N"), std::string::npos);
}

}  // namespace
}  // namespace scada::driver::test
