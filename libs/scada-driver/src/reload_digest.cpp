#include "reload_digest.h"

#include "scada/common/sha256.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/driver/compiled.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace scada::driver::detail {
namespace {

using conf::Document;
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
    // The write side: the outputs on the point.
    KeyEntry{"access", KeyClass::WRITE},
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

// One accumulating digest. Every part is framed (a kind byte and a length)
// so that two different sequences of parts never hash the same.
class Hasher {
    static constexpr std::size_t CHUNK = 256;
    static constexpr std::uint64_t LOW_BYTE = 0xFFU;
    static constexpr unsigned BYTE_BITS = 8U;

public:
    void bytes(char kind, std::string_view text) noexcept {
        const std::array<std::uint8_t, 1> head{static_cast<std::uint8_t>(kind)};
        sha_.update(head);
        number(text.size());
        // In chunks through a buffer: no cast of the text's characters.
        std::array<std::uint8_t, CHUNK> chunk{};
        while (!text.empty()) {
            const std::size_t take = std::min(CHUNK, text.size());
            std::transform(
                text.begin(), text.begin() + static_cast<std::ptrdiff_t>(take),
                chunk.begin(),
                [](char each) { return static_cast<std::uint8_t>(each); });
            sha_.update(std::span(chunk.data(), take));
            text.remove_prefix(take);
        }
    }

    void number(std::uint64_t value) noexcept {
        std::array<std::uint8_t, sizeof(value)> out{};
        for (std::uint8_t& byte : out) {
            byte = static_cast<std::uint8_t>(value & LOW_BYTE);
            value >>= BYTE_BITS;
        }
        sha_.update(out);
    }

    void digest(const RowDigest& part) noexcept { sha_.update(part); }

    [[nodiscard]] RowDigest finish() noexcept {
        const Sha256Digest full = sha_.finish();
        RowDigest out{};
        std::copy_n(full.begin(), out.size(), out.begin());
        return out;
    }

private:
    Sha256 sha_;
};

// The entries of the map `node` in byte order of key, so that the order
// the file wrote them in does not count.
std::vector<const conf::Entry*> sorted_entries(const Document& document,
                                               NodeId node) {
    std::vector<const conf::Entry*> out;
    const std::span<const conf::Entry> entries = document.entries(node);
    out.reserve(entries.size());
    for (const conf::Entry& entry : entries) {
        out.push_back(&entry);
    }
    std::sort(out.begin(), out.end(),
              [&document](const conf::Entry* left, const conf::Entry* right) {
                  return document.text(left->key) < document.text(right->key);
              });
    return out;
}

bool skipped(std::span<const std::string_view> skip, std::string_view key) {
    return std::find(skip.begin(), skip.end(), key) != skip.end();
}

// The value at `node` as written, a map's keys in `skip` left out.
// NOLINTNEXTLINE(misc-no-recursion): bounded by the expanded file's nesting depth of 32 (CS 13.3)
void hash_value(Hasher& hasher, const Document& document, NodeId node,
                std::span<const std::string_view> skip = {}) {
    switch (document.kind(node)) {
        case NodeKind::SCALAR:
            hasher.bytes('S', document.text(node));
            return;
        case NodeKind::SEQUENCE: {
            const std::span<const NodeId> items = document.items(node);
            hasher.number(items.size());
            hasher.bytes('L', {});
            for (const NodeId item : items) {
                hash_value(hasher, document, item, skip);
            }
            return;
        }
        case NodeKind::MAP: {
            hasher.bytes('M', {});
            for (const conf::Entry* entry : sorted_entries(document, node)) {
                const std::string_view key = document.text(entry->key);
                if (skipped(skip, key)) {
                    continue;
                }
                hasher.bytes('K', key);
                hash_value(hasher, document, entry->value, skip);
            }
            hasher.bytes('E', {});
            return;
        }
    }
}

// The key and value of one entry; `bits` without the keys of a bit the
// driver never reads.
void hash_entry(Hasher& hasher, const Document& document,
                const conf::Entry& entry) {
    const std::string_view key = document.text(entry.key);
    hasher.bytes('K', key);
    hash_value(hasher, document, entry.value,
               key == "bits" ? std::span<const std::string_view>(BIT_IGNORED)
                             : std::span<const std::string_view>{});
}

// The keys of the map `node` whose row is `row` in `rows`.
void hash_row(Hasher& hasher, const Document& document, NodeId node,
              std::span<const KeyEntry> rows, KeyClass row) {
    if (document.kind(node) != NodeKind::MAP) {
        hash_value(hasher, document, node);
        return;
    }
    for (const conf::Entry* entry : sorted_entries(document, node)) {
        if (row_of(rows, document.text(entry->key)) == row) {
            hash_entry(hasher, document, *entry);
        }
    }
}

void xor_into(RowDigest& into, const RowDigest& part) noexcept {
    std::transform(into.begin(), into.end(), part.begin(), into.begin(),
                   [](std::uint8_t left, std::uint8_t right) {
                       return static_cast<std::uint8_t>(left ^ right);
                   });
}

std::string_view name_of(const Document& document, NodeId map) {
    if (document.kind(map) != NodeKind::MAP) {
        return {};
    }
    const std::optional<NodeId> name = document.find(map, "name");
    return name && document.kind(*name) == NodeKind::SCALAR
               ? document.text(*name)
               : std::string_view{};
}

// One point's keys of `row`, framed by its name, so that the device's
// digest of all its points can combine them in any order (names are
// unique within a device, CF-416, so no two parts cancel).
RowDigest point_part(const Document& document, NodeId point, KeyClass row) {
    Hasher hasher;
    hasher.bytes('P', name_of(document, point));
    hash_row(hasher, document, point, POINT_ROWS, row);
    return hasher.finish();
}

void hash_optional_child(Hasher& hasher, const Document& document, NodeId map,
                         std::string_view key) {
    const std::optional<NodeId> child = document.kind(map) == NodeKind::MAP
                                            ? document.find(map, key)
                                            : std::nullopt;
    if (child) {
        hasher.bytes('C', key);
        hash_value(hasher, document, *child);
    } else {
        hasher.bytes('N', key);
    }
}

}  // namespace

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

