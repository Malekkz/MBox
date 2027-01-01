#include "describe.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/driver/compiled.h"
#include "scada/driver/driver.h"
#include "scada/driver/point_rules.h"
#include "scada/driver/protocol.h"
#include "scada/driver/raw_value.h"
#include "scada/io/binding.h"
#include "scada/io/files_estimate.h"
#include "scada/io/io_hal.h"
#include "scada/io/profile.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::io::detail {

namespace {

using conf::Document;
using conf::NodeId;
using conf::NodeKind;
using driver::CompiledChannel;
using driver::CompiledDevice;
using driver::CompiledOutput;
using driver::CompiledPoint;

constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::int64_t NS_PER_S = 1'000'000'000;
// B.2: a line's offset, `debounce` and `filter`.
constexpr std::int64_t MAX_LINE_OFFSET = 1023;
constexpr std::int64_t MAX_DEBOUNCE_NS = NS_PER_S;
constexpr std::int64_t MAX_FILTER_NS = 60 * NS_PER_S;
// B.3: a profile's `period` and `seed`.
constexpr std::int64_t MIN_PERIOD_NS = 10 * NS_PER_MS;
constexpr std::int64_t MAX_PERIOD_NS = 3600 * NS_PER_S;
constexpr std::int64_t MAX_SEED = 0xFFFF'FFFF;
constexpr unsigned ANALOG_WIDTH = 64;

// Why this build runs no `gpio` channel (DI 11.3), where <linux/gpio.h> has
// no version 2 of the character device (D-345).
constexpr std::string_view GPIO_NOT_RUN =
    "the gpio backend is not in this build: its <linux/gpio.h> has no "
    "version 2 of the GPIO character device (Linux 5.10 or later)";

// The keys each profile type takes besides `type` (B.3), and which of them
// it requires.
struct ProfileKeys {
    std::string_view type;
    ProfileType value;
    std::array<std::string_view, 4> keys;
    std::array<std::string_view, 2> required;
};

constexpr std::array<ProfileKeys, 5> PROFILE_KEYS{{
    {"constant", ProfileType::CONSTANT, {"value", "", "", ""}, {"", ""}},
    {"ramp",
     ProfileType::RAMP,
     {"min", "max", "period", ""},
     {"max", "period"}},
    {"sine",
     ProfileType::SINE,
     {"min", "max", "period", "phase"},
     {"max", "period"}},
    {"square",
     ProfileType::SQUARE,
     {"min", "max", "period", "duty"},
     {"period", ""}},
    {"random",
     ProfileType::RANDOM,
     {"min", "max", "period", "seed"},
     {"max", "period"}},
}};

#if SCADA_IO_GPIO_V2
constexpr bool GPIO_IN_BUILD = true;
#else
constexpr bool GPIO_IN_BUILD = false;
#endif

class Describer {
public:
    Describer(const Document& document, const conf::ExpandedTree* tree,
              driver::ConfigErrors& errors)
        : document_(&document), tree_(tree), errors_(&errors) {}

    [[nodiscard]] bool ok() const noexcept { return ok_; }
    [[nodiscard]] const Document& document() const noexcept {
        return *document_;
    }

    [[nodiscard]] std::optional<NodeId> child(NodeId map,
                                              std::string_view key) const {
        if (document_->kind(map) != NodeKind::MAP) {
            return std::nullopt;
        }
        return document_->find(map, key);
    }

    [[nodiscard]] std::span<const NodeId> items(NodeId map,
                                                std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node || document_->kind(*node) != NodeKind::SEQUENCE) {
            return {};
        }
        return document_->items(*node);
    }

    // The text of a scalar node; empty for any other node.
    [[nodiscard]] std::string scalar(NodeId node) const {
        return document_->kind(node) == NodeKind::SCALAR
                   ? std::string(document_->text(node))
                   : std::string();
    }

    // The text of the scalar at `key`; none when it is absent.
    [[nodiscard]] std::optional<std::string> text(NodeId map,
                                                  std::string_view key) const {
        const std::optional<NodeId> node = child(map, key);
        if (!node) {
            return std::nullopt;
        }
        return scalar(*node);
    }

    [[nodiscard]] std::string name_of(NodeId map) const {
        return text(map, "name").value_or("");
    }

    // At the device instance, as validation places it, when the tree is
    // given; else at the node.
    void refuse(std::uint16_t code, NodeId node, std::string message) {
        ok_ = false;
        errors_->add(place(code, node, std::move(message)));
    }

    void warn(std::uint16_t code, NodeId node, std::string message) {
        conf::Diagnostic warning = place(code, node, std::move(message));
        warning.severity = conf::Severity::WARNING;
        errors_->add(std::move(warning));
    }

