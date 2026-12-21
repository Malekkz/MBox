// Unit tests of what the executable scada-io wires together (#107): its
// process name and its command line.

#include "scada/io/process.h"

#include <gtest/gtest.h>

#include <initializer_list>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace scada::io::test {
namespace {

// The options of `words` after the program's name, and what was written to
// the error stream.
struct Parsed {
    std::optional<ProcessOptions> options;
    std::string err;
};

Parsed parsed(std::initializer_list<const char*> words) {
    std::vector<const char*> argv{"scada-io"};
    argv.insert(argv.end(), words.begin(), words.end());
    std::ostringstream err;
    Parsed out;
    out.options = parse_options(argv, err);
    out.err = err.str();
    return out;
}

TEST(Process, TheProcessIsIo) {
    EXPECT_EQ(PROCESS, "io");
}

// The unit's command line: the version store only.
TEST(Process, TheStoreIsEnough) {
    const Parsed store = parsed({"--store", "/var/lib/scada/conf"});
    if (!store.options) {
        FAIL() << store.err;
    }
    EXPECT_EQ(store.options->store_dir, "/var/lib/scada/conf");
    EXPECT_TRUE(store.options->base_dir.empty());
    EXPECT_TRUE(store.options->retain_dir.empty());
    EXPECT_EQ(store.options->tagd_uid, -1);
}

TEST(Process, WithoutTheStoreTheCommandLineIsRefused) {
    const Parsed none = parsed({});
    EXPECT_FALSE(none.options.has_value());
    EXPECT_NE(none.err.find("--store is required"), std::string::npos);
    EXPECT_NE(none.err.find("usage:"), std::string::npos);
}

// The tag database's paths and scada-tagd's user, for tests.
TEST(Process, TheTagDatabaseOptionsAreTaken) {
    const Parsed all = parsed({"--store", "s", "--base-dir", "b",
                               "--retain-dir", "r", "--tagd-uid", "1000"});
    if (!all.options) {
        FAIL() << all.err;
    }
    EXPECT_EQ(all.options->base_dir, "b");
    EXPECT_EQ(all.options->retain_dir, "r");
    EXPECT_EQ(all.options->tagd_uid, 1000);
}

// Among the refused: a scan period, which no option sets (D-312), and the
// check mode, which scada-io has not yet.
TEST(Process, AMalformedCommandLineIsRefused) {
    for (const std::initializer_list<const char*> words :
         {std::initializer_list<const char*>{"--store"},
          {"--store", ""},
          {"--store", "s", "--period-ms", "1"},
          {"--store", "s", "--heartbeat-ms", "50"},
          {"--check"},
          {"--store", "s", "--tagd-uid", "-1"},
          {"--store", "s", "--tagd-uid", "4294967296"},
          {"--store", "s", "--tagd-uid", "12x"},
          {"--store", "--help"},
          {"--store", "s", "--base-dir", "--retain-dir", "r"}}) {
        const Parsed one = parsed(words);
        EXPECT_FALSE(one.options.has_value()) << one.err;
        EXPECT_NE(one.err.find("usage:"), std::string::npos);
    }
}

TEST(Process, TheCheckModeIsRefusedWithItsReason) {
    const Parsed check = parsed({"--check"});
    EXPECT_FALSE(check.options.has_value());
    EXPECT_NE(check.err.find("check mode of process io is not built yet"),
              std::string::npos)
        << check.err;
}

TEST(Process, HelpNeedsNoStore) {
    const Parsed help = parsed({"--help"});
    if (!help.options.has_value()) {
        FAIL() << "--help refused";
    }
    EXPECT_TRUE(help.options->help);
    EXPECT_NE(usage().find("--store DIR"), std::string_view::npos);
    EXPECT_NE(usage().find("10 ms"), std::string_view::npos);
}

}  // namespace
}  // namespace scada::io::test
