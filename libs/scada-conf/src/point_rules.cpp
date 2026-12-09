// The keys of the points that need no protocol's address rules
// (configuration schemas contract 4.6 to 4.9 and 5.3; decision D-120, slice
// 7d-1 of #100).

#include "point_rules.h"

#include "scada/conf/defaults.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/name_pattern.h"
#include "scada/conf/node.h"
#include "scada/conf/references.h"
#include "scada/conf/scalar.h"
#include "scada/conf/tree.h"
#include "tree_reader.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace scada::conf {

namespace {

using detail::Reader;
using detail::Reporter;

constexpr std::uint16_t CF_SIZE_LIMIT = 113;
constexpr std::uint16_t CF_RANGE = 204;
// The most writes a day `write_limits` allows: the lead's interim cap,
// pending the contract revision on #136 (D-127).
constexpr std::uint64_t MAX_WRITES_PER_DAY = 100'000;
constexpr std::uint16_t CF_MAX_AGE_BELOW_UPDATE = 611;
constexpr std::uint16_t CF_COMPANION_GROUP = 612;
constexpr std::uint16_t CF_NO_STATES = 613;
constexpr std::uint16_t CF_WRITE_ONLY_READ = 614;
constexpr std::uint16_t CF_IDENTITY_NOT_READ = 616;
constexpr std::uint16_t CF_HEALTH_RULES_PER_POINT = 617;
constexpr std::uint16_t CF_NO_BIT_ORDER = 618;
constexpr std::uint16_t CF_NO_STORAGE = 619;
constexpr std::uint16_t CF_LOCAL_WRITE_LIMITS = 623;
constexpr std::uint16_t CF_KEEP_LAST_NO_MAX_AGE = 640;

// 4.6: the poll groups of a channel that gives none, and their periods.
constexpr std::array<std::pair<std::string_view, std::uint64_t>, 3>
    DEFAULT_PERIODS_MS = {{
        {defaults::POLL_GROUPS[0].name,
         static_cast<std::uint64_t>(defaults::POLL_GROUPS[0].period_ns /
                                    defaults::MILLISECOND)},
        {defaults::POLL_GROUPS[1].name,
         static_cast<std::uint64_t>(defaults::POLL_GROUPS[1].period_ns /
                                    defaults::MILLISECOND)},
        {defaults::POLL_GROUPS[2].name,
         static_cast<std::uint64_t>(defaults::POLL_GROUPS[2].period_ns /
                                    defaults::MILLISECOND)},
    }};

// 4.7: a point without `poll_group` is in `normal`.
constexpr std::string_view DEFAULT_GROUP = defaults::POLL_GROUP;

// 4.7: the default `max_age` is this many poll group periods.
constexpr std::uint64_t MAX_AGE_PERIODS =
    static_cast<std::uint64_t>(defaults::MAX_AGE_PERIODS);

// The keys a `wo` point must not have (CF-614).
constexpr std::array<std::string_view, 3> READ_KEYS = {"poll_group", "alarms",
                                                       "logging"};

// A point of the device being checked.
struct Point {
    NodeId node = 0;
    // Its place in the device's points by name.
    std::size_t index = 0;
    bool read = true;  // not `wo`
    // Its `poll_group`, or `normal`; a `wo` point is in none, whatever this
    // says (4.7). A view into the expanded tree, or a constant.
    std::string_view group;
};

class Checker {
public:
    Checker(const ExpandedTree& tree, std::span<const CheckedFile> files,
            Diagnostics& diagnostics, std::uint64_t pattern_work)
        : max_pattern_work_(pattern_work),
          tree_(&tree),
          files_(files),
          expanded_(tree.document),
          reporter_(tree, diagnostics) {
        index_templates();
    }

    // `expanded_` is pointed into while it runs: not copied, not moved.
    Checker(const Checker&) = delete;
    Checker& operator=(const Checker&) = delete;
    Checker(Checker&&) = delete;
    Checker& operator=(Checker&&) = delete;
    ~Checker() = default;

    void run() {
        const NodeId root = expanded_.document().root();
        // A device given twice (CF-303) is checked once, by its name.
        std::set<std::string_view> devices;
        for (const NodeId channel : expanded_.items(root, "channels")) {
            read_channel(channel);
            for (const NodeId device : expanded_.items(channel, "devices")) {
                const std::optional<NodeId> name =
                    expanded_.scalar(device, "name");
                if (name &&
                    devices.insert(expanded_.document().text(*name)).second) {
                    check_device(device, expanded_.document().text(*name));
                }
            }
        }
        reporter_.flush();
    }