    void not_allowed(NodeId node, std::string_view key) {
        refuse(CF_VALUE, node,
               std::string(key) + ": " + scalar(node) + " is not allowed");
    }

    // not_allowed for the child at `key` of `map`, when there is one.
    void not_allowed_in(NodeId map, std::string_view key) {
        if (const std::optional<NodeId> node = child(map, key)) {
            not_allowed(*node, key);
        }
    }

    void missing(NodeId node, std::string_view key) {
        refuse(CF_MISSING, node, std::string(key) + " is missing");
    }

    // A duration at `key` within [0, highest]; 0 when absent.
    std::int64_t duration(NodeId map, std::string_view key,
                          std::int64_t highest) {
        const std::optional<NodeId> node = child(map, key);
        if (!node) {
            return 0;
        }
        const Result<std::int64_t> read =
            conf::to_duration_ns(*document_, *node);
        if (!read.ok() || read.value() < 0 || read.value() > highest) {
            not_allowed(*node, key);
            return 0;
        }
        return read.value();
    }

private:
    [[nodiscard]] conf::Diagnostic place(std::uint16_t code, NodeId node,
                                         std::string message) const {
        if (tree_ != nullptr) {
            return conf::expanded_diagnostic(*tree_, code, node,
                                             std::move(message));
        }
        return conf::Diagnostic{.severity = conf::Severity::ERROR,
                                .code = code,
                                .location = document_->location(node),
                                .message = std::move(message),
                                .notes = {}};
    }

    const Document* document_;
    const conf::ExpandedTree* tree_;
    driver::ConfigErrors* errors_;
    bool ok_ = true;
};

// --- Profiles (B.3) ---------------------------------------------------------

class ProfileReader {
public:
    ProfileReader(Describer& describer, NodeId node, std::string point,
                  std::string_view type)
        : describer_(&describer),
          node_(node),
          point_(std::move(point)),
          type_(type) {}

    void refuse(NodeId where, const std::string& what) {
        ok_ = false;
        describer_->refuse(CF_PROFILE, where,
                           "point " + point_ + ": profile " +
                               std::string(type_) + ": " + what);
    }

    [[nodiscard]] bool ok() const noexcept { return ok_; }

    // A finite number at `key`; `fallback` when absent.
    double number(std::string_view key, double fallback) {
        const std::optional<NodeId> found = describer_->child(node_, key);
        if (!found) {
            return fallback;
        }
        const Result<double> read =
            conf::to_decimal(describer_->document(), *found);
        if (!read.ok()) {
            refuse(*found, std::string(key) + " is not a finite number");
            return fallback;
        }
        return read.value();
    }

    std::int64_t period() {
        const std::optional<NodeId> found = describer_->child(node_, "period");
        if (!found) {
            return 0;
        }
        const Result<std::int64_t> read =
            conf::to_duration_ns(describer_->document(), *found);
        if (!read.ok() || read.value() < MIN_PERIOD_NS ||
            read.value() > MAX_PERIOD_NS) {
            refuse(*found, "period is not 10ms to 1h");
            return MIN_PERIOD_NS;
        }
        return read.value();
    }

    std::int64_t phase(std::int64_t period) {
        const std::optional<NodeId> found = describer_->child(node_, "phase");
        if (!found) {
            return 0;
        }
        const Result<std::int64_t> read =
            conf::to_duration_ns(describer_->document(), *found);
        if (!read.ok() || read.value() < 0 || read.value() > period) {
            refuse(*found, "phase is not 0ms to the period");
            return 0;
        }
        return read.value();
    }

    std::uint32_t seed() {
        const std::optional<NodeId> found = describer_->child(node_, "seed");
        if (!found) {
            return 0;
        }
        const Result<std::int64_t> read =
            conf::to_int64(describer_->document(), *found);
        if (!read.ok() || read.value() < 0 || read.value() > MAX_SEED) {
            refuse(*found, "seed is not an integer of 0 to 4294967295");
            return 0;
        }
        return static_cast<std::uint32_t>(read.value());
    }

private:
    Describer* describer_;
    NodeId node_;
    std::string point_;
    std::string_view type_;
    bool ok_ = true;
};

const ProfileKeys* profile_keys(std::string_view type) {
    for (const ProfileKeys& each : PROFILE_KEYS) {
        if (each.type == type) {
            return &each;
        }
    }
    return nullptr;
}

bool takes(const ProfileKeys& keys, std::string_view key) {
    return std::ranges::any_of(keys.keys, [key](std::string_view each) {
        return !each.empty() && each == key;
    });
}

