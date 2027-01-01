#include "reload_digest.h"

#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/driver/compiled.h"
#include "siphash.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace scada::driver::detail {
namespace {

using conf::NodeId;
using conf::NodeKind;

// Each list says why a key is in its row, where DI 12's table does not say
// it word for word (D-214).
constexpr std::array CHANNEL_ROWS{
    KeyEntry{"name", KeyClass::NAME},
    // Compared on the compiled value: the row "enabled or disabled".
    KeyEntry{"enabled", KeyClass::IGNORED},
    KeyEntry{"poll_groups", KeyClass::LIVE},
    KeyEntry{"min_request_interval", KeyClass::LIVE},
    KeyEntry{"min_write_interval", KeyClass::LIVE},
    // Timing of the connection, as a device's timeout and retries are.
    KeyEntry{"reconnect", KeyClass::LIVE},
    KeyEntry{"lost_after_timeouts", KeyClass::LIVE},
    KeyEntry{"connect_timeout", KeyClass::LIVE},
    // The size of the worker's order queue: orders in it cross the swap.
    KeyEntry{"max_pending_writes", KeyClass::RESET},
    KeyEntry{"role", KeyClass::RESET},
    KeyEntry{"process_group", KeyClass::RESET},
    // The tag database's ring: in the tag set, so never changed by a
    // reload; RESET if it were.
    KeyEntry{"change_ring_capacity", KeyClass::RESET},
};

constexpr std::array DEVICE_ROWS{
    KeyEntry{"name", KeyClass::NAME},
    KeyEntry{"enabled", KeyClass::IGNORED},
    KeyEntry{"points", KeyClass::CHILDREN},
    KeyEntry{"timeout", KeyClass::LIVE},
    KeyEntry{"write_timeout", KeyClass::LIVE},
    KeyEntry{"write_timeout_per_value", KeyClass::LIVE},
    KeyEntry{"retries", KeyClass::LIVE},
    KeyEntry{"busy_retries", KeyClass::LIVE},
    KeyEntry{"demote_after", KeyClass::LIVE},
    KeyEntry{"backoff", KeyClass::LIVE},
    KeyEntry{"backoff_max", KeyClass::LIVE},
    KeyEntry{"startup_grace", KeyClass::LIVE},
    KeyEntry{"min_request_interval", KeyClass::LIVE},
    KeyEntry{"min_write_interval", KeyClass::LIVE},
    KeyEntry{"keepalive", KeyClass::LIVE},
    // Read rules.
    KeyEntry{"max_values_per_request", KeyClass::LIVE},
    KeyEntry{"read", KeyClass::LIVE},
    // Informative (CW-607).
    KeyEntry{"idle_timeout", KeyClass::LIVE},
    KeyEntry{"enums", KeyClass::LIVE},
    // Encoding and identity.
    KeyEntry{"device_time", KeyClass::RESET},
    KeyEntry{"time_sync", KeyClass::RESET},
    KeyEntry{"acquisition", KeyClass::RESET},
    KeyEntry{"on_mismatch", KeyClass::RESET},
    KeyEntry{"identify", KeyClass::RESET},
    KeyEntry{"health", KeyClass::RESET},
    KeyEntry{"restart_indication", KeyClass::RESET},
    KeyEntry{"bit_order", KeyClass::RESET},
    KeyEntry{"functions", KeyClass::RESET},
    KeyEntry{"address_base", KeyClass::RESET},
    // Keys of the expansion, not in an expanded file; RESET if they were.
    KeyEntry{"template", KeyClass::RESET},
    KeyEntry{"params", KeyClass::RESET},
    KeyEntry{"defaults", KeyClass::RESET},
    KeyEntry{"overrides", KeyClass::RESET},
    KeyEntry{"disable", KeyClass::RESET},
    KeyEntry{"only", KeyClass::RESET},
};

constexpr std::array POINT_ROWS{
    KeyEntry{"name", KeyClass::NAME},
    // Scaling, markers, `max_age`, read rules.
    KeyEntry{"scale", KeyClass::LIVE},
    KeyEntry{"range", KeyClass::LIVE},
    KeyEntry{"raw_range", KeyClass::LIVE},
    KeyEntry{"invert", KeyClass::LIVE},
    KeyEntry{"on_invalid", KeyClass::LIVE},
    KeyEntry{"invalid_values", KeyClass::LIVE},
    KeyEntry{"counter", KeyClass::LIVE},
    KeyEntry{"quality_from", KeyClass::LIVE},
    KeyEntry{"max_age", KeyClass::LIVE},
    KeyEntry{"poll_group", KeyClass::LIVE},
    KeyEntry{"enum", KeyClass::LIVE},
    KeyEntry{"states", KeyClass::LIVE},
    // Addresses and encoding.
    KeyEntry{"address", KeyClass::RESET},
    KeyEntry{"value_type", KeyClass::RESET},
    KeyEntry{"storage", KeyClass::RESET},
    KeyEntry{"kind", KeyClass::RESET},
    KeyEntry{"tag", KeyClass::RESET},
    KeyEntry{"bits", KeyClass::RESET},
    KeyEntry{"exponent_from", KeyClass::RESET},
    KeyEntry{"source_time_from", KeyClass::RESET},
    KeyEntry{"device_time", KeyClass::RESET},
    KeyEntry{"replace", KeyClass::RESET},
    // `access` changes what is polled (`wo` is not): the read plan.
    KeyEntry{"access", KeyClass::RESET},
    // The write side: only the outputs on the point.
    KeyEntry{"write_limits", KeyClass::WRITE},
    KeyEntry{"dangerous", KeyClass::WRITE},
    // Read by other services, never by the driver.
    KeyEntry{"alarms", KeyClass::IGNORED},
    KeyEntry{"logging", KeyClass::IGNORED},
    KeyEntry{"description", KeyClass::IGNORED},
    KeyEntry{"label", KeyClass::IGNORED},
    KeyEntry{"unit", KeyClass::IGNORED},
    KeyEntry{"retain", KeyClass::IGNORED},
    KeyEntry{"retain_max_age", KeyClass::IGNORED},
    KeyEntry{"update_period", KeyClass::IGNORED},
    KeyEntry{"when", KeyClass::IGNORED},
};

constexpr std::array OUTPUT_ROWS{
    KeyEntry{"name", KeyClass::NAME},
    KeyEntry{"area", KeyClass::AUTHORITY},
};

// The keys of a bit (CS 5.4) the driver never reads.
constexpr std::array<std::string_view, 5> BIT_IGNORED{
    "alarms", "logging", "description", "retain", "label"};

// `rows` in byte order of key, for a binary search: the compile looks up
// every key of the file (PR 266, item 4).
template <std::size_t N>
constexpr std::array<KeyEntry, N> by_key(std::array<KeyEntry, N> rows) {
    std::sort(rows.begin(), rows.end(),
              [](const KeyEntry& left, const KeyEntry& right) {
                  return left.key < right.key;
              });
    return rows;
}

constexpr std::array CHANNEL_BY_KEY = by_key(CHANNEL_ROWS);
constexpr std::array DEVICE_BY_KEY = by_key(DEVICE_ROWS);
constexpr std::array POINT_BY_KEY = by_key(POINT_ROWS);
constexpr std::array OUTPUT_BY_KEY = by_key(OUTPUT_ROWS);

// The row of `key` in `sorted`, RESET when it is not there.
KeyClass row_in(std::span<const KeyEntry> sorted,
                std::string_view key) noexcept {
    const auto found =
        std::lower_bound(sorted.begin(), sorted.end(), key,
                         [](const KeyEntry& entry, std::string_view wanted) {
                             return entry.key < wanted;
                         });
    return found != sorted.end() && found->key == key ? found->row
                                                      : KeyClass::RESET;
}

// Parts are combined by addition modulo 2^128 (the committee's S2 on PR
// 266): in any order, with nothing to sort, so that the digests allocate
// nothing. The parts come from a keyed hash, so that no crafted set of them
// sums to another.
void add_into(RowDigest& sum, const RowDigest& part) noexcept {
    constexpr unsigned BYTE_BITS = 8;
    unsigned carry = 0;
    for (std::size_t index = 0; index < sum.size(); ++index) {
        const unsigned total =
            unsigned{sum.at(index)} + unsigned{part.at(index)} + carry;
        sum.at(index) = static_cast<std::uint8_t>(total);
        carry = total >> BYTE_BITS;
    }
}

}  // namespace