    // The points checked so far, for the tests (TestStageWork).
    [[nodiscard]] std::size_t points_checked() const noexcept {
        return points_checked_;
    }

private:
    // --- Placing errors --------------------------------------------------

    // The note names the point being checked, or `detail` outside one.
    void error(NodeId node, std::uint16_t code, std::string message,
               std::string_view detail = {}) {
        reporter_.error(expanded_.document(), node, code, std::move(message),
                        point_name_.empty()
                            ? std::string(detail)
                            : "point " + std::string(point_name_),
                        device_);
    }

    [[nodiscard]] std::string_view text(NodeId node) const {
        return expanded_.document().text(node);
    }

    // --- Channels ----------------------------------------------------------

    // The protocol and the poll group periods of a channel (4.6): its own
    // groups replace the defaults (D-116).
    void read_channel(NodeId channel) {
        protocol_ = expanded_.text_of(channel, "protocol");
        periods_.clear();
        const std::optional<NodeId> keys = expanded_.child(channel, "channel");
        const std::span<const Entry> groups =
            keys ? expanded_.entries(*keys, "poll_groups")
                 : std::span<const Entry>();
        if (keys && expanded_.child(*keys, "poll_groups")) {
            for (const Entry& group : groups) {
                const std::optional<std::uint64_t> period =
                    parse_duration_ms(expanded_.text_of(group.value, "period"));
                if (period) {
                    periods_.emplace(text(group.key), *period);
                }
            }
            return;
        }
        for (const auto& [group, period] : DEFAULT_PERIODS_MS) {
            periods_.emplace(group, period);
        }
    }

    // --- Devices -----------------------------------------------------------

    void check_device(NodeId device, std::string_view name) {
        device_ = name;
        points_.clear();
        const std::span<const NodeId> points =
            expanded_.items(device, "points");
        for (const NodeId point : points) {
            const std::optional<NodeId> point_name =
                expanded_.scalar(point, "name");
            if (!point_name) {
                continue;
            }
            points_.try_emplace(
                text(*point_name),
                Point{.node = point,
                      .read = expanded_.text_of(point, "access") != "wo",
                      .group = group_of(point)});
        }
        first_read_ = {};
        first_other_group_ = {};
        names_.clear();
        matched_.clear();
        names_.reserve(points_.size());
        for (auto& [point_name, point] : points_) {
            point.index = names_.size();
            names_.push_back(point_name);
        }
        for (const auto& [point_name, point] : points_) {
            if (!point.read) {
                continue;
            }
            if (first_read_.empty()) {
                first_read_ = point_name;
            } else if (point.group != points_.find(first_read_)->second.group) {
                first_other_group_ = point_name;
                break;
            }
        }
        for (const NodeId point : points) {
            const std::optional<NodeId> point_name =
                expanded_.scalar(point, "name");
            if (!point_name) {
                continue;
            }
            ++points_checked_;
            point_name_ = text(*point_name);
            check_point(point);
        }
        point_name_ = {};
        check_bit_order(device, points);
        check_health(device);
        check_identity(device);
    }

    // --- One point ---------------------------------------------------------

    void check_point(NodeId point) {
        const std::string_view access = expanded_.text_of(point, "access");
        const bool read = access != "wo";
        const std::optional<NodeId> access_node =
            expanded_.scalar(point, "access");
        if (access_node && (access == "rw" || access == "wo") &&
            !expanded_.child(point, "storage")) {
            error(*access_node, CF_NO_STORAGE,
                  "point " + quote_text(point_name_) +
                      " is writable and needs storage: volatile or nvm");
        }
        if (!read) {
            for (const std::string_view key : READ_KEYS) {
                if (const std::optional<NodeId> given = own_key(point, key);
                    given && !says_nothing(*given)) {
                    error(*given, CF_WRITE_ONLY_READ,
                          "point " + quote_text(point_name_) +
                              " is write-only and cannot be read");
                }
            }
        }
        // A `wo` point is never read: no value of it is invalid, stale or
        // refreshed, and it has no companions (4.7).
        if (read) {
            check_keep_last(point);
            check_max_age(point);
            check_companions(point);
        }
        // `states` maps the codes read; a `wo` double point writes its codes
        // by its write encoding (A.5).
        if (read && protocol_ == "modbus") {
            check_states(point);
        }
        check_write_limits(point);
        if (protocol_ == "io" && (access == "rw" || access == "wo")) {
            check_local_write_limits(point);
        }
    }

