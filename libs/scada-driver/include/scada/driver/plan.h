#ifndef SCADA_DRIVER_PLAN_H
#define SCADA_DRIVER_PLAN_H

// The read plan of a device (driver interface contract 6.3): the requests
// each poll group sends in one period, each with its split form, and the
// device's keep-alive and probe requests. A protocol's `plan` builds it;
// `plan_blocks` is the framework's block planner, which a protocol whose
// points are spans of numbered units (registers, coils) can use as its
// whole `plan`.
//
// Units are the protocol's: a register, a bit. An address space is the
// protocol's too (a Modbus table); the framework only compares them.

#include "scada/common/large_allocator.h"
#include "scada/common/status.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace scada::driver {

// A range of the read rules (CS `read:`, annex A.4 for Modbus).
struct ReadRange {
    enum class Kind : std::uint8_t {
        NO_READ = 1,  // never read, also not inside a block
        ATOMIC,       // always in one request, never split
        EXCLUSIVE,    // read alone, by one poll group; implies SIDE_EFFECT
        SIDE_EFFECT,  // a read changes the device: once per poll, no retry
    };
    Kind kind = Kind::NO_READ;
    std::uint32_t space = 0;
    std::uint32_t unit_id = 0;
    std::uint64_t first = 0;  // first unit, inclusive
    std::uint64_t last = 0;   // last unit, inclusive
};

// The request limits of one address space (CS A.4: `max_registers` for
// registers, `max_bits` for bits).
struct SpaceLimits {
    std::uint32_t space = 0;
    std::uint64_t max_units = 1;  // largest request, in units (>= 1)
    std::uint64_t max_gap = 0;    // unrequested units a request may bridge
};

// The rules a plan keeps (6.3). Ranges of different kinds must not overlap
// (CS CF-610); `plan_blocks` refuses rules where they do. Ranges of one
// kind may overlap: they are read as their union.
struct ReadRules {
    std::uint64_t max_units = 1;   // for spaces not in `spaces` (>= 1)
    std::uint64_t max_gap = 0;     // for spaces not in `spaces`
    std::uint32_t max_values = 0;  // points per request; 0: no limit
    // NOLINTBEGIN(readability-redundant-member-init): designated initializers may omit it (-Wmissing-field-initializers)
    std::vector<SpaceLimits> spaces{};
    std::vector<ReadRange> ranges{};
    // NOLINTEND(readability-redundant-member-init)
};

// The poll group of a point read only by the identity check: a protocol
// address an identity check reads, which has no tag (D-147).
inline constexpr std::uint32_t NO_POLL_GROUP = 0xFFFF'FFFFU;

// The protocol units a point reads (one span), in one poll group. A point
// and its companions (5.5) name the same `cluster`: the plan reads them in
// one poll, in one request when they fit, otherwise back to back.
struct PlanPoint {
    std::uint32_t point = 0;  // index of the point in its device
    // NO_POLL_GROUP only for an identity point (D-147).
    std::uint32_t poll_group = 0;
    std::uint32_t cluster = 0;
    std::uint32_t space = 0;
    std::uint32_t unit_id = 0;
    std::uint64_t first = 0;
    std::uint64_t count = 1;  // >= 1
    // Read by an identity check or a restart rule (3.6, 7.6; D-147): never
    // in a request that reads a side effect.
    bool identity = false;
};

// One request: a planned read, or one write of an output's list (2.2). A
// planned read is immutable once planned; every attempt of it has its own
// record (exchange.h, Attempt). A write is built by the framework at start
// for each step of each output's lists (8.5): its point and its span; the
// value it writes is the Attempt's (D-180).
struct Request {
    enum class Kind : std::uint8_t {
        READ = 1,
        WRITE,
    };
    Kind kind = Kind::READ;
    std::uint32_t poll_group = 0;
    std::uint32_t space = 0;
    std::uint32_t unit_id = 0;
    std::uint64_t first = 0;
    std::uint64_t count = 0;
    // NOLINTBEGIN(readability-redundant-member-init): designated initializers may omit it (-Wmissing-field-initializers)
    std::vector<std::uint32_t> points{};  // in address order
    // NOLINTEND(readability-redundant-member-init)
    // Reads a SIDE_EFFECT or EXCLUSIVE range: read once per poll, never
    // retried, never sent as keep-alive, probe, identity or READ_NOW (6.6).
    bool side_effect = false;
    // Holds an EXCLUSIVE range: never merged with anything else.
    bool exclusive = false;
    // The next request of this poll group must follow it on this device
    // with no other request in between: a point and a companion that did
    // not fit in one request (5.5).
    bool chained = false;
    // One of a chain of companions, its last included, as the planner built
    // it (PR 219 S11): never sent alone, by a READ_NOW, a probe by one or a
    // read-back.
    bool chain_member = false;
    // The requests it becomes if the device refuses it as a whole as an
    // illegal address (indices into ReadPlan::requests). Empty: refused,
    // its points are ABSENT (6.3).
    // NOLINTBEGIN(readability-redundant-member-init): designated initializers may omit it (-Wmissing-field-initializers)
    std::vector<std::uint32_t> split{};
    // NOLINTEND(readability-redundant-member-init)
};

