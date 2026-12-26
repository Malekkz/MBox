// Retained values, logging and alarms of the tags (configuration schemas
// contract 5.2, 6 and 8; decision D-119, slice 7c of #100; CW-805, decision
// D-123, slice 7d-3).

#include "tag_rules.h"

#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"
#include "scada/conf/read.h"
#include "scada/conf/references.h"
#include "scada/conf/scalar.h"
#include "scada/conf/tree.h"
#include "scada/conf/types.h"
#include "tag_names.h"
#include "tree_reader.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {

namespace {

using detail::Reader;
using detail::Reporter;

constexpr std::uint16_t CF_PERCENTAGE_WITHOUT_RANGE = 505;
constexpr std::uint16_t CF_RANGE = 204;
constexpr std::uint16_t CF_NEEDS_RETAIN = 506;
constexpr std::uint16_t CF_STRING_RETAINED = 507;
constexpr std::uint16_t CF_AGE_NOT_ALLOWED = 508;
constexpr std::uint16_t CF_RETAIN_NOW_NOT_ALLOWED = 509;
constexpr std::uint16_t CW_AGE_NO_EFFECT = 510;
constexpr std::uint16_t CW_AGE_UNSYNCED = 511;
// The least `retain_max_age` (#89, the owner's decision): five times the
// 60 s alive period of tag database contract 1.2, so that an owner that
// restarts within its alive period does not restore its values BAD (D-127).
constexpr std::uint64_t MIN_RETAIN_AGE_MS = 5ULL * 60'000;
constexpr std::uint16_t CF_BAD_TIER = 801;
constexpr std::uint16_t CF_LOGGING_INCOMPLETE = 802;
constexpr std::uint16_t CF_STRING_LOGGING = 803;
constexpr std::uint16_t CW_RETENTION_CLASSES = 804;
constexpr std::uint16_t CW_INTERVAL_FINER = 805;

// 6: more retention classes than this is CW-804.
constexpr std::size_t MAX_RETENTION_CLASSES = 32;
constexpr std::uint16_t CF_GIVEN_TWICE = 811;
constexpr std::uint16_t CF_ALARM_ID_TWICE = 812;
constexpr std::uint16_t CF_LIMIT_ORDER = 813;
constexpr std::uint16_t CF_STRING_ALARM = 814;
constexpr std::uint16_t CF_BOOL_LIMIT_ALARM = 815;

// 8: the six types that take a `limit`, none of which means anything on a
// BOOL tag (CF-815; c35.27 of #591, D-377).
constexpr std::array<std::string_view, 6> LIMIT_TYPES = {
    "high_high", "high", "low", "low_low", "deviation", "rate_of_change"};

// 8: the keys of an alarms file that one file of the tree may give.
constexpr std::array<std::string_view, 3> ALARM_LISTS = {
    "priorities", "max_shelve", "classes"};

// A period and its text, as written or the contract's: how often a tag is
// refreshed (CW-805).
struct Period {
    std::uint64_t ms = 0;
    std::string_view text;
};

// 4.6: the poll groups of a channel that gives none.
constexpr std::array<std::pair<std::string_view, Period>, 3> DEFAULT_GROUPS = {
    {{"fast", {.ms = 200, .text = "200ms"}},
     {"normal", {.ms = 1000, .text = "1s"}},
     {"slow", {.ms = 10000, .text = "10s"}}}};

// 9.1: the tasks of a tree without control/tasks.yaml.
constexpr std::array<std::pair<std::string_view, Period>, 3> DEFAULT_TASKS = {
    {{"fast", {.ms = 10, .text = "10ms"}},
     {"normal", {.ms = 100, .text = "100ms"}},
     {"slow", {.ms = 1000, .text = "1s"}}}};

// 4.7, 5.1: the poll group of a point, and the task of a virtual tag, that
// give none.
constexpr std::string_view DEFAULT_GROUP = "normal";
constexpr std::string_view DEFAULT_TASK = "normal";

bool is_limit_type(std::string_view type) {
    return std::ranges::find(LIMIT_TYPES, type) != LIMIT_TYPES.end();
}

// Where a node is read: its document and the types stage 3 gave it.
struct Source {
    // Into the Checker's `expanded_` or `readers_`, which outlive it.
    const Reader* reader = nullptr;
    const ScalarTypes* types = nullptr;
    bool expanded = false;
    // A point of the expanded tree: the point and its device, for the
    // template note and the grouping of D-114. `device` is a view into the
    // expanded tree's Document.
    NodeId point = 0;
    std::string_view device;
};

// A tag a user wrote: a point, a bit, or a tag of a tag file.
struct Site {
    Source source;
    std::string name;
    NodeId name_node = 0;  // where an error that has no key of its own goes
    NodeId keys = 0;       // its map
    bool tag_file = false;
    // How often its value is refreshed: its poll group's or its task's
    // period; none (0) when that is not known (CW-805).
    Period refresh;
};

// An alarm on a tag (not an expression alarm).
struct AlarmRef {
    Source source;
    std::string tag;
    NodeId alarm = 0;
};

// One logging policy of logging.yaml: its settings.
struct Policy {
    // Into the Checker's `readers_`.
    const Reader* reader = nullptr;
    const ScalarTypes* types = nullptr;
    NodeId settings = 0;
};

class Checker {
public:
    Checker(const TagNames& tags, const ExpandedTree& tree,
            std::span<const CheckedFile> files, Diagnostics& diagnostics)
        : tags_(&tags),
          tree_(&tree),
          files_(files),
          expanded_(tree.document),
          reporter_(tree, diagnostics) {}