    // D-275 (CS 0.22, the owner's ruling of 2026-12-09 on #287): a writable
    // point of a local (`io`) channel has no write limit, given or from
    // `storage: nvm`'s default. After a crash a limited output would keep its
    // pre-crash level while the stop step drives every other output safe. An
    // input is never written, so its limits do nothing and are not refused.
    void check_local_write_limits(NodeId point) {
        if (const std::optional<NodeId> limits =
                expanded_.child(point, "write_limits")) {
            error(*limits, CF_LOCAL_WRITE_LIMITS,
                  "point " + quote_text(point_name_) +
                      " is local I/O and cannot have write_limits");
        }
        if (const std::optional<NodeId> storage =
                expanded_.scalar(point, "storage");
            storage && text(*storage) == "nvm") {
            error(*storage, CF_LOCAL_WRITE_LIMITS,
                  "point " + quote_text(point_name_) +
                      " is local I/O and cannot have storage: nvm, which "
                      "gives it write_limits");
        }
    }

    // D-127: `write_limits.max_per_day` at most MAX_WRITES_PER_DAY, the
    // interim cap; a value the schema refused is its CF-204 already.
    void check_write_limits(NodeId point) {
        const std::optional<NodeId> limits =
            expanded_.child(point, "write_limits");
        const std::optional<NodeId> per_day =
            limits ? expanded_.scalar(*limits, "max_per_day") : std::nullopt;
        if (!per_day) {
            return;
        }
        const std::optional<Integer> value = parse_integer(text(*per_day));
        if (value && !value->negative &&
            value->magnitude > MAX_WRITES_PER_DAY) {
            error(*per_day, CF_RANGE,
                  "write_limits.max_per_day must be between 0 and 100000");
        }
    }

    // The value of `key` of `point` when the point or an override wrote it;
    // a key only a `defaults` map gave is not the point's (D-120: M2 of the
    // review of #174).
    [[nodiscard]] std::optional<NodeId> own_key(NodeId point,
                                                std::string_view key) const {
        if (expanded_.document().kind(point) != NodeKind::MAP) {
            return std::nullopt;
        }
        for (const Entry& entry : expanded_.document().entries(point)) {
            if (text(entry.key) == key) {
                if (from_defaults(*tree_, entry.key)) {
                    return std::nullopt;
                }
                return entry.value;
            }
        }
        return std::nullopt;
    }

    // `none` and an empty list say "nothing": `logging: none`, `alarms: []`.
    [[nodiscard]] bool says_nothing(NodeId value) const {
        const Document& document = expanded_.document();
        return (document.kind(value) == NodeKind::SCALAR &&
                document.text(value) == "none") ||
               (document.kind(value) == NodeKind::SEQUENCE &&
                document.items(value).empty());
    }

    // CF-640: `keep_last` needs a `max_age` the point gives (D-120).
    void check_keep_last(NodeId point) {
        if (expanded_.child(point, "max_age")) {
            return;
        }
        const auto refuse = [this](NodeId site) {
            error(site, CF_KEEP_LAST_NO_MAX_AGE,
                  "point " + quote_text(point_name_) +
                      ": keep_last needs max_age");
        };
        if (const std::optional<NodeId> on_invalid =
                expanded_.scalar(point, "on_invalid");
            on_invalid && text(*on_invalid) == "keep_last") {
            refuse(*on_invalid);
        }
        for (const NodeId entry : expanded_.items(point, "invalid_values")) {
            if (const std::optional<NodeId> action =
                    expanded_.scalar(entry, "action");
                action && text(*action) == "keep_last") {
                refuse(*action);
            }
        }
    }

