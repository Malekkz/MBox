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

#include <cstddef>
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

class Hasher;

// The digests of one compile, over one Document. Maps are hashed entry by
// entry, the entries' digests added modulo 2^128, so that the order the
// file wrote them in does not count; a device's points likewise. The keyed
// hash (siphash.h) keeps a crafted file from aiming at a collision, and
// nothing here allocates (the memory gate of PR 266).
class Digester {
public:
    explicit Digester(const conf::Document& document);

    // The channel item `item` of `channels`: its `channel` map's rows, and
    // the item's own keys but `devices` in its reset row.
    [[nodiscard]] RowDigests channel(conf::NodeId item);

    // The device `device`, its points' keys included; one walk per point.
    [[nodiscard]] RowDigests device(conf::NodeId device);

    // The `enums` of the map `map` (a device, or the file's root).
    [[nodiscard]] RowDigest enums(conf::NodeId map);

    // The output item `output`: its keys but `name` and `area`, its
    // fail-safe entry, every key but the ignored ones of its target point
    // `point` (none when the target is not a point of the file), and the
    // digests of the enumerations of its device and of the file.
    [[nodiscard]] RowDigest output(conf::NodeId output,
                                   std::optional<conf::NodeId> point,
                                   const RowDigest& device_enums,
                                   const RowDigest& file_enums,
                                   const conf::FailSafeActions* fail_safe);

    // The output's area authority: its `area` and its authority entry.
    [[nodiscard]] RowDigest authority(conf::NodeId output,
                                      const conf::OutputAuthority* entry_of);

private:
    void value(Hasher& hasher, conf::NodeId node,
               std::span<const std::string_view> skip);
    // One entry's digest: its key and value.
    [[nodiscard]] RowDigest entry(const conf::Entry& entry);
    // The sum of the entries of `map` whose row in `sorted` (in byte order
    // of key) is `wanted`.
    void row(Hasher& hasher, conf::NodeId map, std::span<const KeyEntry> sorted,
             KeyClass wanted);
    [[nodiscard]] static RowDigest point_part(std::string_view name,
                                              std::size_t count,
                                              const RowDigest& keys);
    [[nodiscard]] std::string_view name_of(conf::NodeId map) const;

    const conf::Document* document_;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_RELOAD_DIGEST_H