    // A Source points into `expanded_`: not copied, not moved.
    Checker(const Checker&) = delete;
    Checker& operator=(const Checker&) = delete;
    Checker(Checker&&) = delete;
    Checker& operator=(Checker&&) = delete;
    ~Checker() = default;

    void run() {
        readers_.reserve(files_.size());
        for (const CheckedFile& file : files_) {
            readers_.emplace_back(*file.document);
        }
        for (std::size_t i = 0; i < files_.size(); ++i) {
            if (files_[i].source->path_class.type == FileType::SYSTEM) {
                read_system(i);
            } else if (files_[i].source->path_class.type == FileType::LOGGING) {
                read_logging(i);
            } else if (files_[i].source->path_class.type == FileType::TASKS) {
                read_tasks(i);
            }
        }
        if (!tasks_file_) {
            tasks_.insert(DEFAULT_TASKS.begin(), DEFAULT_TASKS.end());
        }
        walk_tree();
        for (std::size_t i = 0; i < files_.size(); ++i) {
            switch (files_[i].source->path_class.type) {
                case FileType::TAGS:
                    walk_tag_file(i);
                    break;
                case FileType::ALARMS:
                    walk_alarms_file(i);
                    break;
                default:
                    break;
            }
        }
        check_alarms();
        warn_classes();
        reporter_.flush();
    }

private:
    // --- Placing errors --------------------------------------------------

    void error(const Source& source, NodeId node, std::uint16_t code,
               std::string message) {
        if (source.expanded) {
            reporter_.error(source.reader->document(), node, code,
                            std::move(message), detail(source), source.device);
            return;
        }
        reporter_.error(source.reader->document(), node, code,
                        std::move(message));
    }

    void warning(const Source& source, NodeId node, std::uint16_t code,
                 std::string message) {
        reporter_.warning(source.reader->document(), node, code,
                          std::move(message),
                          source.expanded ? detail(source) : std::string());
    }

    [[nodiscard]] std::string detail(const Source& source) const {
        return "point " + std::string(expanded_.text_of(source.point, "name"));
    }

    // The value type of the tag `name`, empty when the tags are not whole
    // or it has none yet.
    [[nodiscard]] std::string_view value_type(std::string_view name) const {
        if (!tags_->complete()) {
            return {};
        }
        const std::optional<TagInfo> info = tags_->find(name);
        return info ? info->value_type : std::string_view();
    }

    // --- logging.yaml ----------------------------------------------------

    void read_logging(std::size_t index) {
        const Reader& reader = readers_[index];
        const NodeId root = reader.document().root();
        check_tiers(reader, root);
        for (const Entry& entry : reader.entries(root, "policies")) {
            policies_.try_emplace(reader.document().text(entry.key),
                                  Policy{.reader = &reader,
                                         .types = files_[index].types,
                                         .settings = entry.value});
        }
        if (const std::optional<NodeId> name =
                reader.scalar(root, "default_policy")) {
            default_policy_ = reader.document().text(*name);
        }
    }

    // --- system.yaml -----------------------------------------------------

    // Whether the unit has no time source (`time.sync.mode: none`, 3);
    // the mode defaults to `ntp`.
    void read_system(std::size_t index) {
        const Reader& reader = readers_[index];
        const std::optional<NodeId> time =
            reader.child(reader.document().root(), "time");
        const std::optional<NodeId> sync =
            time ? reader.child(*time, "sync") : std::nullopt;
        unsynced_ = sync && reader.text_of(*sync, "mode") == "none";
    }

    // --- control/tasks.yaml ----------------------------------------------

    // The periods of the tasks; the file replaces the default tasks (9.1).
    // A period the schema refused gives none.
    void read_tasks(std::size_t index) {
        tasks_file_ = true;
        const Reader& reader = readers_[index];
        for (const Entry& task :
             reader.entries(reader.document().root(), "tasks")) {
            const std::optional<NodeId> period =
                reader.scalar(task.value, "period");
            if (!period) {
                continue;
            }
            const std::optional<std::uint64_t> period_ms =
                parse_duration_ms(reader.document().text(*period));
            if (period_ms) {
                tasks_.try_emplace(
                    reader.document().text(task.key),
                    Period{.ms = *period_ms,
                           .text = reader.document().text(*period)});
            }
        }
    }