    // CF-611: the `max_age`, given or 3 periods of its poll group, below
    // `update_period`.
    void check_max_age(NodeId point) {
        const std::optional<NodeId> update =
            expanded_.scalar(point, "update_period");
        if (!update) {
            return;
        }
        const std::optional<std::uint64_t> update_ms =
            parse_duration_ms(text(*update));
        const std::optional<NodeId> given = expanded_.scalar(point, "max_age");
        std::optional<std::uint64_t> max_age_ms;
        if (given) {
            max_age_ms = parse_duration_ms(text(*given));
        } else if (const auto period = periods_.find(group_of(point));
                   period != periods_.end()) {
            max_age_ms = MAX_AGE_PERIODS * period->second;
        }
        if (update_ms && max_age_ms && *max_age_ms < *update_ms) {
            error(given.value_or(*update), CF_MAX_AGE_BELOW_UPDATE,
                  "point " + quote_text(point_name_) +
                      ": max_age is shorter than the device's update period");
        }
    }

    [[nodiscard]] std::string_view group_of(NodeId point) const {
        const std::string_view group = expanded_.text_of(point, "poll_group");
        return group.empty() ? DEFAULT_GROUP : group;
    }

    // CF-612: each companion of a read point is read in its poll group.
    void check_companions(NodeId point) {
        const std::string_view group = group_of(point);
        const auto need = [this, group](std::optional<NodeId> reference) {
            if (!reference) {
                return;
            }
            const std::string_view companion = text(*reference);
            const auto found = points_.find(companion);
            if (found == points_.end()) {
                return;  // CF-310 of the references (D-116)
            }
            if (!found->second.read || found->second.group != group) {
                error(*reference, CF_COMPANION_GROUP,
                      "point " + quote_text(point_name_) + ": " +
                          quote_text(companion) + " must be in poll group " +
                          quote_text(group));
            }
        };
        if (const std::optional<NodeId> exponent =
                expanded_.child(point, "exponent_from")) {
            need(expanded_.scalar(*exponent, "point"));
        }
        need(expanded_.scalar(point, "source_time_from"));
        for (const NodeId rule : expanded_.items(point, "quality_from")) {
            const std::optional<NodeId> companion =
                expanded_.scalar(rule, "point");
            if (companion && text(*companion) != "self") {
                need(companion);
            }
        }
    }

    // CF-613: a double point that is read, whose Modbus address is a field
    // or an integer (not `on` and `off`), needs `states` (5.3, A.2).
    void check_states(NodeId point) {
        const std::optional<NodeId> kind = expanded_.scalar(point, "kind");
        if (!kind || text(*kind) != "double_point" ||
            expanded_.child(point, "states")) {
            return;
        }
        // The field and integer shapes have a `field`, a `register` or
        // `parts`; an address with none of them is the two- or three-bit or
        // two-coil shape, given whole or refused by CF-202 already.
        const std::optional<NodeId> address = expanded_.child(point, "address");
        if (!address || expanded_.child(*address, "on") ||
            (!expanded_.child(*address, "field") &&
             !expanded_.child(*address, "register") &&
             !expanded_.child(*address, "parts"))) {
            return;
        }
        error(*kind, CF_NO_STATES,
              "point " + quote_text(point_name_) + ": states must be given");
    }

    // The first key of `point` that uses a bit, a field or `bits` (CF-618):
    // `bits`, a `bit` or `field` of its address or of a part of it, or of a
    // quality rule.
    [[nodiscard]] std::optional<NodeId> uses_bits(NodeId point) const {
        if (const std::optional<NodeId> bits = expanded_.child(point, "bits")) {
            return bits;
        }
        if (const std::optional<NodeId> address =
                expanded_.child(point, "address")) {
            if (const std::optional<NodeId> found = bit_of(*address)) {
                return found;
            }
            for (const std::string_view part : {"on", "off", "fault"}) {
                if (const std::optional<NodeId> sub =
                        expanded_.child(*address, part)) {
                    if (const std::optional<NodeId> found = bit_of(*sub)) {
                        return found;
                    }
                }
            }
        }
        for (const NodeId rule : expanded_.items(point, "quality_from")) {
            if (const std::optional<NodeId> found = bit_of(rule)) {
                return found;
            }
        }
        return std::nullopt;
    }

    // A `bit` or `field` of the map `map`.
    [[nodiscard]] std::optional<NodeId> bit_of(NodeId map) const {
        for (const std::string_view key : {"bit", "field"}) {
            if (const std::optional<NodeId> found = expanded_.child(map, key)) {
                return found;
            }
        }
        return std::nullopt;
    }

