#ifndef SCADA_DRIVER_ZONE_TABLE_H
#define SCADA_DRIVER_ZONE_TABLE_H

// Conversion of a device's local time to UTC (driver interface contract
// 5.8; configuration schemas contract 4.6, `device_time`).
//
// A ZoneTable is built once, when a configuration is compiled, from the
// unit's compiled zone file (TZif, RFC 9636) of the zone; converting a time
// is then a search in a table that does not change, with no allocation,
// lock or system call, so that it can run on any worker (decision D-130).

#include "scada/common/realtime.h"
#include "scada/common/result.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace scada::driver {

// The span of years a table covers. A local time outside it is converted
// with the offset at the nearest end and marked uncertain.
inline constexpr int ZONE_TABLE_FIRST_YEAR = 1970;
inline constexpr int ZONE_TABLE_LAST_YEAR = 2100;

// The longest zone name taken (an IANA name such as "America/Argentina/
// Buenos_Aires" has 30 bytes).
inline constexpr std::size_t ZONE_NAME_MAX_BYTES = 64;

// The result of converting one local time.
struct UtcTime {
    std::int64_t utc_ns = 0;
    // The local time was in a repeated hour (converted with the earlier
    // offset, the first occurrence), in a skipped hour (moved forward by the
    // offset change), outside the table, or after the last transition of a
    // zone file that has no rule for later times (decision D-130).
    bool uncertain = false;
};

// The offsets of one zone over the years of the table.
class ZoneTable {
public:
    // A table for UTC: every local time is that UTC time.
    ZoneTable() noexcept = default;

    // Builds the table of the zone `zone_name` (an IANA name such as
    // "Europe/Berlin") from its file in the zone directory: the directory
    // named by the environment variable TZDIR, else the one the build set
    // (CMake option SCADA_ZONEINFO_DIR). Reads a file and allocates. Fails
    // with INVALID_ARGUMENT for a name that is not a zone name, NOT_FOUND
    // for a zone without a file, UNAVAILABLE when renames elsewhere kept
    // interrupting the lookup of its file (trying again later may work,
    // #216), and as `from_tzif` for its bytes.
    [[nodiscard]] static Result<ZoneTable> build(
        std::string_view zone_name) noexcept;

    // Builds the table from the bytes of a zone file. Allocates. Fails with
    // DATA_CORRUPT for a file that is not valid (RFC 9636), and for one
    // whose changes of offset lie so close together that more than 16
    // interval begins fall within less than the span of its offsets (the
    // largest minus the smallest, with 0) of one another: its conversions
    // could not stay bounded (#158). RESOURCE_EXHAUSTED when out of memory.
    [[nodiscard]] static Result<ZoneTable> from_tzif(
        std::span<const std::byte> file) noexcept;

    // Converts `local_ns`, nanoseconds since 1970-01-01 on the zone's local
    // clock, to UTC (configuration schemas contract 4.6). Any input gives a
    // result; one outside the table is marked uncertain and saturates at
    // the limits of int64. Bounded: one binary search over the intervals,
    // then at most 33 of them (a window of up to 16 on each side of the
    // one found, #158), looked at twice.
    SCADA_RT [[nodiscard]] UtcTime to_utc(std::int64_t local_ns) const noexcept;

    // `to_utc` with every interval searched, without the binary search and
    // the window, written apart from them: the reference they are tested
    // against. Not real-time.
    [[nodiscard]] UtcTime to_utc_searching_all(
        std::int64_t local_ns) const noexcept;

    // The number of intervals of constant offset (for tests).
    [[nodiscard]] std::size_t interval_count() const noexcept {
        return intervals_.size();
    }

private:
    // One interval of a constant offset, from `begin_utc_ns` (inclusive) to
    // the next interval's begin.
    struct Interval {
        std::int64_t begin_utc_ns = 0;
        std::int64_t offset_ns = 0;
    };

    // Adds a change to `offset_ns` at `begin_ns` to `intervals`, which
    // hold at least one and end before or at `begin_ns`. A change at the
    // instant the last interval begins replaces it, so that no interval is
    // empty (the footer's change at the last transition, #158); a change
    // to the offset in force adds nothing.
    static void add_change(std::vector<Interval>& intervals,
                           std::int64_t begin_ns,
                           std::int64_t offset_ns) noexcept;
    // The search window `intervals` need: at least 2, and the largest number
    // of interval begins that lie within less than the span of the table's
    // offsets (with 0) of one another. Nothing if that is more than the
    // widest window taken (#158).
    [[nodiscard]] static std::optional<std::ptrdiff_t> search_window_for(
        std::span<const Interval> intervals) noexcept;
    // `table` with the search window its intervals need, or the refusal of
    // a table that needs more than the widest (#158).
    [[nodiscard]] static Result<ZoneTable> with_search_window(ZoneTable table);

    // `to_utc` within the table, searching `window` intervals on each side
    // of the one found, without the check of `certain_until_utc_ns_`.
    SCADA_RT [[nodiscard]] UtcTime convert(
        std::int64_t local_ns, std::ptrdiff_t window) const noexcept;
    // `time` marked uncertain past `certain_until_utc_ns_`.
    SCADA_RT [[nodiscard]] UtcTime marked(UtcTime time) const noexcept;

    std::vector<Interval> intervals_;
    // How many intervals on each side of the one that holds a local time
    // read as UTC may hold it; set by `from_tzif` from the table's own
    // offsets and spacing (#158).
    std::ptrdiff_t search_window_ = 2;
    // The end of the table's last year (UTC).
    std::int64_t end_utc_ns_ = 0;
    // From this instant on the file states no offset: its last transition
    // when it has no footer rule (RFC 9636 3.3).
    std::int64_t certain_until_utc_ns_ =
        std::numeric_limits<std::int64_t>::max();
};

// True when `name` may name a zone file: 1 to ZONE_NAME_MAX_BYTES bytes of
// components of letters, digits, `_`, `+` and `-` separated by single `/`,
// none `.` or `..`, none empty. Anything else is refused before a path is
// built from it (coding standard 10).
[[nodiscard]] bool is_zone_name(std::string_view name) noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_ZONE_TABLE_H