    // CF-801: each interval longer than the one before and a whole
    // multiple of it. An interval the schema refused is skipped.
    void check_tiers(const Reader& reader, NodeId root) {
        const Source source{.reader = &reader,
                            .types = nullptr,
                            .expanded = false,
                            .point = 0,
                            .device = {}};
        // The tier before: its interval, 0 for none or one refused.
        std::uint64_t before_ms = 0;
        std::string_view before_name;
        for (const NodeId tier : reader.items(root, "aggregate_tiers")) {
            const std::optional<NodeId> interval =
                reader.scalar(tier, "interval");
            const std::uint64_t interval_ms =
                interval ? parse_duration_ms(reader.document().text(*interval))
                               .value_or(0)
                         : 0;
            const std::string_view name = reader.text_of(tier, "name");
            if (interval && interval_ms != 0 && before_ms != 0) {
                const std::string head =
                    "aggregate tier " + quote_text(name) + ": ";
                if (interval_ms <= before_ms) {
                    error(source, *interval, CF_BAD_TIER,
                          head + "its interval must be longer than that of " +
                              quote_text(before_name));
                } else if (interval_ms % before_ms != 0) {
                    error(source, *interval, CF_BAD_TIER,
                          head +
                              "its interval must be a whole multiple of "
                              "that of " +
                              quote_text(before_name));
                }
            }
            before_ms = interval_ms;
            before_name = name;
        }
    }

    // --- The tags --------------------------------------------------------

    void walk_tree() {
        const NodeId root = expanded_.document().root();
        // The names of the devices met: a device given twice (CF-303) is
        // checked once, also past CF-1001, where the tags do not record
        // every device (S2 of the review of #172).
        std::set<std::string_view> devices;
        for (const NodeId channel : expanded_.items(root, "channels")) {
            read_groups(channel);
            for (const NodeId device : expanded_.items(channel, "devices")) {
                const std::optional<NodeId> name =
                    expanded_.scalar(device, "name");
                if (!name ||
                    !devices.insert(expanded_.document().text(*name)).second) {
                    continue;
                }
                const std::string_view device_name =
                    expanded_.document().text(*name);
                for (const NodeId point : expanded_.items(device, "points")) {
                    walk_point(device_name, point);
                }
            }
        }
    }

    // The poll groups of `channel` and their periods (4.6): its own replace
    // the defaults (D-116). An `io` channel has none: its lines are read
    // every scan cycle (the lead's interim ruling, D-125), so its points
    // have no refresh for CW-805.
    void read_groups(NodeId channel) {
        groups_.clear();
        if (expanded_.text_of(channel, "protocol") == "io") {
            return;
        }
        const std::optional<NodeId> keys = expanded_.child(channel, "channel");
        if (!keys || !expanded_.child(*keys, "poll_groups")) {
            groups_.insert(DEFAULT_GROUPS.begin(), DEFAULT_GROUPS.end());
            return;
        }
        for (const Entry& group : expanded_.entries(*keys, "poll_groups")) {
            const std::optional<NodeId> period =
                expanded_.scalar(group.value, "period");
            if (!period) {
                continue;
            }
            const std::optional<std::uint64_t> period_ms =
                parse_duration_ms(expanded_.document().text(*period));
            if (period_ms) {
                groups_.try_emplace(
                    expanded_.document().text(group.key),
                    Period{.ms = *period_ms,
                           .text = expanded_.document().text(*period)});
            }
        }
    }

    [[nodiscard]] std::string_view text_of_node(NodeId node) const {
        return expanded_.document().text(node);
    }

    // The period of `name` in `periods`, none for a name that has none.
    [[nodiscard]] static Period period_of(
        const std::map<std::string_view, Period, std::less<>>& periods,
        std::string_view name) {
        const auto found = periods.find(name);
        return found == periods.end() ? Period{} : found->second;
    }

    void walk_point(std::string_view device, NodeId point) {
        const std::optional<NodeId> name = expanded_.scalar(point, "name");
        if (!name) {
            return;
        }
        const Source source{.reader = &expanded_,
                            .types = &tree_->types,
                            .expanded = true,
                            .point = point,
                            .device = device};
        // A `wo` point is not read, so not refreshed (4.7; CF-614 for its
        // logging).
        Period refresh;
        if (expanded_.text_of(point, "access") != "wo") {
            const std::string_view group =
                expanded_.text_of(point, "poll_group");
            refresh = period_of(groups_, group.empty() ? DEFAULT_GROUP : group);
        }
        const auto tag_of = [device](std::string_view own) {
            std::string tag(device);
            tag += '.';
            tag += own;
            return tag;
        };
        if (expanded_.text_of(point, "tag") != "false") {
            check_site(Site{.source = source,
                            .name = tag_of(expanded_.document().text(*name)),
                            .name_node = *name,
                            .keys = point,
                            .tag_file = false,
                            .refresh = refresh});
        } else {
            // No tag of its own (D-116): only alarms that name a tag.
            collect_alarms(source, point, {});
        }
        for (const Entry& entry : expanded_.entries(point, "bits")) {
            // A bit given by its name only has no key of its own: its
            // logging is the default policy's, which gives no error here (M1
            // of the review of #172) but may give CW-805 (item 2 of the
            // review of #184). The name is its own map, with no keys.
            if (expanded_.document().kind(entry.value) == NodeKind::SCALAR) {
                check_site(Site{.source = source,
                                .name = tag_of(text_of_node(entry.value)),
                                .name_node = entry.value,
                                .keys = entry.value,
                                .tag_file = false,
                                .refresh = refresh});
                continue;
            }
            if (expanded_.document().kind(entry.value) != NodeKind::MAP) {
                continue;
            }
            const std::optional<NodeId> bit =
                expanded_.scalar(entry.value, "name");
            if (!bit) {
                continue;
            }
            check_site(Site{.source = source,
                            .name = tag_of(expanded_.document().text(*bit)),
                            .name_node = *bit,
                            .keys = entry.value,
                            .tag_file = false,
                            .refresh = refresh});
        }
    }