    // CF-618: `bit_order` wherever a bit or a field is used (4.2, 4.3, the
    // lead's ruling M3 of the review of #174): the points of the expanded
    // device, the instance's own included, a health rule's `good_when` and
    // an identity check's address. Once per device, at the first use, named
    // by the device's template, else by the device.
    void check_bit_order(NodeId device, std::span<const NodeId> points) {
        if (expanded_.scalar(device, "bit_order")) {
            return;
        }
        std::optional<NodeId> site;
        std::string detail;
        for (const NodeId point : points) {
            if (const std::optional<NodeId> bits = uses_bits(point)) {
                site = bits;
                detail =
                    "point " + std::string(expanded_.text_of(point, "name"));
                break;
            }
        }
        for (const auto& [key, part] : {std::pair{"health", "good_when"},
                                        std::pair{"identify", "address"}}) {
            for (const NodeId rule : expanded_.items(device, key)) {
                if (site) {
                    break;
                }
                if (const std::optional<NodeId> map =
                        expanded_.child(rule, part)) {
                    site = bit_of(*map);
                    detail = key;
                }
            }
        }
        if (!site) {
            return;
        }
        const std::string_view template_name = template_of(device);
        // Section 10's text, `{name}` the template, else the device.
        error(*site, CF_NO_BIT_ORDER,
              "template " +
                  quote_text(template_name.empty() ? device_ : template_name) +
                  " uses bits and needs bit_order",
              detail);
    }

    // The `template` of the instance `device` was made from, as its channel
    // file gives it; empty for a device without one.
    [[nodiscard]] std::string_view template_of(NodeId device) const {
        const std::optional<NodeId> name = expanded_.scalar(device, "name");
        if (!name || *name >= tree_->instance_of.size() ||
            tree_->instance_of[*name] >= tree_->instances.size()) {
            return {};
        }
        const Location& place = tree_->instances[tree_->instance_of[*name]];
        const auto found = templates_.find(
            std::tuple{std::string_view(place.file), place.line, place.column});
        return found == templates_.end() ? std::string_view() : found->second;
    }

    // The `template` of each device of the channel files, by the place of
    // its `name` key, as the expanded tree records instances.
    void index_templates() {
        for (const CheckedFile& checked : files_) {
            if (checked.source->path_class.type != FileType::CHANNEL ||
                checked.document == nullptr) {
                continue;
            }
            const Document& document = *checked.document;
            const std::optional<NodeId> devices =
                document.find(document.root(), "devices");
            if (!devices || document.kind(*devices) != NodeKind::SEQUENCE) {
                continue;
            }
            for (const NodeId item : document.items(*devices)) {
                if (document.kind(item) != NodeKind::MAP) {
                    continue;
                }
                const std::optional<NodeId> name = document.find(item, "name");
                const std::optional<NodeId> used =
                    document.find(item, "template");
                if (!name || !used ||
                    document.kind(*used) != NodeKind::SCALAR) {
                    continue;
                }
                // A copy: `location()` returns a temporary (S3 of the
                // review of #174).
                const Location place = document.location(*name);
                templates_.emplace(
                    std::tuple{std::string_view(checked.source->path),
                               place.line, place.column},
                    document.text(*used));
            }
        }
    }

    // --- Device rules ------------------------------------------------------

    // The points of one health rule, as `resolve_rule` finds them.
    struct RuleScope {
        // `applies_to: all`.
        bool all = false;
        // Otherwise the places in `names_` of the points it names, each
        // once.
        std::vector<std::size_t> points;
    };

    // CF-612: a health point is in the poll group of every read point it
    // applies to; one error per rule, at the first such point by name.
    // CF-617: at most MAX_HEALTH_RULES_PER_POINT rules apply to one point;
    // once per device, at the rule that is one too many for a point, the
    // first such point by name (1.3, 4.9; D-204). A rule applies to the
    // points `applies_to` names, whatever their access or group: `all` to
    // every point of the device, a name to its point, a pattern to every
    // point it matches; a point named twice by one rule counts once.
    void check_health(NodeId device) {
        // Rules that name each point, and those of `all`, kept apart, so
        // that an `all` costs O(1) and not one count per point.
        std::vector<std::size_t> named(names_.size(), 0);
        std::vector<std::size_t> last_rule(names_.size(), 0);
        std::size_t all_rules = 0;
        std::size_t most_named = 0;
        bool limit_given = false;
        std::size_t number = 0;
        for (const NodeId rule : expanded_.items(device, "health")) {
            ++number;
            const std::optional<NodeId> applies_to =
                expanded_.child(rule, "applies_to");
            if (!applies_to) {
                continue;
            }
            const NodeId scope_node = *applies_to;
            const RuleScope scope =
                resolve_rule(scope_node, number, last_rule, !limit_given);
            if (scope.all) {
                ++all_rules;
            }
            for (const std::size_t index : scope.points) {
                most_named = std::max(most_named, ++named[index]);
            }
            if (!limit_given &&
                all_rules + most_named > MAX_HEALTH_RULES_PER_POINT) {
                limit_given = true;
                too_many_rules(scope_node, named, all_rules);
            }
            check_health_group(rule, scope);
        }
    }

