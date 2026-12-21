// The logger's UTC times (D-315): calendar arithmetic gives what the C
// library's gmtime_r gives, to the millisecond, for every kind of date; a
// time before 1970 is 1970's first instant. The C library is the reference
// here only: the logger itself never calls into its time zone.

#include "log_internal.h"
#include "scada/test/child_process.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <limits>
#include <optional>
#include <random>
#include <span>
#include <string>

namespace {

using scada::log_internal::append_utc_time;
using scada::log_internal::BoundedText;

constexpr std::int64_t NS_PER_SECOND = 1'000'000'000;
constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::int64_t SECONDS_PER_DAY = 86'400;
constexpr int TM_YEAR_BASE = 1900;
// The years an int64 count of nanoseconds since 1970 reaches.
constexpr int FIRST_YEAR = 1970;
constexpr int END_YEAR = 2262;

// Room for any time the logger formats, with some to spare.
constexpr std::size_t TEXT_SIZE = 64;
// Every 13th day, so that a run covers each day of the week and of the month
// in turn while staying short; 106,000 days reach past 2261.
constexpr std::int64_t DAY_STEP = 13;
constexpr std::int64_t LAST_DAY = 106'000;

std::string formatted(std::int64_t time_ns) {
    std::array<char, TEXT_SIZE> storage{};
    BoundedText text(storage);
    append_utc_time(text, time_ns);
    return std::string(text.view());
}

// `value` in decimal, padded with zeros on the left to `width` digits.
std::string padded(int value, std::size_t width) {
    std::string digits = std::to_string(value);
    if (digits.size() < width) {
        digits.insert(0, width - digits.size(), '0');
    }
    return digits;
}

// What gmtime_r gives for the same instant, in the logger's format.
std::string reference(std::int64_t time_ns) {
    const std::int64_t clamped = time_ns > 0 ? time_ns : 0;
    const std::time_t seconds = clamped / NS_PER_SECOND;
    std::tm parts{};
    EXPECT_NE(::gmtime_r(&seconds, &parts), nullptr);
    const int millis = static_cast<int>(clamped % NS_PER_SECOND / NS_PER_MS);
    return padded(parts.tm_year + TM_YEAR_BASE, 4) + "-" +
           padded(parts.tm_mon + 1, 2) + "-" + padded(parts.tm_mday, 2) + "T" +
           padded(parts.tm_hour, 2) + ":" + padded(parts.tm_min, 2) + ":" +
           padded(parts.tm_sec, 2) + "." + padded(millis, 3) + "Z";
}

std::int64_t at(std::int64_t seconds, std::int64_t millis = 0) {
    return (seconds * NS_PER_SECOND) + (millis * NS_PER_MS);
}

TEST(UtcTime, KnownInstants) {
    EXPECT_EQ(formatted(0), "1970-01-01T00:00:00.000Z");
    EXPECT_EQ(formatted(at(1'700'000'000, 123)), "2023-11-14T22:13:20.123Z");
    EXPECT_EQ(formatted(at(951'782'400)), "2000-02-29T00:00:00.000Z");
    EXPECT_EQ(formatted(at(4'107'542'400 - 1, 999)),
              "2100-02-28T23:59:59.999Z");
    EXPECT_EQ(formatted(at(4'107'542'400)), "2100-03-01T00:00:00.000Z");
    EXPECT_EQ(formatted(std::numeric_limits<std::int64_t>::max()),
              "2262-04-11T23:47:16.854Z");
}

// Before 1970 is clamped to 1970's first instant, as before.
TEST(UtcTime, BeforeNineteenSeventyIsItsFirstInstant) {
    for (const std::int64_t time_ns :
         {std::int64_t{-1}, -NS_PER_SECOND, at(-SECONDS_PER_DAY, -5),
          std::numeric_limits<std::int64_t>::min()}) {
        EXPECT_EQ(formatted(time_ns), "1970-01-01T00:00:00.000Z") << time_ns;
    }
}

// Every edge of a day, month and year that the calendar has: the last and
// first millisecond around each midnight, leap days, century years (1900 is
// past the range; 2000 is a leap year, 2100 and 2200 are not), and the
// millisecond boundary itself.
TEST(UtcTime, EdgesAgreeWithTheCLibrary) {
    // Midnights from 1970 to 2261, every 13th day and every year's first
    // and the days around the end of February.
    for (std::int64_t day = 0; day < LAST_DAY; day += DAY_STEP) {
        for (const std::int64_t instant :
             {at(day * SECONDS_PER_DAY), at(day * SECONDS_PER_DAY) - 1,
              at(day * SECONDS_PER_DAY) - NS_PER_MS,
              at(day * SECONDS_PER_DAY, 1) - 1}) {
            ASSERT_EQ(formatted(instant), reference(instant)) << instant;
        }
    }
    for (int year = FIRST_YEAR; year < END_YEAR; ++year) {
        std::tm parts{};
        parts.tm_year = year - TM_YEAR_BASE;
        parts.tm_mday = 1;
        const std::int64_t first = ::timegm(&parts);
        for (const std::int64_t seconds :
             {first - 1, first, first + (58 * SECONDS_PER_DAY),
              first + (59 * SECONDS_PER_DAY),
              first + (60 * SECONDS_PER_DAY) - 1}) {
            const std::int64_t instant = at(seconds, 999);
            ASSERT_EQ(formatted(instant), reference(instant))
                << year << " " << seconds;
        }
    }
}

// Random instants over the whole range.
TEST(UtcTime, RandomInstantsAgreeWithTheCLibrary) {
    constexpr std::uint64_t SEED = 315;
    constexpr int CASES = 200'000;
    // NOLINTNEXTLINE(cert-msc32-c,cert-msc51-cpp): a fixed seed, so that the test is deterministic
    std::mt19937_64 random(SEED);
    std::uniform_int_distribution<std::int64_t> any(
        0, std::numeric_limits<std::int64_t>::max());
    for (int index = 0; index < CASES; ++index) {
        const std::int64_t instant = any(random);
        ASSERT_EQ(formatted(instant), reference(instant)) << instant;
    }
}

// The first UTC time a fresh process formats leaves nothing allocated:
// no time-zone strings, no FILE for /etc/localtime (D-315). With gmtime_r
// the C library keeps the zone's strings from then on, so the heap in use
// grows at that first call, on whichever thread makes it. The probe
// compares the bytes held before and after. Under asan-ubsan and tsan
// this proves nothing: the sanitizers replace malloc, and mallinfo2 sees
// only the C library's own heap, so it reads +0 either way. Builds without
// a sanitizer (dev, release, ARM64) are the ones that check it.
TEST(UtcTime, TheFirstFormatInAProcessLeavesNothingAllocated) {
    constexpr std::chrono::seconds WAIT{30};
    const std::array<std::string, 1> command = {SCADA_UTC_PROBE_COMMAND};
    std::optional<scada::test::ChildProcess> probe =
        scada::test::ChildProcess::start(command);
    if (!probe) {
        FAIL() << "scada-common-utc-probe did not start";
    }
    ASSERT_EQ(probe->wait_for_exit(WAIT), std::optional<int>(0))
        << probe->err();
    EXPECT_EQ(probe->out(), "utc-probe: 2023-11-14T22:13:20.123Z in use +0\n");
}

}  // namespace