    // A virtual tag is computed in every cycle of its task, by default
    // `normal`; an internal tag that names its task is written by that
    // task's programs (5.1). Another tag, and an internal tag that names no
    // task, has no period these rules know.
    [[nodiscard]] Period task_refresh(const Reader& reader, NodeId tag) const {
        const std::string_view type = reader.text_of(tag, "type");
        const std::string_view task = reader.text_of(tag, "task");
        if (type == "virtual") {
            return period_of(tasks_, task.empty() ? DEFAULT_TASK : task);
        }
        if (type == "internal" && !task.empty()) {
            return period_of(tasks_, task);
        }
        return {};
    }

    void walk_tag_file(std::size_t index) {
        const Reader& reader = readers_[index];
        const Source source{.reader = &reader,
                            .types = files_[index].types,
                            .expanded = false,
                            .point = 0,
                            .device = {}};
        for (const NodeId tag :
             reader.items(reader.document().root(), "tags")) {
            const std::optional<NodeId> name = reader.scalar(tag, "name");
            if (!name) {
                continue;
            }
            check_site(Site{.source = source,
                            .name = std::string(reader.document().text(*name)),
                            .name_node = *name,
                            .keys = tag,
                            .tag_file = true,
                            .refresh = task_refresh(reader, tag)});
        }
    }

    // False for a definition of a name that is not the one the tags hold:
    // the second of two is CF-302 (D-116), and is not checked against the
    // first's type (S1 of the review of #172).
    [[nodiscard]] bool defines(const Site& site) const {
        if (!tags_->complete()) {
            return true;
        }
        const std::optional<TagInfo> info = tags_->find(site.name);
        return !info || (info->document == &site.source.reader->document() &&
                         info->node == site.name_node);
    }

    void check_site(const Site& site) {
        if (!defines(site)) {
            return;
        }
        const Reader& reader = *site.source.reader;
        if (reader.child(site.keys, "range")) {
            ranged_.insert(site.name);
        }
        const std::string_view type = value_type(site.name);
        check_retain(site, type);
        check_logging(site, type);
        collect_alarms(site.source, site.keys, site.name);
    }

    // --- Retained values (5.2) -------------------------------------------

    void check_retain(const Site& site, std::string_view type) {
        const Reader& reader = *site.source.reader;
        const std::optional<NodeId> retain_node =
            reader.scalar(site.keys, "retain");
        // A manual tag is retained unless it says otherwise, or is a STRING
        // tag, which cannot be (c35.25 of #591, D-377).
        const bool retain =
            retain_node ? reader.document().text(*retain_node) == "true"
                        : site.tag_file &&
                              reader.text_of(site.keys, "type") == "manual" &&
                              type != "string";
        if (const std::optional<NodeId> now =
                reader.scalar(site.keys, "retain_now")) {
            if (reader.text_of(site.keys, "type") == "virtual") {
                error(site.source, *now, CF_RETAIN_NOW_NOT_ALLOWED,
                      "retain_now is allowed on internal and manual tags only");
            } else if (reader.document().text(*now) == "true" && !retain) {
                error(site.source, *now, CF_NEEDS_RETAIN,
                      "retain_now needs retain: true");
            }
        }
        if (const std::optional<NodeId> age =
                reader.scalar(site.keys, "retain_max_age")) {
            if (!retain) {
                error(site.source, *age, CF_NEEDS_RETAIN,
                      "retain_max_age needs retain: true");
            }
            if (reader.text_of(site.keys, "kind") == "counter") {
                error(site.source, *age, CF_AGE_NOT_ALLOWED,
                      "retain_max_age is not allowed on counter tags");
            }
            const std::optional<std::uint64_t> bound =
                parse_duration_ms(reader.document().text(*age));
            if (bound && *bound < MIN_RETAIN_AGE_MS) {
                error(site.source, *age, CF_RANGE,
                      "retain_max_age must be between 5m and 3650d");
            }
            warning(site.source, *age, CW_AGE_NO_EFFECT,
                    "retain_max_age has no effect until the service that "
                    "owns the tag supports it");
            // CW-511 (5.2; #136 c58.3, D-378): without a time source the
            // age of a value from another boot is unknown, so the bound
            // restores it BAD after every reboot or power cut. A restart
            // within one boot is aged by CLOCK_BOOTTIME (TD 3, 12). Beside
            // CW-510, on every key, as CW-510 is.
            if (unsynced_) {
                warning(site.source, *age, CW_AGE_UNSYNCED,
                        "retain_max_age restores the value BAD after every "
                        "reboot or power cut: time.sync.mode is none");
            }
        }
        // Only `retain: true` retains a STRING tag, so the error is there.
        if (retain && type == "string" && retain_node) {
            error(site.source, *retain_node, CF_STRING_RETAINED,
                  "string tags cannot be retained");
        }
    }