    // CF-617 at `applies_to`, for the first point by name that more than
    // MAX_HEALTH_RULES_PER_POINT rules apply to.
    void too_many_rules(NodeId applies_to, std::span<const std::size_t> named,
                        std::size_t all_rules) {
        for (std::size_t index = 0; index < named.size(); ++index) {
            if (all_rules + named[index] > MAX_HEALTH_RULES_PER_POINT) {
                point_name_ = names_[index];
                error(applies_to, CF_HEALTH_RULES_PER_POINT,
                      "point " + quote_text(names_[index]) + ": more than " +
                          std::to_string(MAX_HEALTH_RULES_PER_POINT) +
                          " health rules apply to it");
                point_name_ = {};
                return;
            }
        }
    }

    // CF-612 for health rule `rule` of `scope`.
    void check_health_group(NodeId rule, const RuleScope& scope) {
        const std::optional<NodeId> health = expanded_.scalar(rule, "point");
        if (!health) {
            return;
        }
        const auto found = points_.find(text(*health));
        if (found == points_.end()) {
            return;  // CF-310 of the references (D-116)
        }
        const std::optional<std::string_view> offender =
            first_unserved(scope, found->second);
        if (!offender) {
            return;
        }
        const std::string_view group = points_.find(*offender)->second.group;
        point_name_ = *offender;
        error(*health, CF_COMPANION_GROUP,
              "point " + quote_text(*offender) + ": " +
                  quote_text(text(*health)) + " must be in poll group " +
                  quote_text(group));
        point_name_ = {};
    }

    // The first read point by name of `scope` that `health` does not serve:
    // `health` is not read, or is in another group. `all` is O(1).
    [[nodiscard]] std::optional<std::string_view> first_unserved(
        const RuleScope& scope, const Point& health) const {
        const auto serves = [&health](const Point& point) {
            return !point.read || (health.read && point.group == health.group);
        };
        if (scope.all) {
            if (first_read_.empty()) {
                return std::nullopt;
            }
            // The first read point, or else the first in another group.
            if (!serves(points_.find(first_read_)->second)) {
                return first_read_;
            }
            if (first_other_group_.empty()) {
                return std::nullopt;
            }
            return first_other_group_;
        }
        std::optional<std::size_t> first;
        for (const std::size_t index : scope.points) {
            if ((!first || index < *first) &&
                !serves(points_.find(names_[index])->second)) {
                first = index;
            }
        }
        if (!first) {
            return std::nullopt;
        }
        return names_[*first];
    }

    // The points `applies_to` of rule `number` names (4.9: `all`, or listed
    // names and patterns), each once: `last_rule` holds, for each point,
    // the number of the last rule that took it. A name is one look-up. A
    // pattern is matched once per device (`matched_`), against the points
    // with its literal prefix (`match_sorted_names`); the patterns of a run
    // do at most `max_pattern_work_` of matching work in all, counted as
    // D-117 counts it, and the pattern the budget runs out in, and those
    // after it, are not matched: CF-113 refuses the tree (D-120). A pattern
    // given twice in one rule is taken once, none is matched once the rule
    // has every point, and none once the device has a CF-617, which refuses
    // the tree anyway (D-204).
    [[nodiscard]] RuleScope resolve_rule(NodeId applies_to, std::size_t number,
                                         std::vector<std::size_t>& last_rule,
                                         bool match_patterns) {
        RuleScope scope;
        if (expanded_.document().kind(applies_to) == NodeKind::SCALAR) {
            scope.all = text(applies_to) == "all";
            return scope;
        }
        const auto take = [&](std::size_t index) {
            if (last_rule[index] != number) {
                last_rule[index] = number;
                scope.points.push_back(index);
            }
        };
        std::set<std::string_view> patterns;
        for (const NodeId entry : expanded_.document().items(applies_to)) {
            if (expanded_.document().kind(entry) != NodeKind::SCALAR) {
                continue;
            }
            const std::string_view listed = text(entry);
            if (!is_name_pattern(listed)) {
                const auto point = points_.find(listed);
                if (point != points_.end()) {
                    take(point->second.index);
                }
                continue;
            }
            if (!match_patterns || over_budget_ ||
                scope.points.size() == names_.size() ||
                !patterns.insert(listed).second) {
                continue;  // refused already, or nothing left to add
            }
            const std::vector<std::size_t>* matched = match(listed);
            if (matched == nullptr) {
                // A budget that runs out is CF-113, once, at the first
                // pattern not matched (the lead's ruling on the review of
                // #179; contract 1.3).
                over_budget_ = true;
                error(entry, CF_SIZE_LIMIT,
                      "the pattern matching of health rules exceeds its "
                      "limit of " +
                          std::to_string(max_pattern_work_) + " units",
                      "health");
                continue;
            }
            for (const std::size_t index : *matched) {
                take(index);
            }
        }
        return scope;
    }