// One part's digest. Every piece is framed (a kind byte and a length) so
// that two different sequences of pieces never hash the same.
class Hasher {
    static constexpr std::uint64_t LOW_BITS = 0x7FU;
    static constexpr std::uint8_t MORE = 0x80U;
    static constexpr unsigned SHIFT = 7U;
    static constexpr std::size_t LENGTH_BYTES = 10;  // of a 64-bit number

public:
    void bytes(char kind, std::string_view text) noexcept {
        const std::array<std::uint8_t, 1> head{static_cast<std::uint8_t>(kind)};
        sip_.update(head);
        number(text.size());
        sip_.update(std::as_bytes(std::span(text)));
    }

    // `value` in 7-bit groups, low first: a short length takes one byte.
    void number(std::uint64_t value) noexcept {
        std::array<std::uint8_t, LENGTH_BYTES> out{};
        std::size_t used = 0;
        while (value > LOW_BITS) {
            out.at(used++) =
                static_cast<std::uint8_t>((value & LOW_BITS) | MORE);
            value >>= SHIFT;
        }
        out.at(used++) = static_cast<std::uint8_t>(value);
        sip_.update(std::span(out.data(), used));
    }

    void digest(const RowDigest& part) noexcept { sip_.update(part); }

    // A sum of `count` parts.
    void sum(std::size_t count, const RowDigest& total) noexcept {
        number(count);
        digest(total);
    }