// The plan of one device.
struct ReadPlan {
    // Every request: the planned ones first, then the split forms.
    LargeVector<Request> requests;  // a large container (D-240)
    // For each poll group of the channel, the planned requests of one period
    // in the order they are sent: one entry per request, a large container
    // (D-240; the systems review of PR 315).
    std::vector<LargeVector<std::uint32_t>> by_group;
    // The keep-alive and probe request (6.5, 7.4): the shortest planned
    // request outside every side-effect, exclusive and no-read range and
    // outside every chain; else a request of its own (not in `by_group`)
    // that reads the shortest part of a chain whose clusters are whole and
    // that reads no side effect; else none, which the compile step reports
    // when a keep-alive is configured. A demoted device with no probe
    // request is probed by its identity cycle (D-147), else by one whole
    // poll cycle at each back-off instant if that cycle reads no
    // side-effect or exclusive range (D-138, R8; D-366), else never
    // (`probeable`); the compile step reports such a device (CW-609).
    std::optional<std::uint32_t> keepalive;
    std::optional<std::uint32_t> probe;
    // The identity cycle (3.6, 7.6; D-147): the planned requests that read
    // an identity point, each with its whole chain, in the order of their
    // groups, then those of points in no poll group (which are in no group
    // of `by_group` and are never the keep-alive). None reads a side effect
    // or an exclusive range.
    // NOLINTNEXTLINE(readability-redundant-member-init): designated initializers may omit it (-Wmissing-field-initializers)
    LargeVector<std::uint32_t> identity{};  // a large container (D-240)
};

// `sys.dev.<device>.requests_per_scan`: the requests of one period of every
// poll group of the device (6.3).
[[nodiscard]] std::uint32_t requests_per_scan(const ReadPlan& plan) noexcept;

// True when `request` is part of a chain of companions (5.5), its last
// included: the planner's `chain_member`, which marks a chain's last
// request in no group's list too (PR 219 S11); or, for a plan that sets
// `chained` only, a `chained` request and the one after it in its group's
// list.
[[nodiscard]] bool in_chain(const ReadPlan& plan,
                            std::uint32_t request) noexcept;

// True when a demoted device with this plan can be probed without reading a
// side-effect or exclusive range (DI 7.4; D-366): it has a probe request,
// an identity cycle (whose requests never read one, D-147), or poll
// requests none of which reads one (a whole poll cycle is its probe, R8).
// False for a device that has no request in a poll group. Never allocates.
[[nodiscard]] bool probeable(const ReadPlan& plan) noexcept;

// The planned request (not a split form) a READ_NOW, a probe by one or a
// read-back of `point` sends (8.10, 8.14; the committee on 6b-3, B1 and
// B2; D-183): the first that reads the point and has neither
// `side_effect` nor `exclusive` set and is no part of a chain. None when
// no such request reads it: a wo point, a point only a side-effect or
// exclusive request reads, or one of a chain. Never allocates.
[[nodiscard]] std::optional<std::uint32_t> read_now_request(
    const ReadPlan& plan, std::uint32_t point) noexcept;

// No request in `read_now_requests`.
inline constexpr std::uint32_t NO_READ_NOW =
    std::numeric_limits<std::uint32_t>::max();

// `read_now_request` of each of the device's first `points` points, as one
// pass over the plan (NO_READ_NOW for none): linear in the plan's size,
// for the start, where one call per point would be quadratic in it (the
// output-dense memory tree of 8a-2c-1: about 100 s for 65,536 points a
// device). Allocates: not for real-time code.
[[nodiscard]] LargeVector<std::uint32_t> read_now_requests(const ReadPlan& plan,
                                                           std::size_t points);

// Plans the points of one device for `poll_groups` poll groups within
// `rules` (6.3). An atomic range is read whole. All points of a side-effect
// or exclusive range are read by one request, over the span from the first
// to the last unit they decode (CS A.4); an exclusive range's request holds
// nothing else. A point's cluster (5.5) is one request when it fits in one,
// with the points between; otherwise its requests are chained back to back,
// a side-effect request last (a chain reading two side-effect ranges is
// refused), and no side-effect point of another cluster joins a request of
// the chain.
// Never splits a point's span, never merges across spaces, unit ids or poll
// groups, never bridges a gap that touches a range. A bridged gap returns
// units that are never decoded. Every request keeps its space's `max_units`
// and `max_values`. A request of several parts outside every chain gets a
// split form of one request per part (a part keeps its clusters whole); a
// request that reads a side-effect range has none (CS A.4: never split).
// Returns INVALID_ARGUMENT for rules or points the compile step should have
// refused: overlapping ranges of different kinds, a point in a no-read
// range, a point across the edge of an exclusive range, a point, an atomic
// range or the points of one side-effect range that do not fit one request,
// a side-effect range read by more than one poll group, a poll group out of
// range, limits given twice for a space, an identity point in a side-effect
// or exclusive range or read with one, a point in no poll group that is not
// an identity point. Allocates; an allocation failure is
// RESOURCE_EXHAUSTED with `out` emptied, never an exception: a protocol
// calls it from `plan` (DI 2.2; D-250).
[[nodiscard]] Status plan_blocks(std::span<const PlanPoint> points,
                                 const ReadRules& rules,
                                 std::uint32_t poll_groups,
                                 ReadPlan& out) noexcept;

// True when two plans have the same requests by count and the same cycles
// (`by_group`, `identity`): a position in a cycle and a mark per request
// mean the same in both (a reload, D-216).
[[nodiscard]] bool same_cycles(const ReadPlan& old,
                               const ReadPlan& now) noexcept;

}  // namespace scada::driver

#endif  // SCADA_DRIVER_PLAN_H