    // --- Logging (6) -----------------------------------------------------

    // The settings a tag is logged with, as far as these rules read them.
    struct Logged {
        // Views into the tag's Document or logging.yaml's.
        std::string_view mode;
        const Reader* deadband_reader = nullptr;
        const ScalarTypes* deadband_types = nullptr;
        NodeId deadband = 0;
        const Reader* interval_reader = nullptr;
        NodeId interval = 0;
        // The retention class (6): `raw_retention` and `tiers`, each from
        // the tag's map or its policy.
        const Reader* raw_reader = nullptr;
        NodeId raw_retention = 0;
        const Reader* tiers_reader = nullptr;
        NodeId tiers = 0;
    };

    // Takes the mode and deadband of `policy`; false for a name that is no
    // policy (CF-310 of the references).
    bool take_policy(std::string_view policy, Logged& logged) const {
        const auto found = policies_.find(policy);
        if (found == policies_.end()) {
            return false;
        }
        const Policy& given = found->second;
        logged.mode = given.reader->text_of(given.settings, "mode");
        if (const std::optional<NodeId> deadband =
                given.reader->scalar(given.settings, "deadband")) {
            logged.deadband_reader = given.reader;
            logged.deadband_types = given.types;
            logged.deadband = *deadband;
        }
        if (const std::optional<NodeId> interval =
                given.reader->scalar(given.settings, "interval")) {
            logged.interval_reader = given.reader;
            logged.interval = *interval;
        }
        take_retention(*given.reader, given.settings, logged);
        return true;
    }

    // The retention keys of the settings at `settings`, over those taken.
    static void take_retention(const Reader& reader, NodeId settings,
                               Logged& logged) {
        if (const std::optional<NodeId> raw =
                reader.scalar(settings, "raw_retention")) {
            logged.raw_reader = &reader;
            logged.raw_retention = *raw;
        }
        if (const std::optional<NodeId> tiers =
                reader.child(settings, "tiers")) {
            logged.tiers_reader = &reader;
            logged.tiers = *tiers;
        }
    }

    // The settings `site` is logged with, from its `logging` or the default
    // policy; false when it is not logged, or names no policy.
    bool resolve_logging(const Site& site, std::optional<NodeId> logging,
                         Logged& logged) {
        const Reader& reader = *site.source.reader;
        if (!logging) {
            return !default_policy_.empty() &&
                   take_policy(default_policy_, logged);
        }
        if (reader.document().kind(*logging) == NodeKind::SCALAR) {
            const std::string_view policy = reader.document().text(*logging);
            return policy != "none" && take_policy(policy, logged);
        }
        if (reader.document().kind(*logging) != NodeKind::MAP) {
            return false;
        }
        if (const std::optional<NodeId> policy =
                reader.scalar(*logging, "policy")) {
            if (!take_policy(reader.document().text(*policy), logged)) {
                return false;
            }
        } else {
            for (const std::string_view key : {"mode", "raw_retention"}) {
                if (!reader.child(*logging, key)) {
                    error(site.source, *logging, CF_LOGGING_INCOMPLETE,
                          "logging of " + quote_text(site.name) + " needs " +
                              std::string(key));
                }
            }
        }
        if (const std::optional<NodeId> mode =
                reader.scalar(*logging, "mode")) {
            logged.mode = reader.document().text(*mode);
        }
        if (const std::optional<NodeId> deadband =
                reader.scalar(*logging, "deadband")) {
            logged.deadband_reader = &reader;
            logged.deadband_types = site.source.types;
            logged.deadband = *deadband;
        }
        if (const std::optional<NodeId> interval =
                reader.scalar(*logging, "interval")) {
            logged.interval_reader = &reader;
            logged.interval = *interval;
        }
        take_retention(reader, *logging, logged);
        return true;
    }