// Each key the type does not take, and each it requires and lacks.
void check_profile_keys(Describer& describer, ProfileReader& reader,
                        NodeId node, const ProfileKeys& keys) {
    const Document& document = describer.document();
    for (const conf::Entry& entry : document.entries(node)) {
        const std::string_view name = document.text(entry.key);
        if (name != "type" && name != "replace" && !takes(keys, name)) {
            reader.refuse(entry.key, std::string(name) + " is not a key of it");
        }
    }
    for (const std::string_view required : keys.required) {
        if (!required.empty() && !describer.child(node, required)) {
            reader.refuse(node, std::string(required) + " is missing");
        }
    }
}

// The rules a digital line adds (B.3).
void check_digital(ProfileReader& reader, NodeId node, const Profile& profile) {
    if (profile.type == ProfileType::CONSTANT) {
        if (profile.value != 0 && profile.value != 1) {
            reader.refuse(node, "a digital line takes value 0 or 1");
        }
        return;
    }
    if (profile.type == ProfileType::SQUARE) {
        if (profile.min != 0 || profile.max != 1) {
            reader.refuse(node, "a digital line takes min 0 and max 1");
        }
        return;
    }
    reader.refuse(node, "a digital line takes only constant and square");
}

// The profile of an input point at `node` (B.3); none, refused with CF-665,
// when B.3 does not allow it.
std::optional<Profile> compile_profile(Describer& describer, NodeId node,
                                       const std::string& point, bool digital) {
    const std::optional<std::string> type_text = describer.text(node, "type");
    const std::string type = type_text.value_or("");
    ProfileReader reader(describer, node, point, type);
    if (describer.document().kind(node) != NodeKind::MAP) {
        reader.refuse(node, "is not a map");
        return std::nullopt;
    }
    const ProfileKeys* keys = profile_keys(type);
    if (keys == nullptr) {
        reader.refuse(node,
                      type_text ? "type is not one of B.3" : "type is missing");
        return std::nullopt;
    }
    check_profile_keys(describer, reader, node, *keys);
    const bool square = keys->value == ProfileType::SQUARE;
    Profile profile{.type = keys->value};
    profile.value = reader.number("value", 0);
    profile.min = reader.number("min", 0);
    profile.max = reader.number("max", square ? 1 : 0);
    profile.duty = reader.number("duty", DEFAULT_DUTY);
    profile.period_ns = reader.period();
    profile.phase_ns = reader.phase(profile.period_ns);
    profile.seed = reader.seed();
    if (keys->value != ProfileType::CONSTANT && reader.ok() &&
        profile.min >= profile.max) {
        reader.refuse(node, "min is not below max");
    }
    if (square && (profile.duty <= 0 || profile.duty >= 1)) {
        reader.refuse(node, "duty is not above 0 and below 1");
    }
    if (digital) {
        check_digital(reader, node, profile);
    }
    if (!reader.ok()) {
        return std::nullopt;
    }
    return profile;
}

// --- Channels and points (B.1, B.2) -----------------------------------------

std::optional<Backend> backend_of(std::string_view text) {
    if (text == "simulator") {
        return Backend::SIMULATOR;
    }
    if (text == "gpio") {
        return Backend::GPIO;
    }
    if (text == "iio") {
        return Backend::IIO;
    }
    return std::nullopt;
}

// A text key that one backend needs and the others refuse (B.1).
std::string backend_text(Describer& describer, NodeId map, std::string_view key,
                         bool needed) {
    const std::optional<NodeId> node = describer.child(map, key);
    if (needed && (!node || describer.scalar(*node).empty())) {
        if (node) {
            describer.not_allowed(*node, key);
        } else {
            describer.missing(map, key);
        }
        return {};
    }
    if (!needed && node) {
        describer.not_allowed(*node, key);
        return {};
    }
    return node ? describer.scalar(*node) : std::string();
}

Scan scan_of(Describer& describer, NodeId map, const std::string& name) {
    const std::optional<NodeId> node = describer.child(map, "scan");
    if (!node) {
        return Scan::AUTO;
    }
    const std::string text = describer.scalar(*node);
    if (text == "every_cycle") {
        describer.warn(CW_EVERY_CYCLE, *node,
                       "channel " + name +
                           ": every_cycle is only for a controller whose "
                           "calls do not sleep");
        return Scan::EVERY_CYCLE;
    }
    if (text == "helper") {
        return Scan::HELPER;
    }
    if (text != "auto") {
        describer.not_allowed(*node, "scan");
    }
    return Scan::AUTO;
}

// A chip label or line name the kernel's field cannot hold: counted in
// bytes, as the `gpio` backend counts them at open (D-345, D-387).
bool too_long_for_gpio(std::string_view name) {
    return name.size() >= GPIO_NAME_BYTES;
}