    [[nodiscard]] RowDigest finish() noexcept { return sip_.finish(); }

private:
    // Keyed: a crafted file cannot aim at a collision (D-214).
    Sip128 sip_{reload_digest_key()};
};

std::span<const KeyEntry> channel_key_rows() noexcept {
    return CHANNEL_ROWS;
}
std::span<const KeyEntry> device_key_rows() noexcept {
    return DEVICE_ROWS;
}
std::span<const KeyEntry> point_key_rows() noexcept {
    return POINT_ROWS;
}
std::span<const KeyEntry> output_key_rows() noexcept {
    return OUTPUT_ROWS;
}

KeyClass row_of(std::span<const KeyEntry> rows, std::string_view key) noexcept {
    for (const KeyEntry& entry : rows) {
        if (entry.key == key) {
            return entry.row;
        }
    }
    return KeyClass::RESET;
}

Digester::Digester(const conf::Document& document) : document_(&document) {}

// NOLINTNEXTLINE(misc-no-recursion): bounded by the expanded file's nesting depth of 32 (CS 13.3)
void Digester::value(Hasher& hasher, NodeId node,
                     std::span<const std::string_view> skip) {
    switch (document_->kind(node)) {
        case NodeKind::SCALAR:
            hasher.bytes('S', document_->text(node));
            return;
        case NodeKind::SEQUENCE: {
            const std::span<const NodeId> items = document_->items(node);
            hasher.bytes('L', {});
            hasher.number(items.size());
            for (const NodeId item : items) {
                value(hasher, item, skip);
            }
            return;
        }
        case NodeKind::MAP: {
            // Each entry a part, added: the order of the keys does not count.
            RowDigest total{};
            std::size_t count = 0;
            for (const conf::Entry& each : document_->entries(node)) {
                const std::string_view key = document_->text(each.key);
                if (std::find(skip.begin(), skip.end(), key) != skip.end()) {
                    continue;
                }
                Hasher part;
                part.bytes('K', key);
                value(part, each.value, skip);
                add_into(total, part.finish());
                ++count;
            }
            hasher.bytes('M', {});
            hasher.sum(count, total);
            return;
        }
    }
}

RowDigest Digester::entry(const conf::Entry& entry) {
    Hasher part;
    const std::string_view key = document_->text(entry.key);
    part.bytes('K', key);
    // A bit's keys the driver never reads are left out.
    value(part, entry.value,
          key == "bits" ? std::span<const std::string_view>(BIT_IGNORED)
                        : std::span<const std::string_view>{});
    return part.finish();
}

void Digester::row(Hasher& hasher, NodeId map, std::span<const KeyEntry> sorted,
                   KeyClass wanted) {
    RowDigest total{};
    std::size_t count = 0;
    if (document_->kind(map) == NodeKind::MAP) {
        for (const conf::Entry& each : document_->entries(map)) {
            if (row_in(sorted, document_->text(each.key)) == wanted) {
                add_into(total, entry(each));
                ++count;
            }
        }
    }
    hasher.sum(count, total);
}

RowDigests Digester::channel(NodeId item) {
    Hasher live;
    Hasher reset;
    RowDigest file{};
    std::size_t count = 0;
    if (document_->kind(item) == NodeKind::MAP) {
        const std::optional<NodeId> keys = document_->find(item, "channel");
        row(live, keys.value_or(item), CHANNEL_BY_KEY, KeyClass::LIVE);
        row(reset, keys.value_or(item), CHANNEL_BY_KEY, KeyClass::RESET);
        for (const conf::Entry& each : document_->entries(item)) {
            const std::string_view key = document_->text(each.key);
            if (key != "channel" && key != "devices") {
                add_into(file, entry(each));  // `protocol`, `file`
                ++count;
            }
        }
    }
    reset.sum(count, file);
    return RowDigests{.live = live.finish(), .reset = reset.finish()};
}