    void check_logging(const Site& site, std::string_view type) {
        const Reader& reader = *site.source.reader;
        const std::optional<NodeId> logging =
            reader.child(site.keys, "logging");
        Logged logged;
        if (!resolve_logging(site, logging, logged)) {
            return;
        }
        const NodeId place = logging ? *logging : site.name_node;
        // `default_policy` logs a STRING tag on change, whatever its mode;
        // the rest of its settings stand, `interval` as the least time
        // between two samples (c35.26 of #591, D-377).
        if (!logging && type == "string") {
            logged.mode = "on_change";
        }
        if (type == "string" && !logged.mode.empty() &&
            logged.mode != "on_change") {
            error(site.source, place, CF_STRING_LOGGING,
                  "string tag " + quote_text(site.name) +
                      " can be logged on change only");
        }
        // Only a percentage written in the tag's own `logging` map: one
        // from a policy, named or `default_policy`, gives none (the lead's
        // ruling M1 of the review of #172; on #136).
        if (logged.deadband_reader == &reader &&
            logged.deadband_types->of(logged.deadband) ==
                ScalarType::PERCENTAGE &&
            !has_range(site)) {
            error(site.source, logged.deadband, CF_PERCENTAGE_WITHOUT_RANGE,
                  quote_text(site.name) + ": a percentage needs range");
        }
        check_interval(site, logged, place);
        count_class(site, logged, place);
    }

    // CW-804 (6): one retention class per distinct pair of raw retention
    // and tiers, the tiers compared as a set of (tier, retention) pairs,
    // durations by value. The warning is at the first tag of the 33rd class.
    void count_class(const Site& site, const Logged& logged, NodeId place) {
        if (logged.raw_reader == nullptr) {
            return;  // CF-802 already
        }
        const std::optional<std::uint64_t> raw = parse_duration_ms(
            logged.raw_reader->document().text(logged.raw_retention));
        if (!raw) {
            return;
        }
        std::set<std::pair<std::string_view, std::uint64_t>> tiers;
        if (logged.tiers_reader != nullptr &&
            logged.tiers_reader->document().kind(logged.tiers) ==
                NodeKind::MAP) {
            const Document& document = logged.tiers_reader->document();
            for (const Entry& tier : document.entries(logged.tiers)) {
                if (document.text(tier.key) == "replace") {
                    continue;
                }
                tiers.emplace(
                    document.text(tier.key),
                    parse_duration_ms(document.text(tier.value)).value_or(0));
            }
        }
        if (classes_.emplace(*raw, std::move(tiers)).second &&
            classes_.size() == MAX_RETENTION_CLASSES + 1) {
            past_classes_ = Site{.source = site.source,
                                 .name = site.name,
                                 .name_node = place,
                                 .keys = site.keys,
                                 .tag_file = site.tag_file,
                                 .refresh = {}};
        }
    }

    void warn_classes() {
        if (past_classes_) {
            warning(past_classes_->source, past_classes_->name_node,
                    CW_RETENTION_CLASSES,
                    std::to_string(classes_.size()) +
                        " retention classes; more than 32 increases the "
                        "number of open files");
        }
    }

    // CW-805 (6): an interval finer than the tag's refresh samples one
    // value again and again. The warning is at the tag's own `interval`,
    // else at its `logging` or its name: a policy's interval is the tag's
    // choice of policy.
    void check_interval(const Site& site, const Logged& logged, NodeId place) {
        if (logged.interval_reader == nullptr || site.refresh.ms == 0) {
            return;
        }
        const std::string_view interval =
            logged.interval_reader->document().text(logged.interval);
        const std::optional<std::uint64_t> interval_ms =
            parse_duration_ms(interval);
        if (!interval_ms || *interval_ms >= site.refresh.ms) {
            return;
        }
        warning(site.source,
                logged.interval_reader == site.source.reader ? logged.interval
                                                             : place,
                CW_INTERVAL_FINER,
                quote_text(site.name) + ": interval " + std::string(interval) +
                    " is finer than the tag's refresh " +
                    std::string(site.refresh.text));
    }

    [[nodiscard]] static bool has_range(const Site& site) {
        return site.source.reader->child(site.keys, "range").has_value();
    }

    // --- Alarms (8) ------------------------------------------------------

    // The alarms listed at `keys`, on their `tag`, else on `owner`.
    void collect_alarms(const Source& source, NodeId keys,
                        std::string_view owner) {
        const Reader& reader = *source.reader;
        for (const NodeId alarm : reader.items(keys, "alarms")) {
            if (reader.text_of(alarm, "type") == "expression") {
                continue;
            }
            std::string_view tag = reader.text_of(alarm, "tag");
            if (tag.empty()) {
                tag = owner;
            }
            if (!tag.empty()) {
                alarms_.push_back(AlarmRef{
                    .source = source, .tag = std::string(tag), .alarm = alarm});
            }
        }
    }