// `gpiochipN` or `/dev/...`: a chip named by its number or a path, not by
// its label; either can change between boots (B.1; CF-666).
bool not_a_label(std::string_view chip) {
    if (chip.starts_with("/dev/")) {
        return true;
    }
    constexpr std::string_view PREFIX = "gpiochip";
    if (!chip.starts_with(PREFIX) || chip.size() == PREFIX.size()) {
        return false;
    }
    chip.remove_prefix(PREFIX.size());
    return std::ranges::all_of(
        chip, [](char each) { return each >= '0' && each <= '9'; });
}

// The channel keys of `item` (B.1) into `channel`.
void describe_channel(Describer& describer, NodeId item,
                      CompiledChannel& channel) {
    const std::optional<NodeId> map = describer.child(item, "channel");
    if (!map) {
        describer.missing(item, "channel");
        return;
    }
    auto binding = std::make_unique<ChannelBinding>();
    const std::optional<NodeId> backend_node = describer.child(*map, "backend");
    const std::optional<Backend> backend =
        backend_node ? backend_of(describer.scalar(*backend_node))
                     : std::nullopt;
    if (!backend) {
        if (backend_node) {
            describer.not_allowed(*backend_node, "backend");
        } else {
            describer.missing(*map, "backend");
        }
        return;
    }
    binding->backend = *backend;
    binding->chip =
        backend_text(describer, *map, "chip", *backend == Backend::GPIO);
    if (*backend == Backend::GPIO && not_a_label(binding->chip)) {
        describer.refuse(
            CF_CHIP_NUMBER, describer.child(*map, "chip").value_or(*map),
            "channel " + channel.name + ": chip " + binding->chip +
                ": name the chip by its label, not by number or path");
    }
    if (*backend == Backend::GPIO && too_long_for_gpio(binding->chip)) {
        describer.refuse(
            CF_NAME_TOO_LONG, describer.child(*map, "chip").value_or(*map),
            "channel " + channel.name + ": chip " +
                conf::quote_text(binding->chip) + " is longer than " +
                std::to_string(GPIO_NAME_BYTES - 1) + " bytes");
    }
    binding->device =
        backend_text(describer, *map, "device", *backend == Backend::IIO);
    binding->scan = scan_of(describer, *map, channel.name);
    if (*backend == Backend::SIMULATOR) {
        describer.warn(CW_SIMULATED, backend_node.value_or(*map),
                       "channel " + channel.name +
                           ": simulated: inputs are not read from and "
                           "outputs are not written to hardware");
    }
    if (!GPIO_IN_BUILD && *backend == Backend::GPIO && channel.enabled &&
        channel.not_run.empty()) {
        channel.not_run = std::string(GPIO_NOT_RUN);
    }
    channel.protocol = std::move(binding);
}

// `line` (B.2): an offset of 0 to 1,023 or a name.
void read_line(Describer& describer, NodeId node, PointBinding& point) {
    const Result<std::int64_t> offset =
        conf::to_int64(describer.document(), node);
    if (offset.ok()) {
        if (offset.value() < 0 || offset.value() > MAX_LINE_OFFSET) {
            describer.not_allowed(node, "line");
            return;
        }
        point.line_offset = static_cast<std::uint32_t>(offset.value());
        return;
    }
    point.line_name = describer.scalar(node);
    if (point.line_name.empty()) {
        describer.not_allowed(node, "line");
    }
}

// The keys of a digital line (B.2).
void read_digital(Describer& describer, NodeId address, PointBinding& point) {
    const std::optional<std::string> direction =
        describer.text(address, "direction");
    if (!direction) {
        describer.missing(address, "direction");
    } else if (*direction == "output") {
        point.direction = Direction::OUTPUT;
    } else if (*direction != "input") {
        describer.not_allowed_in(address, "direction");
    }
    if (const std::optional<NodeId> node =
            describer.child(address, "active_low")) {
        const Result<bool> read = conf::to_bool(describer.document(), *node);
        if (read.ok()) {
            point.active_low = read.value();
        } else {
            describer.not_allowed(*node, "active_low");
        }
    }
    if (const std::optional<std::string> bias =
            describer.text(address, "bias")) {
        if (*bias == "pull_up") {
            point.bias = Bias::PULL_UP;
        } else if (*bias == "pull_down") {
            point.bias = Bias::PULL_DOWN;
        } else if (*bias != "none") {
            describer.not_allowed_in(address, "bias");
        }
    }
    point.debounce_ns =
        describer.duration(address, "debounce", MAX_DEBOUNCE_NS);
    for (const std::string_view key : {"filter", "clamp"}) {
        if (const std::optional<NodeId> node = describer.child(address, key)) {
            describer.not_allowed(*node, key);  // an analog input's keys
        }
    }
}