    // The points `pattern` matches, matched once per device; null when the
    // budget runs out first.
    [[nodiscard]] const std::vector<std::size_t>* match(
        std::string_view pattern) {
        const auto known = matched_.find(pattern);
        if (known != matched_.end()) {
            return &known->second;
        }
        std::optional<std::vector<std::size_t>> found = match_sorted_names(
            pattern, names_, pattern_work_, max_pattern_work_);
        if (!found) {
            return nullptr;
        }
        return &matched_.emplace(pattern, *std::move(found)).first->second;
    }

    // CF-616: an identity check on a point reads it.
    void check_identity(NodeId device) {
        std::size_t number = 0;
        for (const NodeId check : expanded_.items(device, "identify")) {
            ++number;
            const std::optional<NodeId> point =
                expanded_.scalar(check, "point");
            if (!point) {
                continue;
            }
            const auto found = points_.find(text(*point));
            if (found != points_.end() && !found->second.read) {
                error(*point, CF_IDENTITY_NOT_READ,
                      "identity check " + std::to_string(number) + " of " +
                          quote_text(device_) + ": point " +
                          quote_text(text(*point)) + " is not read",
                      "identify");
            }
        }
    }

    // The work of matching health rules' patterns in one run, as for
    // run-time patterns (D-117): RUN_TIME_NAME_WORK per point name compared
    // and one per step of the matcher (D-120).
    std::uint64_t max_pattern_work_;
    const ExpandedTree* tree_;
    // The files of the tree, which outlive the check.
    std::span<const CheckedFile> files_;
    // The `template` of each instance, by its channel file and the line and
    // column of its `name` key: views into the files.
    std::map<std::tuple<std::string_view, std::uint32_t, std::uint32_t>,
             std::string_view>
        templates_;
    Reader expanded_;
    Reporter reporter_;
    // Of the channel being checked: views into the expanded tree; the keys
    // of `periods_` are the channel's group names, or the constants of
    // DEFAULT_PERIODS_MS.
    std::string_view protocol_;
    std::map<std::string_view, std::uint64_t, std::less<>> periods_;
    // Of the device being checked: views into the expanded tree.
    std::string_view device_;
    std::string_view point_name_;
    std::map<std::string_view, Point, std::less<>> points_;
    // The names of `points_`, in order: a point's `index` is its place.
    std::vector<std::string_view> names_;
    // The points each pattern of the device's health rules matches, as
    // places in `names_` (D-204).
    std::map<std::string_view, std::vector<std::size_t>, std::less<>> matched_;
    // The first read point by name, and the first read point after it in
    // another poll group than its own; empty if none.
    std::string_view first_read_;
    std::string_view first_other_group_;
    // Of the whole run.
    std::uint64_t pattern_work_ = 0;
    bool over_budget_ = false;
    std::size_t points_checked_ = 0;
};

}  // namespace

void check_point_rules(const ExpandedTree& tree,
                       std::span<const CheckedFile> files,
                       Diagnostics& diagnostics, std::uint64_t pattern_work,
                       std::size_t* points_checked) {
    Checker checker(tree, files, diagnostics, pattern_work);
    checker.run();
    if (points_checked != nullptr) {
        *points_checked = checker.points_checked();
    }
}

}  // namespace scada::conf
