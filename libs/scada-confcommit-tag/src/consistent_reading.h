#ifndef SCADA_CONFCOMMIT_TAG_CONSISTENT_READING_H
#define SCADA_CONFCOMMIT_TAG_CONSISTENT_READING_H

// How a reader takes a process's report from its two tags without pairing
// one configuration's id with another one's state (#289, decision D-232).
// The writer moves an id through 0: 0, then the new state, then the new
// id; a change of the state alone writes the state alone. The reader reads
// the id, the state, then the id again, and takes the pair only if both ids
// are the same non-zero value with the same change count of the record.
// The change count also rejects an id that moved away and back between the
// two reads.

#include "scada/confcommit/observe.h"
#include "scada/tag/scada_tag.h"

#include <cstdint>
#include <optional>

namespace scada::confcommit {

// One read of a `config_id` tag: its value if it reads as a report value,
// and the change count of its record.
struct IdRead {
    std::optional<std::uint64_t> value;
    std::uint32_t change_count = 0;

    friend bool operator==(const IdRead&, const IdRead&) = default;
};

// The passes before a reading is "not yet".
inline constexpr int READING_ATTEMPTS = 3;

// The value of a read that returned `code` as a report value of `type`:
// none on an error, another type or BAD (a dead owner's last value is no
// report).
[[nodiscard]] inline std::optional<std::uint64_t> report_value(
    int code, const scada_value& value, std::uint8_t type) noexcept {
    if (code != SCADA_OK || value.type != type ||
        value.quality == SCADA_QUALITY_BAD) {
        return std::nullopt;
    }
    return value.value;
}

// A process's report from `read_id` (an IdRead) and `read_state` (an
// optional state), in at most `attempts` passes of id, state, id:
// - two equal non-zero ids with equal change counts: that id and the
//   state;
// - no id in either read (none, or 0): no id, and the state. That state is
//   never paired with any id; it only feeds the report's last state;
// - otherwise the pass is torn and is tried again; after the last, nothing:
//   "not yet", never a guess.
template <typename ReadId, typename ReadState>
[[nodiscard]] ProcessReading consistent_reading(
    ReadId&& read_id, ReadState&& read_state, int attempts = READING_ATTEMPTS) {
    const auto no_id = [](const IdRead& read) {
        return !read.value.has_value() || *read.value == 0;
    };
    for (int attempt = 0; attempt < attempts; ++attempt) {
        const IdRead first = read_id();
        const std::optional<std::int64_t> state = read_state();
        const IdRead second = read_id();
        if (no_id(first) && no_id(second)) {
            return {.config_id = std::nullopt, .config_state = state};
        }
        if (!no_id(first) && first == second) {
            return {.config_id = first.value, .config_state = state};
        }
    }
    return {};
}

}  // namespace scada::confcommit

#endif  // SCADA_CONFCOMMIT_TAG_CONSISTENT_READING_H