// `clamp: [min, max]` of an analog input (B.2).
void read_clamp(Describer& describer, NodeId address, PointBinding& point) {
    const std::optional<NodeId> node = describer.child(address, "clamp");
    if (!node) {
        return;
    }
    const Document& document = describer.document();
    if (document.kind(*node) != NodeKind::SEQUENCE ||
        document.items(*node).size() != 2) {
        describer.not_allowed(*node, "clamp");
        return;
    }
    const Result<double> low =
        conf::to_decimal(document, document.items(*node)[0]);
    const Result<double> high =
        conf::to_decimal(document, document.items(*node)[1]);
    if (!low.ok() || !high.ok() || low.value() > high.value()) {
        describer.not_allowed(*node, "clamp");
        return;
    }
    point.clamp_min = low.value();
    point.clamp_max = high.value();
}

// The keys of an analog input (B.2).
void read_analog(Describer& describer, NodeId address, PointBinding& point) {
    point.digital = false;
    if (const std::optional<NodeId> node =
            describer.child(address, "direction")) {
        if (describer.scalar(*node) != "input") {
            describer.not_allowed(*node, "direction");
        }
    }
    for (const std::string_view key : {"active_low", "bias", "debounce"}) {
        if (const std::optional<NodeId> node = describer.child(address, key)) {
            describer.not_allowed(*node, key);  // a digital line's keys
        }
    }
    point.filter_ns = describer.duration(address, "filter", MAX_FILTER_NS);
    read_clamp(describer, address, point);
}

// Which of `line` and `channel` the backend takes, and the point's kind.
bool read_place(Describer& describer, NodeId address, Backend backend,
                PointBinding& point) {
    const std::optional<NodeId> line = describer.child(address, "line");
    const std::optional<NodeId> channel = describer.child(address, "channel");
    const bool takes_line = backend != Backend::IIO;
    const bool takes_channel = backend != Backend::GPIO;
    if (line && channel) {
        describer.not_allowed(*channel, "channel");  // one or the other
        return false;
    }
    if (line && !takes_line) {
        describer.not_allowed(*line, "line");
        return false;
    }
    if (channel && !takes_channel) {
        describer.not_allowed(*channel, "channel");
        return false;
    }
    if (!line && !channel) {
        describer.missing(address, takes_line ? "line" : "channel");
        return false;
    }
    if (line) {
        read_line(describer, *line, point);
        read_digital(describer, address, point);
        return true;
    }
    point.analog_channel = describer.scalar(*channel);
    if (point.analog_channel.empty()) {
        describer.not_allowed(*channel, "channel");
    }
    read_analog(describer, address, point);
    return true;
}

// `invert: true` at `node` (a point, or one of its `bits`): CF-672 at the
// key, with `name` in the message.
void refuse_inverted(Describer& describer, NodeId node, std::string_view name) {
    const std::optional<NodeId> invert = describer.child(node, "invert");
    if (!invert) {
        return;
    }
    const Result<bool> read = conf::to_bool(describer.document(), *invert);
    if (read.ok() && read.value()) {
        describer.refuse(CF_INVERT_ON_IO_LINE, *invert,
                         std::string(name) +
                             ": invert is not used on scada-io lines; use "
                             "active_low");
    }
}

// `invert: true` on a scada-io point, input or output, or on one of its
// `bits` (CF-672, #664): the framework compiles both for every protocol
// (CS 4.7, 5.4), but a local line's inversion is `active_low`. `invert:
// false`, the default, changes nothing and is accepted; a value that is not
// a bool is the framework's CF-641.
void refuse_invert(Describer& describer, NodeId node, std::string_view name) {
    refuse_inverted(describer, node, name);
    const std::optional<NodeId> bits = describer.child(node, "bits");
    if (!bits || describer.document().kind(*bits) != NodeKind::MAP) {
        return;
    }
    for (const conf::Entry& bit : describer.document().entries(*bits)) {
        if (describer.document().kind(bit.value) != NodeKind::MAP) {
            continue;  // a bare name: no `invert`
        }
        const std::optional<NodeId> bit_name =
            describer.child(bit.value, "name");
        refuse_inverted(describer, bit.value,
                        bit_name ? describer.scalar(*bit_name) : name);
    }
}

// `filter` and `clamp` of an analog input (B.2): the framework's analog
// rule, which clamps the scaled value and then filters it (DI 5.1 step 4;
// D-412). None when the point sets neither, so that it is processed as
// before; `filter: 0ms` is no filter.
void analog_rule(const PointBinding& point, driver::PointRules& rules) {
    if (point.filter_ns == 0 && !point.clamp_min.has_value()) {
        return;
    }
    driver::AnalogRule rule{.filter_ns = point.filter_ns};
    if (point.clamp_min.has_value() && point.clamp_max.has_value()) {
        rule.clamp = true;
        rule.min = *point.clamp_min;
        rule.max = *point.clamp_max;
    }
    rules.analog = rule;
}