    // CF-811 for the lists given again; the alarms of the file.
    void walk_alarms_file(std::size_t index) {
        const Reader& reader = readers_[index];
        const NodeId root = reader.document().root();
        const Source source{.reader = &reader,
                            .types = files_[index].types,
                            .expanded = false,
                            .point = 0,
                            .device = {}};
        const std::string_view path = files_[index].source->path;
        for (std::size_t key = 0; key < ALARM_LISTS.size(); ++key) {
            const std::optional<NodeId> given =
                reader.child(root, ALARM_LISTS.at(key));
            if (!given) {
                continue;
            }
            if (list_files_.at(key).empty()) {
                list_files_.at(key) = path;
            } else {
                error(source, *given, CF_GIVEN_TWICE,
                      std::string(ALARM_LISTS.at(key)) + " is given in " +
                          quote_text(list_files_.at(key)) + " and " +
                          quote_text(path));
            }
        }
        collect_alarms(source, root, {});
    }

    void check_alarms() {
        // An alarm on a tag that does not exist is CF-310 of the
        // references, and nothing more.
        if (tags_->complete()) {
            std::erase_if(alarms_, [this](const AlarmRef& ref) {
                return !tags_->find(ref.tag);
            });
        }
        for (const AlarmRef& ref : alarms_) {
            check_alarm(ref);
        }
        std::vector<std::size_t> order(alarms_.size());
        std::iota(order.begin(), order.end(), 0);
        std::ranges::stable_sort(
            order, std::less<>(),
            [this](std::size_t index) -> const std::string& {
                return alarms_[index].tag;
            });
        std::size_t first = 0;
        while (first < order.size()) {
            std::size_t last = first + 1;
            while (last < order.size() &&
                   alarms_[order[last]].tag == alarms_[order[first]].tag) {
                ++last;
            }
            check_tag_alarms(std::span(order).subspan(first, last - first));
            first = last;
        }
    }

    // The rules of one alarm that read its tag: CF-505, CF-814, CF-815.
    void check_alarm(const AlarmRef& ref) {
        const Reader& reader = *ref.source.reader;
        // Past CF-1001 a tag may be one that does not exist: no CF-505 is
        // told then (S2 of the review of #172).
        if (const std::optional<NodeId> deadband =
                reader.scalar(ref.alarm, "deadband");
            deadband && tags_->complete() &&
            ref.source.types->of(*deadband) == ScalarType::PERCENTAGE &&
            !ranged_.contains(ref.tag)) {
            error(ref.source, *deadband, CF_PERCENTAGE_WITHOUT_RANGE,
                  quote_text(ref.tag) + ": a percentage needs range");
        }
        const std::string_view tag_type = value_type(ref.tag);
        const std::optional<NodeId> type = reader.scalar(ref.alarm, "type");
        if (tag_type == "string") {
            error(ref.source, ref.alarm, CF_STRING_ALARM,
                  "string tag " + quote_text(ref.tag) + " cannot have alarms");
        } else if (tag_type == "bool" && type &&
                   is_limit_type(reader.document().text(*type))) {
            error(ref.source, *type, CF_BOOL_LIMIT_ALARM,
                  "BOOL tag " + quote_text(ref.tag) + " cannot have a " +
                      std::string(reader.document().text(*type)) + " alarm");
        }
    }

    // A limit written as a number: exact when it is an integer (an int64
    // or a uint64), else its nearest binary64 (M2 of the review of #172).
    struct Number {
        bool integer = false;
        bool negative = false;
        std::uint64_t magnitude = 0;  // of an integer
        double real = 0;              // of any
    };

    // True if `lhs` is above `rhs`: exactly for two integers, as binary64
    // when either is a decimal.
    [[nodiscard]] static bool above(const Number& lhs, const Number& rhs) {
        if (!lhs.integer || !rhs.integer) {
            return lhs.real > rhs.real;
        }
        if (lhs.negative != rhs.negative) {
            return rhs.negative;
        }
        return lhs.negative ? lhs.magnitude < rhs.magnitude
                            : lhs.magnitude > rhs.magnitude;
    }

    // A numeric limit of an alarm: its value, its node and the alarm.
    struct Limit {
        Number value;
        NodeId node = 0;
        std::size_t alarm = 0;  // in `alarms_`
    };

    // The limit of `ref` when it is a number; nothing for a tag reference
    // or none.
    [[nodiscard]] static std::optional<Limit> limit_of(const AlarmRef& ref,
                                                       std::size_t alarm) {
        const std::optional<NodeId> limit =
            ref.source.reader->scalar(ref.alarm, "limit");
        if (!limit) {
            return std::nullopt;
        }
        const Document& document = ref.source.reader->document();
        const ScalarType type = ref.source.types->of(*limit);
        if (type != ScalarType::INTEGER && type != ScalarType::DECIMAL) {
            return std::nullopt;
        }
        const Result<double> real = to_decimal(document, *limit);
        if (!real.ok()) {
            return std::nullopt;
        }
        Number number{.integer = false,
                      .negative = false,
                      .magnitude = 0,
                      .real = real.value()};
        if (type == ScalarType::INTEGER) {
            if (const Result<std::int64_t> signed_value =
                    to_int64(document, *limit);
                signed_value.ok()) {
                const std::int64_t value = signed_value.value();
                number.integer = true;
                number.negative = value < 0;
                // The magnitude of INT64_MIN fits a uint64.
                number.magnitude =
                    value < 0
                        ? std::uint64_t{0} - static_cast<std::uint64_t>(value)
                        : static_cast<std::uint64_t>(value);
            } else if (const Result<std::uint64_t> unsigned_value =
                           to_uint64(document, *limit);
                       unsigned_value.ok()) {
                number.integer = true;
                number.magnitude = unsigned_value.value();
            }
        }
        return Limit{.value = number, .node = *limit, .alarm = alarm};
    }