RowDigests channel_digests(const Document& document, NodeId item) {
    Hasher live;
    Hasher reset;
    if (document.kind(item) == NodeKind::MAP) {
        for (const conf::Entry* entry : sorted_entries(document, item)) {
            const std::string_view key = document.text(entry->key);
            if (key == "devices") {
                continue;
            }
            if (key == "channel") {
                hash_row(live, document, entry->value, CHANNEL_ROWS,
                         KeyClass::LIVE);
                hash_row(reset, document, entry->value, CHANNEL_ROWS,
                         KeyClass::RESET);
                continue;
            }
            // `protocol` and `file`: the channel file it came from.
            hash_entry(reset, document, *entry);
        }
    }
    return RowDigests{.live = live.finish(), .reset = reset.finish()};
}

RowDigests device_digests(const Document& document, NodeId device) {
    Hasher live;
    Hasher reset;
    hash_row(live, document, device, DEVICE_ROWS, KeyClass::LIVE);
    hash_row(reset, document, device, DEVICE_ROWS, KeyClass::RESET);
    RowDigest live_points{};
    RowDigest reset_points{};
    std::size_t points = 0;
    if (document.kind(device) == NodeKind::MAP) {
        if (const std::optional<NodeId> list = document.find(device, "points");
            list && document.kind(*list) == NodeKind::SEQUENCE) {
            for (const NodeId point : document.items(*list)) {
                xor_into(live_points,
                         point_part(document, point, KeyClass::LIVE));
                xor_into(reset_points,
                         point_part(document, point, KeyClass::RESET));
                ++points;
            }
        }
    }
    live.number(points);
    live.digest(live_points);
    reset.number(points);
    reset.digest(reset_points);
    return RowDigests{.live = live.finish(), .reset = reset.finish()};
}

RowDigest output_digest(const Document& document, NodeId output,
                        std::optional<NodeId> point, NodeId device, NodeId root,
                        const conf::FailSafeActions* fail_safe) {
    Hasher hasher;
    hash_row(hasher, document, output, OUTPUT_ROWS, KeyClass::RESET);
    if (fail_safe != nullptr) {
        hasher.bytes('F', fail_safe->on_shutdown);
        hasher.bytes('F', fail_safe->on_control_loss);
        hasher.bytes('F', fail_safe->control_loss_after);
        hasher.bytes('F', fail_safe->on_generation_change);
        hasher.bytes('F', fail_safe->failsafe_retry);
        hasher.bytes('F', fail_safe->failsafe_max_refusals);
    } else {
        hasher.bytes('N', "fail_safe");
    }
    // The target's keys: a change of its scaling changes what raw value a
    // command writes (the lead's B2), so every key but the ignored ones.
    if (point && document.kind(*point) == NodeKind::MAP) {
        for (const conf::Entry* entry : sorted_entries(document, *point)) {
            if (row_of(POINT_ROWS, document.text(entry->key)) !=
                KeyClass::IGNORED) {
                hash_entry(hasher, document, *entry);
            }
        }
    } else {
        hasher.bytes('N', "point");
    }
    hash_optional_child(hasher, document, device, "enums");
    hash_optional_child(hasher, document, root, "enums");
    return hasher.finish();
}

RowDigest authority_digest(const Document& document, NodeId output,
                           const conf::OutputAuthority* entry) {
    Hasher hasher;
    hash_row(hasher, document, output, OUTPUT_ROWS, KeyClass::AUTHORITY);
    if (entry != nullptr) {
        hasher.bytes('A', entry->area);
        hasher.bytes('A', entry->local_blocks_auto);
        hasher.bytes('A', entry->panel_input);
        hasher.bytes('A', entry->panel_active);
    } else {
        hasher.bytes('N', "authority");
    }
    return hasher.finish();
}

RowDigest file_live_digest(const Document& document, NodeId root) {
    Hasher hasher;
    hash_optional_child(hasher, document, root, "enums");
    return hasher.finish();
}

}  // namespace scada::driver::detail