// One point's address (B.2, B.3), on channel `channel_name`.
void describe_point(Describer& describer, NodeId node, Backend backend,
                    std::string_view channel_name, CompiledPoint& out) {
    refuse_invert(describer, node, out.name);
    const std::optional<NodeId> address = describer.child(node, "address");
    if (!address) {
        describer.missing(node, "address");
        return;
    }
    auto binding = std::make_unique<PointBinding>();
    if (!read_place(describer, *address, backend, *binding)) {
        return;
    }
    if (backend == Backend::GPIO && too_long_for_gpio(binding->line_name)) {
        describer.refuse(CF_NAME_TOO_LONG,
                         describer.child(*address, "line").value_or(*address),
                         "channel " + std::string(channel_name) + ": line " +
                             conf::quote_text(binding->line_name) +
                             " is longer than " +
                             std::to_string(GPIO_NAME_BYTES - 1) + " bytes");
    }
    if (const std::optional<NodeId> at_start =
            describer.child(*address, "at_start");
        at_start && binding->direction != Direction::OUTPUT) {
        describer.not_allowed(*at_start, "at_start");  // an output's key
    }
    if (const std::optional<NodeId> profile =
            describer.child(*address, "profile")) {
        if (backend != Backend::SIMULATOR) {
            describer.refuse(CF_PROFILE, *profile,
                             "point " + out.name +
                                 ": profile: only a simulator channel takes "
                                 "one");
        } else if (binding->direction == Direction::OUTPUT) {
            describer.refuse(
                CF_PROFILE, *profile,
                "point " + out.name + ": profile: an output takes none");
        } else if (std::optional<Profile> made = compile_profile(
                       describer, *profile, out.name, binding->digital)) {
            binding->profile = *made;
        }
    }
    if (binding->digital) {
        out.rules.raw_kind = driver::RawKind::BOOL;
        out.rules.raw_width = 1;
    } else {
        out.rules.raw_kind = driver::RawKind::FLOAT;
        out.rules.raw_width = ANALOG_WIDTH;
        analog_rule(*binding, out.rules);
    }
    out.protocol = std::move(binding);
}

// --- Outputs (B.2, CF-663) and lines (CF-662) -------------------------------

// An output's lists, the ones its kind needs (DI 8.3, D-180): one write of
// its target line, the order's value for a setpoint, high for `on` and low
// for `off`; no `off` for an on-only output (a pulse, a trigger, or
// `on_only`; CF-707), which the framework read before this compile.
void lists_of(CompiledOutput& output) {
    const auto one = [&output](driver::WriteStep::Carries carries,
                               std::uint64_t pattern) {
        driver::WriteList list;
        list.steps[0] = driver::WriteStep{.first = output.point,
                                          .carries = carries,
                                          .pattern = pattern,
                                          .width = 1};
        list.size = 1;
        return list;
    };
    if (output.kind == driver::OutputKind::SETPOINT) {
        output.value = one(driver::WriteStep::Carries::VALUE, 0);
        return;
    }
    output.on = one(driver::WriteStep::Carries::FIXED, 1);
    if (!output.on_only) {
        output.off = one(driver::WriteStep::Carries::FIXED, 0);
    }
}

// Each output's `at_start` and lists; then CF-663 for each output line that
// no output targets.
void describe_outputs(Describer& describer, std::span<const NodeId> point_nodes,
                      CompiledDevice& device) {
    std::vector<bool> targeted(device.points.size(), false);
    for (CompiledOutput& output : device.outputs) {
        if (output.point >= device.points.size() ||
            output.point >= point_nodes.size()) {
            continue;
        }
        targeted[output.point] = true;
        const NodeId node = point_nodes[output.point];
        const PointBinding* line = point_binding(device.points[output.point]);
        if (line == nullptr) {
            continue;  // refused already
        }
        if (!line->digital || line->direction != Direction::OUTPUT) {
            describer.refuse(CF_VALUE, node,
                             "point " + device.points[output.point].name +
                                 " is the target of output " + output.name +
                                 " and is not an output line");
            continue;
        }
        const std::optional<NodeId> address = describer.child(node, "address");
        const std::optional<std::string> at_start =
            address ? describer.text(*address, "at_start") : std::nullopt;
        if (at_start == "hold") {
            output.fail_safe.at_start = driver::AtStart::HOLD;
        } else if (at_start == "safe") {
            output.fail_safe.at_start = driver::AtStart::SAFE;
        } else if (at_start && address) {
            describer.not_allowed_in(*address, "at_start");
        }
        // No at_start: the framework refuses the output at its place
        // (CF-642, DI 13.5).
        lists_of(output);
    }
    for (std::size_t index = 0;
         index < device.points.size() && index < point_nodes.size(); ++index) {
        const PointBinding* line = point_binding(device.points[index]);
        if (line != nullptr && line->direction == Direction::OUTPUT &&
            !targeted[index]) {
            const std::string where = line->line_name.empty()
                                          ? std::to_string(line->line_offset)
                                          : line->line_name;
            describer.refuse(CF_UNTARGETED_OUTPUT, point_nodes[index],
                             "point " + device.points[index].name + ": line " +
                                 where +
                                 " is an output line that no output targets");
        }
    }
}

