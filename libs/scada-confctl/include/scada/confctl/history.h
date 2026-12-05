#ifndef SCADA_CONFCTL_HISTORY_H
#define SCADA_CONFCTL_HISTORY_H

// What `scadactl config history` prints (configuration schemas 13.2;
// decision D-225): the history's entries, newest first, as lines or as one
// JSON document. Formatting only: the command reads the entries under the
// store lock and releases it before it formats them.

#include "scada/confstore/records.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace scada::confctl {

// The history as text, newest first. Each version is one block: its
// `started` entry (number, time in UTC, author, origin, comment, kind of
// apply, parent, processes not installed, warnings) with its result entry
// wherever the history holds it (result, time, "after restart", the
// version a refused G2 went back to, each process's time). A result whose
// `started` entry has rotated out is a block of its own that says so. A
// `switch_back` entry is a line of its own at its place. With `limit`, at
// most that many items (a block or a switch-back line) are shown, the
// newest. An empty history gives one line that says so.
[[nodiscard]] std::string history_text(
    std::span<const confstore::HistoryEntry> entries,
    std::optional<std::size_t> limit);

// The same as one JSON document:
// {"command":"history","entries":[...]}, each item an object with "kind"
// "version" or "switch_back", in the same order and with the same fields.
[[nodiscard]] std::string history_json(
    std::span<const confstore::HistoryEntry> entries,
    std::optional<std::size_t> limit);

// The version that was active before `active`, from the history's changes
// of `active` (D-225): a commit's `started` entry moves it from the parent
// it records to the new version, undone by a result `not applied`; a result
// `failed` with a version it went back to moves it back; a `switch_back` entry
// moves it from the refused version to its target. The version reached by the
// last of these changes that ended on `active` is left out; the one it
// came from is returned. None if no change ends on `active` (the first
// version, or one whose entries have rotated out).
[[nodiscard]] std::optional<confstore::VersionNumber> active_before(
    std::span<const confstore::HistoryEntry> entries,
    confstore::VersionNumber active);

// `time_ms` (milliseconds since 1970, UTC) as `YYYY-MM-DDTHH:MM:SS.mmmZ`.
[[nodiscard]] std::string utc_text(std::int64_t time_ms);

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_HISTORY_H
