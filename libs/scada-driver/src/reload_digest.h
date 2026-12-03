#ifndef SCADA_DRIVER_SRC_RELOAD_DIGEST_H
#define SCADA_DRIVER_SRC_RELOAD_DIGEST_H

// The compile step's row digests (DI 12; D-214): each key of a channel,
// device, point or output is given the row of DI 12's table its change
// falls under, and the keys of one row are hashed as written. A key the
// framework does not know is a protocol key (CS 4.1: the two key sets are
// disjoint), opaque to the framework: it resets its device or reconnects
// its channel, which is more than DI 12 asks for a protocol timing key
// (the lead's Q4: a phase-2 deviation).

#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/driver/compiled.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace scada::driver::detail {

// The row a key's change falls under.
enum class KeyClass : std::uint8_t {
    NAME,       // the name the object is matched by
    LIVE,       // applied live; run-time objects kept
    RESET,      // a device INITIALISING, a channel reconnecting, an
                // output's selection ended
    WRITE,      // a point's write side: only the outputs on it
    AUTHORITY,  // an output's area authority (R-23)
    IGNORED,    // a key the driver never reads (alarms, logging, units)
    CHILDREN,   // a list compared object by object (devices, points)
};

struct KeyEntry {
    std::string_view key;
    KeyClass row;
};

// The framework's keys of each object, with their rows. A key not listed
// is a protocol key: RESET.
[[nodiscard]] std::span<const KeyEntry> channel_key_rows() noexcept;
[[nodiscard]] std::span<const KeyEntry> device_key_rows() noexcept;
[[nodiscard]] std::span<const KeyEntry> point_key_rows() noexcept;
[[nodiscard]] std::span<const KeyEntry> output_key_rows() noexcept;

// The row of `key` in `rows`, RESET when it is not there.
[[nodiscard]] KeyClass row_of(std::span<const KeyEntry> rows,
                              std::string_view key) noexcept;

// The digests of the channel item `item` of `channels` (its `channel` map
// and the item's own keys but `devices`).
[[nodiscard]] RowDigests channel_digests(const conf::Document& document,
                                         conf::NodeId item);

// The digests of the device `device`, its points' keys included, each
// point's by its name so that the order of the points does not count.
[[nodiscard]] RowDigests device_digests(const conf::Document& document,
                                        conf::NodeId device);

// The digest of the output item `output`: its keys but `name` and `area`,
// its fail-safe entry, every key but the ignored ones of its target point
// `point` (none when the target is not a point of the file), and the
// enumerations of its device `device` and of the file (`root`).
[[nodiscard]] RowDigest output_digest(const conf::Document& document,
                                      conf::NodeId output,
                                      std::optional<conf::NodeId> point,
                                      conf::NodeId device, conf::NodeId root,
                                      const conf::FailSafeActions* fail_safe);

// The digest of the output's area authority: its `area` and its entry of
// the authority table.
[[nodiscard]] RowDigest authority_digest(const conf::Document& document,
                                         conf::NodeId output,
                                         const conf::OutputAuthority* entry);

// The digest of the file's own enumerations (`enums` of the root).
[[nodiscard]] RowDigest file_live_digest(const conf::Document& document,
                                         conf::NodeId root);

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_RELOAD_DIGEST_H