// The lines in use, by the place that names them: a simulator channel's
// own, a gpio chip's, an iio device's (CF-662).
class LineUse {
public:
    void claim(Describer& describer, const ChannelBinding& channel,
               std::size_t channel_index, NodeId node,
               const CompiledPoint& point) {
        const PointBinding* binding = point_binding(point);
        if (binding == nullptr) {
            return;
        }
        std::string line;
        if (!binding->digital) {
            line = binding->analog_channel;
        } else if (!binding->line_name.empty()) {
            line = binding->line_name;
        } else {
            line = std::to_string(binding->line_offset);
        }
        std::string key;
        switch (channel.backend) {
            case Backend::SIMULATOR:
                key = "s/" + std::to_string(channel_index);
                break;
            case Backend::GPIO:
                key = "g/" + channel.chip;
                break;
            case Backend::IIO:
                key = "i/" + channel.device;
                break;
        }
        // A name and an offset are kept apart: which name an offset has is
        // the chip's, known only at run time.
        key += (binding->digital && binding->line_name.empty()) ? "/o/" : "/n/";
        key += line;
        const auto [at, fresh] = used_.emplace(std::move(key), point.name);
        if (!fresh) {
            describer.refuse(CF_SHARED_LINE, node,
                             "points " + at->second + " and " + point.name +
                                 " use line " + line);
        }
    }

private:
    std::map<std::string, std::string> used_;
};

// Why this build serves no output of a channel of `binding`; empty if it
// does. The one rule of the check (CF-671) and of the run-time compile
// (`not_run`), so that a tree the check refuses for its outputs never drives
// one, and the other way round (D-411). What it cannot know is the bus of a
// `gpio` chip: `scan: auto` off the platform bus is refused at the open.
std::string_view outputs_not_served(const ChannelBinding& binding) noexcept {
    if (binding.backend == Backend::IIO) {
        return "an iio channel serves no outputs yet";
    }
    if (binding.backend == Backend::GPIO && !GPIO_IN_BUILD) {
        return GPIO_NOT_RUN;
    }
    if (binding.scan == Scan::HELPER) {
        return "outputs on a helper channel are not served by this build "
               "(scan: helper; D-355)";
    }
    return {};
}

// A channel whose outputs this build does not serve is not run: none of its
// lines is requested, so no level is driven without its fail-safe rules
// (D-305, D-355, D-359).
void leave_unserved_out(CompiledChannel& channel) {
    const ChannelBinding* const binding = channel_binding(channel);
    if (binding == nullptr || !channel.enabled || !channel.not_run.empty() ||
        std::ranges::all_of(channel.devices, [](const CompiledDevice& device) {
            return device.outputs.empty();
        })) {
        return;
    }
    channel.not_run = std::string(outputs_not_served(*binding));
}

// The size of a file with an output (B.5; D-355). At a generation change the
// new version's file must be read within a bound; when it is not, every
// output takes its `on_shutdown`, although nothing is wrong with it.
void check_size(Describer& describer, NodeId root,
                const driver::CompiledConfig& out) {
    std::size_t points = 0;
    bool outputs = false;
    for (const CompiledChannel& channel : out.channels) {
        for (const CompiledDevice& device : channel.devices) {
            points += device.points.size();
            outputs = outputs || !device.outputs.empty();
        }
    }
    if (!outputs) {
        return;
    }
    if (points > MAX_POINTS_WITH_OUTPUTS) {
        describer.refuse(CF_NOT_READ_IN_TIME, root,
                         std::to_string(points) +
                             " points in a configuration with outputs, the "
                             "limit is " +
                             std::to_string(MAX_POINTS_WITH_OUTPUTS));
    } else if (points >= POINTS_WARNED) {
        describer.warn(CW_MAY_NOT_BE_READ_IN_TIME, root,
                       std::to_string(points) +
                           " points: on a loaded unit a coordinated restart "
                           "may not read them in time, and every output then "
                           "takes its on_shutdown");
    }
}

// Whether `output` of `device` has a digital output line as its target, as
// `describe_outputs` requires: any other target is refused there, once. With
// a place in the file for a diagnostic.
bool on_output_line(const CompiledOutput& output, const CompiledDevice& device,
                    std::span<const NodeId> point_nodes) {
    if (output.point >= point_nodes.size() ||
        output.point >= device.points.size()) {
        return false;
    }
    const PointBinding* const line = point_binding(device.points[output.point]);
    return line != nullptr && line->digital &&
           line->direction == Direction::OUTPUT;
}