RowDigests Digester::device(NodeId device) {
    Hasher live;
    Hasher reset;
    row(live, device, DEVICE_BY_KEY, KeyClass::LIVE);
    row(reset, device, DEVICE_BY_KEY, KeyClass::RESET);
    // Per point and row, one part framed by the point's name, its entries
    // added; the points' parts added: neither the order of the points nor
    // of their keys counts. One walk per point.
    RowDigest live_points{};
    RowDigest reset_points{};
    std::size_t points = 0;
    const std::optional<NodeId> list = document_->kind(device) == NodeKind::MAP
                                           ? document_->find(device, "points")
                                           : std::nullopt;
    if (list && document_->kind(*list) == NodeKind::SEQUENCE) {
        for (const NodeId point : document_->items(*list)) {
            RowDigest live_keys{};
            RowDigest reset_keys{};
            std::size_t live_count = 0;
            std::size_t reset_count = 0;
            if (document_->kind(point) == NodeKind::MAP) {
                for (const conf::Entry& each : document_->entries(point)) {
                    const KeyClass row_of_key =
                        row_in(POINT_BY_KEY, document_->text(each.key));
                    if (row_of_key == KeyClass::LIVE) {
                        add_into(live_keys, entry(each));
                        ++live_count;
                    } else if (row_of_key == KeyClass::RESET) {
                        add_into(reset_keys, entry(each));
                        ++reset_count;
                    }
                }
            }
            const std::string_view name = name_of(point);
            add_into(live_points, point_part(name, live_count, live_keys));
            add_into(reset_points, point_part(name, reset_count, reset_keys));
            ++points;
        }
    }
    live.sum(points, live_points);
    reset.sum(points, reset_points);
    return RowDigests{.live = live.finish(), .reset = reset.finish()};
}

RowDigest Digester::point_part(std::string_view name, std::size_t count,
                               const RowDigest& keys) {
    Hasher part;
    part.bytes('P', name);
    part.sum(count, keys);
    return part.finish();
}

RowDigest Digester::enums(NodeId map) {
    Hasher hasher;
    const std::optional<NodeId> table = document_->kind(map) == NodeKind::MAP
                                            ? document_->find(map, "enums")
                                            : std::nullopt;
    if (table) {
        hasher.bytes('C', "enums");
        value(hasher, *table, {});
    } else {
        hasher.bytes('N', "enums");
    }
    return hasher.finish();
}

RowDigest Digester::output(NodeId output, std::optional<NodeId> point,
                           const RowDigest& device_enums,
                           const RowDigest& file_enums,
                           const conf::FailSafeActions* fail_safe) {
    Hasher hasher;
    row(hasher, output, OUTPUT_BY_KEY, KeyClass::RESET);
    if (fail_safe != nullptr) {
        hasher.bytes('F', fail_safe->on_shutdown);
        hasher.bytes('F', fail_safe->on_control_loss);
        hasher.bytes('F', fail_safe->control_loss_after);
        hasher.bytes('F', fail_safe->on_generation_change);
        hasher.bytes('F', fail_safe->failsafe_retry);
        hasher.bytes('F', fail_safe->failsafe_max_refusals);
        hasher.bytes('F', fail_safe->latch_after);
        hasher.bytes('F', fail_safe->latch_window);
        hasher.bytes('F', fail_safe->latch_clear_after);
    } else {
        hasher.bytes('N', "fail_safe");
    }
    // The target's keys: a change of its scaling changes what raw value a
    // command writes (the lead's B2), so every key but the ignored ones.
    RowDigest target{};
    std::size_t count = 0;
    if (point && document_->kind(*point) == NodeKind::MAP) {
        for (const conf::Entry& each : document_->entries(*point)) {
            if (row_in(POINT_BY_KEY, document_->text(each.key)) !=
                KeyClass::IGNORED) {
                add_into(target, entry(each));
                ++count;
            }
        }
        hasher.bytes('T', {});
    } else {
        hasher.bytes('N', "point");
    }
    hasher.sum(count, target);
    // The enumerations it may read, each hashed once (the committee's B1).
    hasher.digest(device_enums);
    hasher.digest(file_enums);
    return hasher.finish();
}

RowDigest Digester::authority(NodeId output,
                              const conf::OutputAuthority* entry_of) {
    Hasher hasher;
    row(hasher, output, OUTPUT_BY_KEY, KeyClass::AUTHORITY);
    if (entry_of != nullptr) {
        hasher.bytes('A', entry_of->area);
        hasher.bytes('A', entry_of->local_blocks_auto);
        hasher.bytes('A', entry_of->panel_input);
        hasher.bytes('A', entry_of->panel_active);
    } else {
        hasher.bytes('N', "authority");
    }
    return hasher.finish();
}

std::string_view Digester::name_of(NodeId map) const {
    if (document_->kind(map) != NodeKind::MAP) {
        return {};
    }
    const std::optional<NodeId> name = document_->find(map, "name");
    return name && document_->kind(*name) == NodeKind::SCALAR
               ? document_->text(*name)
               : std::string_view{};
}

}  // namespace scada::driver::detail
