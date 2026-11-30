// The table of defaults (scada/conf/defaults.h; D-185): each value pinned to
// the number the configuration schemas contract writes, with its section, so
// that a change to the table or to the contract is seen here.

#include "scada/conf/defaults.h"

#include <gtest/gtest.h>

#include <cstdint>

namespace scada::conf {
namespace {

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the contract's numbers

constexpr std::int64_t MILLISECOND = 1'000'000;
constexpr std::int64_t SECOND = 1'000 * MILLISECOND;

TEST(Defaults, ChannelKeys) {
    // 4.6 `poll_groups`: fast 200 ms, normal 1 s, slow 10 s, priorities 1-3.
    EXPECT_EQ(defaults::POLL_GROUPS[0].name, "fast");
    EXPECT_EQ(defaults::POLL_GROUPS[0].period_ns, 200 * MILLISECOND);
    EXPECT_EQ(defaults::POLL_GROUPS[0].priority, 1);
    EXPECT_EQ(defaults::POLL_GROUPS[1].name, "normal");
    EXPECT_EQ(defaults::POLL_GROUPS[1].period_ns, 1 * SECOND);
    EXPECT_EQ(defaults::POLL_GROUPS[1].priority, 2);
    EXPECT_EQ(defaults::POLL_GROUPS[2].name, "slow");
    EXPECT_EQ(defaults::POLL_GROUPS[2].period_ns, 10 * SECOND);
    EXPECT_EQ(defaults::POLL_GROUPS[2].priority, 3);
    EXPECT_EQ(defaults::RECONNECT_MIN_NS, 1 * SECOND);    // 4.6 `reconnect`
    EXPECT_EQ(defaults::RECONNECT_MAX_NS, 30 * SECOND);   // 4.6 `reconnect`
    EXPECT_EQ(defaults::LOST_AFTER_TIMEOUTS, 3);          // 4.6
    EXPECT_EQ(defaults::MAX_PENDING_WRITES, 16);          // 4.6
    EXPECT_EQ(defaults::CONNECT_TIMEOUT_NS, 3 * SECOND);  // 4.10, A.1
    EXPECT_EQ(defaults::MIN_REQUEST_INTERVAL_NS, 0);      // 4.6
    EXPECT_EQ(defaults::MIN_WRITE_INTERVAL_NS, 0);        // 4.6
    EXPECT_TRUE(defaults::ENABLED);                       // 4.6 `enabled`
}

TEST(Defaults, DeviceKeys) {
    EXPECT_EQ(defaults::TIMEOUT_NS, 1 * SECOND);         // 4.6, 4.10
    EXPECT_EQ(defaults::WRITE_TIMEOUT_PER_VALUE_NS, 0);  // 4.6
    EXPECT_EQ(defaults::RETRIES, 2);                     // 4.6
    EXPECT_EQ(defaults::BUSY_RETRIES, 3);                // 4.6
    EXPECT_EQ(defaults::DEMOTE_AFTER, 3);                // 4.6
    EXPECT_EQ(defaults::BACKOFF_NS, 10 * SECOND);        // 4.6
    EXPECT_EQ(defaults::BACKOFF_MAX_NS, 300 * SECOND);   // 4.6
    EXPECT_EQ(defaults::STARTUP_GRACE_NS, 0);            // 4.6
}

TEST(Defaults, PointKeys) {
    EXPECT_EQ(defaults::POLL_GROUP, "normal");                       // 4.7
    EXPECT_EQ(defaults::MAX_AGE_PERIODS, 3);                         // 4.7
    EXPECT_EQ(defaults::NVM_WRITE_MIN_INTERVAL_NS, 3'600 * SECOND);  // 4.7, 1h
    EXPECT_EQ(defaults::NVM_WRITE_MAX_PER_DAY, 10);                  // 4.7
}

TEST(Defaults, OutputKeys) {
    EXPECT_EQ(defaults::SELECT_TIMEOUT_NS, 30 * SECOND);    // 7.2
    EXPECT_EQ(defaults::FEEDBACK_TIMEOUT_NS, 10 * SECOND);  // 7.2
    EXPECT_EQ(defaults::FAILSAFE_RETRY, "5s");              // 7.2
    EXPECT_EQ(defaults::FAILSAFE_MAX_REFUSALS, "3");        // 7.2
}

TEST(Defaults, AreaKeys) {
    EXPECT_EQ(defaults::LOCAL_BLOCKS_AUTO, "false");  // 7.1
}

TEST(Defaults, ProcessSettings) {
    EXPECT_EQ(defaults::GENERATION_CHANGE_LIMIT, "5s");  // 3
    EXPECT_EQ(defaults::CONTROL_ATTACH_GRACE, "60s");    // 3
    EXPECT_EQ(defaults::IO_PRIORITY, 95);                // 3, 9.1
    EXPECT_EQ(defaults::IO_PRIORITY_TEXT, "95");         // 3
}

TEST(Defaults, SystemAndModbusKeys) {
    EXPECT_EQ(defaults::MAX_DEVICES_PER_CHANNEL, 247);  // 4.1
    EXPECT_EQ(defaults::MODBUS_PORT, 502);              // A.1
}

// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)

}  // namespace
}  // namespace scada::conf