std::string output_text(const std::string& channel,
                        const CompiledOutput& output, std::string_view text) {
    std::string message = "channel ";
    message.append(channel)
        .append(": output ")
        .append(output.name)
        .append(": ")
        .append(text);
    return message;
}

// Stage 7's refusal of each output that this build does not serve, at its
// target line (CF-671; D-305, D-355), so that such a tree is not committed.
// A run-time compile does not refuse it: a tree active before an upgrade
// runs with that channel not run.
void refuse_unserved_outputs(Describer& describer, const std::string& channel,
                             const ChannelBinding& binding,
                             std::span<const NodeId> point_nodes,
                             const CompiledDevice& device) {
    const std::string_view why = outputs_not_served(binding);
    if (why.empty()) {
        return;
    }
    for (const CompiledOutput& output : device.outputs) {
        if (on_output_line(output, device, point_nodes)) {
            describer.refuse(CF_OUTPUT_NOT_SERVED, point_nodes[output.point],
                             output_text(channel, output, why));
        }
    }
}

// Each `gpio` output of a channel with an explicit `every_cycle` (CW-673;
// D-411): the file does not say where the chip sits, so the text is
// conditional. `scada-io` warns at the open when the chip is off the
// platform bus (DI 11.3, `io-outputs-bus-may-stall`).
void warn_every_cycle_outputs(Describer& describer, const std::string& channel,
                              const ChannelBinding& binding,
                              std::span<const NodeId> point_nodes,
                              const CompiledDevice& device) {
    if (binding.backend != Backend::GPIO || binding.scan != Scan::EVERY_CYCLE) {
        return;
    }
    for (const CompiledOutput& output : device.outputs) {
        if (on_output_line(output, device, point_nodes)) {
            describer.warn(
                CW_OUTPUT_MAY_STALL_SCAN, point_nodes[output.point],
                output_text(channel, output,
                            "on an I2C, SPI or USB chip a hung bus stalls "
                            "the scan: scada-io exits and every local output "
                            "goes to its on_shutdown; use scan: auto unless "
                            "the chip is memory-mapped"));
        }
    }
}

}  // namespace

Status describe(const driver::DriverConfig& config, driver::CompiledConfig& out,
                driver::ConfigErrors& errors, bool checking) {
    Describer describer(*config.document, config.tree, errors);
    LineUse lines;
    std::size_t channel_index = 0;
    for (const NodeId item : describer.items(config.root, "channels")) {
        if (channel_index >= out.channels.size()) {
            break;  // the framework compiled each channel of the file
        }
        CompiledChannel& channel = out.channels[channel_index];
        describe_channel(describer, item, channel);
        if (auto* compiled =
                dynamic_cast<ChannelBinding*>(channel.protocol.get())) {
            compiled->scan_period_ns =
                out.scan_period_ns.value_or(driver::DEFAULT_SCAN_PERIOD_NS);
        }
        const ChannelBinding* binding = channel_binding(channel);
        std::size_t device_index = 0;
        for (const NodeId device_node : describer.items(item, "devices")) {
            if (binding == nullptr || device_index >= channel.devices.size()) {
                break;
            }
            CompiledDevice& device = channel.devices[device_index++];
            const std::span<const NodeId> points =
                describer.items(device_node, "points");
            for (std::size_t index = 0;
                 index < points.size() && index < device.points.size();
                 ++index) {
                describe_point(describer, points[index], binding->backend,
                               channel.name, device.points[index]);
                lines.claim(describer, *binding, channel_index, points[index],
                            device.points[index]);
            }
            describe_outputs(describer, points, device);
            warn_every_cycle_outputs(describer, channel.name, *binding, points,
                                     device);
            if (checking) {
                refuse_unserved_outputs(describer, channel.name, *binding,
                                        points, device);
            }
        }
        leave_unserved_out(channel);
        ++channel_index;
    }
    check_size(describer, config.root, out);
    if (checking) {
        // CW-1015 (#107 107-e2b): the tree's descriptors against the limit
        // this build installs in the unit, with the estimate the start uses.
        const std::uint64_t needed = total(estimate_files(nullptr, out));
        if (needed > UNIT_FILES_LIMIT) {
            describer.warn(CW_UNIT_LIMITS, config.root,
                           "process io needs " + std::to_string(needed) +
                               " descriptors; its unit allows " +
                               std::to_string(UNIT_FILES_LIMIT) +
                               " (the limit this build installs)");
        }
    }
    if (!describer.ok()) {
        return {StatusCode::INVALID_ARGUMENT, "an io key is refused"};
    }
    return {};
}

}  // namespace scada::io::detail