    // The id of `ref`, its type by default.
    [[nodiscard]] static std::string_view id_of(const AlarmRef& ref) {
        const std::string_view given =
            ref.source.reader->text_of(ref.alarm, "id");
        return given.empty() ? ref.source.reader->text_of(ref.alarm, "type")
                             : given;
    }

    // The rules among the alarms of one tag, in the order they were
    // collected.
    void check_tag_alarms(std::span<const std::size_t> group) {
        check_ids(group);
        check_limits(group);
    }

    // CF-812 at each alarm after the first of an id.
    void check_ids(std::span<const std::size_t> group) {
        std::set<std::string_view> ids;
        for (const std::size_t index : group) {
            const AlarmRef& ref = alarms_[index];
            const std::string_view alarm_id = id_of(ref);
            if (!alarm_id.empty() && !ids.insert(alarm_id).second) {
                error(ref.source,
                      ref.source.reader->scalar(ref.alarm, "id")
                          .value_or(ref.alarm),
                      CF_ALARM_ID_TWICE,
                      "tag " + quote_text(ref.tag) +
                          " has two alarms with id " + quote_text(alarm_id));
            }
        }
    }

    // CF-813: a `high_high` limit is compared with the highest `high` one,
    // a `low` limit with the highest `low_low` one: one error per alarm
    // whatever the number of the others (D-119).
    void check_limits(std::span<const std::size_t> group) {
        std::optional<Limit> highest_high;
        std::optional<Limit> highest_low_low;
        for (const std::size_t index : group) {
            const AlarmRef& ref = alarms_[index];
            const std::string_view type =
                ref.source.reader->text_of(ref.alarm, "type");
            std::optional<Limit>* kept = nullptr;
            if (type == "high") {
                kept = &highest_high;
            } else if (type == "low_low") {
                kept = &highest_low_low;
            } else {
                continue;
            }
            const std::optional<Limit> limit = limit_of(ref, index);
            if (limit && (!*kept || above(limit->value, (*kept)->value))) {
                *kept = limit;
            }
        }
        for (const std::size_t index : group) {
            const AlarmRef& ref = alarms_[index];
            const std::string_view type =
                ref.source.reader->text_of(ref.alarm, "type");
            const std::optional<Limit>& below =
                type == "high_high" ? highest_high : highest_low_low;
            if ((type != "high_high" && type != "low") || !below) {
                continue;
            }
            const std::optional<Limit> limit = limit_of(ref, index);
            if (limit && !above(limit->value, below->value)) {
                error(ref.source, limit->node, CF_LIMIT_ORDER,
                      "tag " + quote_text(ref.tag) + ": " +
                          quote_text(id_of(ref)) + " must be above " +
                          quote_text(id_of(alarms_[below->alarm])));
            }
        }
    }

    const TagNames* tags_;
    const ExpandedTree* tree_;
    // The files of the tree, which outlive the check.
    std::span<const CheckedFile> files_;
    Reader expanded_;
    Reporter reporter_;
    std::vector<Reader> readers_;  // one per file of `files_`
    // Keyed by views into logging.yaml's Document.
    std::map<std::string_view, Policy, std::less<>> policies_;
    // A view into logging.yaml's Document; empty for none.
    std::string_view default_policy_;
    // The periods of the tasks and of the poll groups of the channel being
    // walked: views into the trees' Documents, or constants (CW-805).
    std::map<std::string_view, Period, std::less<>> tasks_;
    bool tasks_file_ = false;
    // `time.sync.mode: none` in system.yaml (CW-511).
    bool unsynced_ = false;
    std::map<std::string_view, Period, std::less<>> groups_;
    // The retention classes met (CW-804), and the first tag past 32.
    std::set<std::pair<std::uint64_t,
                       std::set<std::pair<std::string_view, std::uint64_t>>>>
        classes_;
    std::optional<Site> past_classes_;
    std::set<std::string, std::less<>> ranged_;  // the tags with `range`
    std::vector<AlarmRef> alarms_;
    // The first alarms file of each of ALARM_LISTS: views into the paths
    // of `files_`.
    std::array<std::string_view, ALARM_LISTS.size()> list_files_{};
};

}  // namespace

void check_tag_rules(const TagNames& tags, const ExpandedTree& tree,
                     std::span<const CheckedFile> files,
                     Diagnostics& diagnostics) {
    Checker checker(tags, tree, files, diagnostics);
    checker.run();
}

}  // namespace scada::conf
