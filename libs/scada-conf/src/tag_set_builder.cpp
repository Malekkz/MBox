// Stage 6, slice 101a: processes (12.2), owners and queues (12.3) and the
// tags of the tree (12.4). Decision D-161.

#include "tag_set_builder.h"

#include "output_rules.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/node.h"
#include "scada/conf/references.h"
#include "scada/conf/scalar.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tree.h"
#include "scada/tag/handle.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"
#include "scada/tag/types.h"
#include "short_names.h"
#include "tag_names.h"
#include "tree_reader.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <map>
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
using scada::tag::TagType;

constexpr std::uint16_t CF_TOO_MANY_DEVICES = 1002;
constexpr std::uint16_t CF_OWNER_RING = 1003;
constexpr std::uint16_t CF_NAME_TOO_LONG = 1004;
constexpr std::uint16_t CF_SERVICE_USER = 1005;
constexpr std::uint16_t CF_SHORT_NAME_TWICE = 1006;
constexpr std::uint16_t CF_TOO_MANY_QUEUES = 1007;
constexpr std::uint16_t CF_TOO_MANY_OWNERS = 1008;
constexpr std::uint16_t CF_TOO_MANY_COMMAND_QUEUES = 1009;
constexpr std::uint16_t CF_RETAIN_NOW_CHECK = 1010;
constexpr std::uint16_t CF_TAG_SET = 1011;
constexpr std::uint16_t CF_RESERVED_TASK = 1014;
constexpr std::uint16_t CW_UNKNOWN_PROCESS = 1017;

// 12.2: the processes always in the tag set, in the order of the table.
constexpr std::array<std::string_view, 7> ALWAYS = {
    "tagd", "control", "cmd", "alarm", "hist", "api", "audit"};
// The processes that are REALTIME in phase 2 (12.2).
constexpr std::array<std::string_view, 2> REALTIME = {"control", "io"};
constexpr std::string_view IO_PROTOCOL = "io";
constexpr std::string_view IO_SCAN_OWNER = "io.scan";
constexpr std::string_view SERVICE_PREFIX = "scada-";

// 9.1: the tasks without control/tasks.yaml; `normal`, the default task.
constexpr std::array<std::string_view, 3> DEFAULT_TASKS = {"fast", "normal",
                                                           "slow"};
constexpr std::string_view DEFAULT_TASK = "normal";
// 12.3: the task name whose queues would be those of `scada-cmd`.
constexpr std::string_view CMD = "cmd";

// Section 3: the defaults of `limits` and `data_plane`.
constexpr std::int64_t DEFAULT_MAX_DEVICES = 1000;
constexpr std::int64_t DEFAULT_MAX_CHANNELS = 300;
constexpr std::uint32_t DEFAULT_QUEUE_CAPACITY = 1024;

// 12.3: a ring of at least four times its owner's tags.
constexpr std::size_t RING_PER_TAG = 4;
constexpr std::size_t MIN_RING_PER_TAG = 2;
// Tag database contract 14: the tags of one owner, half the largest ring.
constexpr std::size_t MAX_OWNER_TAGS =
    scada::tag::MAX_CHANGE_RING_CAPACITY / MIN_RING_PER_TAG;
// Tag database contract 8.4: one wait set of 127 sources, one of which is
// not a command queue.
constexpr std::size_t MAX_COMMAND_QUEUES = 126;

// A node of a Document, where an error is placed.
struct Place {
    const Document* document = nullptr;
    NodeId node = 0;
};

// A channel of the expanded tree, in its order.
struct Channel {
    std::string_view name;
    std::string_view protocol;
    Place place;  // its `name`
    std::string owner;
    std::size_t devices = 0;
    bool has_point = false;
    std::optional<std::uint32_t> ring;  // its `change_ring_capacity`
    Place ring_place;
};

// An output of an outputs file: its target, its `task` as written, and its
// name, where stage 5 made each of its tags (`TagNames`, 12.5); `node` is
// the output's map in the document of `place`.
struct Output {
    std::string_view target;
    std::string_view task;
    Place place;
    Place task_place;  // its `task`, when it has one
    NodeId node = 0;
};

// The suffixes of the tags of an output (12.5).
constexpr std::string_view MODE = "mode";
constexpr std::string_view STATUS = "status";
constexpr std::string_view REQ_MANUAL = "req_manual";
constexpr std::string_view REQ_AUTO = "req_auto";
constexpr std::string_view REFRESH = "refresh";
constexpr std::string_view FAILSAFE = "failsafe";
constexpr std::string_view DEVICE_SELECTED = "device_selected";
constexpr std::string_view PROCESS_PREFIX = "sys.proc.";
constexpr std::string_view AREA_PREFIX = "sys.area.";
constexpr std::string_view ALARM_INFIX = ".alarm.";
constexpr std::string_view ALARM = "alarm";
constexpr std::string_view CONTROL_PREFIX = "control.";

// An owner and what decides its ring.
struct Owner {
    std::string process;
    // A process owner, made without tags (12.3).
    bool always = false;
    std::size_t tags = 0;
    std::optional<std::uint32_t> ring;  // a channel's override
    Place place;                        // its channel's name, or nothing
    Place ring_place;
};

// `name` as written to a tag set: an owner, queue or process.
[[nodiscard]] std::string process_of(std::string_view protocol) {
    return protocol == IO_PROTOCOL ? std::string(IO_PROTOCOL)
                                   : "drv-" + std::string(protocol);
}

[[nodiscard]] std::optional<TagType> tag_type_of(std::string_view type) {
    static constexpr std::array<std::pair<std::string_view, TagType>, 5> TYPES =
        {{{"bool", TagType::BOOL},
          {"int64", TagType::INT64},
          {"uint64", TagType::UINT64},
          {"float64", TagType::FLOAT64},
          {"string", TagType::STRING}}};
    for (const auto& [text, type_of] : TYPES) {
        if (text == type) {
            return type_of;
        }
    }
    return std::nullopt;
}

// The integer text of a scalar the schema checked, or nothing.
[[nodiscard]] std::optional<std::int64_t> integer_of(std::string_view text) {
    const std::optional<Integer> value = parse_integer(text);
    return value ? as_int64(*value) : std::nullopt;
}

// 12.3: the next power of two of at least four times `tags`, at least
// 1,024 and at most 1,048,576.
[[nodiscard]] std::uint32_t computed_ring(std::size_t tags) {
    const std::uint64_t wanted =
        std::max<std::uint64_t>(std::uint64_t{tags} * RING_PER_TAG,
                                scada::tag::MIN_CHANGE_RING_CAPACITY);
    if (wanted >= scada::tag::MAX_CHANGE_RING_CAPACITY) {
        return scada::tag::MAX_CHANGE_RING_CAPACITY;
    }
    return static_cast<std::uint32_t>(std::bit_ceil(wanted));
}

class Builder {
public:
    Builder(const TagNames& tags, const ExpandedTree& tree,
            std::span<const CheckedFile> files, const Users& users,
            Diagnostics& diagnostics, StageSixHooks hooks)
        : names_(tags),
          files_(files),
          users_(users),
          expanded_(tree.document),
          reporter_(tree, diagnostics),
          diagnostics_(&diagnostics),
          hooks_(std::move(hooks)) {
        if (!hooks_.channel) {
            hooks_.channel = channel_short_name;
        }
        if (!hooks_.task) {
            hooks_.task = task_short_name;
        }
    }

    // The Builder points into the tree and the files: not copied, not moved.
    Builder(const Builder&) = delete;
    Builder& operator=(const Builder&) = delete;
    Builder(Builder&&) = delete;
    Builder& operator=(Builder&&) = delete;
    ~Builder() = default;

    Result<std::optional<BuiltTagSet>> run() {
        const std::size_t errors_before = diagnostics_->error_count();
        find_system();
        read_data_plane();
        read_tasks();
        read_programs();
        read_channels();
        const Status processes = make_processes();
        if (!processes.ok()) {
            return processes;
        }
        make_process_owners();
        make_point_tags();
        make_file_tags();
        make_generated_tags();
        make_owners();
        make_queues();
        check_counts();
        check_retain_now();
        reporter_.flush();
        if (diagnostics_->error_count() > errors_before) {
            return std::optional<BuiltTagSet>();
        }
        if (set_.tags.size() != names_.size()) {
            // Every tag stage 5 collected has its place in 12.4 or 12.5. A
            // guard against a family this builder misses, with no test: no
            // valid tree reaches it, and a test hook that drops a tag would
            // test the hook, not the builder (D-163).
            return Status(StatusCode::INTERNAL,
                          "the tag set does not hold every tag of the tree");
        }
        std::string detail;
        const Status valid = scada::tag::validate(set_, detail);
        if (!valid.ok()) {
            error_at_system({}, CF_TAG_SET, "tag set: " + detail);
            return std::optional<BuiltTagSet>();
        }
        // The file of the tag set (13.2) must be one the parser reads.
        if (const std::uint64_t bytes = scada::tag::tag_set_json_size(set_);
            bytes > hooks_.file_limit) {
            error_at_system({}, CF_TAG_SET,
                            "tag set: its file would be " +
                                std::to_string(bytes) +
                                " bytes, the limit is " +
                                std::to_string(hooks_.file_limit));
            return std::optional<BuiltTagSet>();
        }
        BuiltTagSet built{
            .tag_set = std::move(set_), .config_hash = {}, .names = {}};
        built.names = generated_names(built.tag_set);
        if (!users_.is_offline()) {
            Result<scada::tag::ConfigHash> hash =
                scada::tag::config_hash(built.tag_set, detail);
            if (!hash.ok()) {
                // validate accepted the same set: a defect of this software.
                return Status(StatusCode::INTERNAL,
                              "config_hash refused a valid tag set");
            }
            built.config_hash = hash.value();
        }
        return std::optional<BuiltTagSet>(std::move(built));
    }

private:
    // --- system.yaml (section 3) -------------------------------------------

    void find_system() {
        for (const CheckedFile& file : files_) {
            if (file.source->path_class.type == FileType::SYSTEM) {
                system_ = file.document;
                return;
            }
        }
    }

    // The node at `path` of system.yaml, or its root, or nothing.
    [[nodiscard]] Place system_place(
        std::initializer_list<std::string_view> path) const {
        if (system_ == nullptr) {
            return {};
        }
        const Reader reader(*system_);
        NodeId node = system_->root();
        for (const std::string_view key : path) {
            const std::optional<NodeId> next = reader.child(node, key);
            if (!next) {
                return Place{.document = system_, .node = system_->root()};
            }
            node = *next;
        }
        return Place{.document = system_, .node = node};
    }

    // The integer at `path` of system.yaml, or nothing.
    [[nodiscard]] std::optional<std::int64_t> system_integer(
        std::initializer_list<std::string_view> path) const {
        if (system_ == nullptr) {
            return std::nullopt;
        }
        const Reader reader(*system_);
        NodeId node = system_->root();
        for (const std::string_view key : path) {
            const std::optional<NodeId> next = reader.child(node, key);
            if (!next) {
                return std::nullopt;
            }
            node = *next;
        }
        if (system_->kind(node) != NodeKind::SCALAR) {
            return std::nullopt;
        }
        return integer_of(system_->text(node));
    }

    void read_data_plane() {
        set_.heartbeat_check_ms = static_cast<std::uint32_t>(
            system_integer({"data_plane", "heartbeat_check_ms"})
                .value_or(scada::tag::DEFAULT_HEARTBEAT_CHECK_MS));
        event_capacity_ = static_cast<std::uint32_t>(
            system_integer({"data_plane", "event_queue_capacity"})
                .value_or(DEFAULT_QUEUE_CAPACITY));
        command_capacity_ = static_cast<std::uint32_t>(
            system_integer({"data_plane", "command_queue_capacity"})
                .value_or(DEFAULT_QUEUE_CAPACITY));
    }

    // --- Tasks and programs (9.1, 9.2) -------------------------------------

    void read_tasks() {
        const CheckedFile* tasks_file = nullptr;
        for (const CheckedFile& file : files_) {
            if (file.source->path_class.type == FileType::TASKS) {
                tasks_file = &file;
            }
        }
        if (tasks_file == nullptr) {
            for (const std::string_view task : DEFAULT_TASKS) {
                add_task(task, {});
            }
            return;
        }
        const Reader reader(*tasks_file->document);
        for (const Entry& entry :
             reader.entries(tasks_file->document->root(), "tasks")) {
            const std::string_view task = tasks_file->document->text(entry.key);
            const Place place{.document = tasks_file->document,
                              .node = entry.key};
            if (task == CMD) {
                error_place(place, CF_RESERVED_TASK,
                            "task name cmd is reserved");
            }
            add_task(task, place);
            for (const NodeId program : reader.items(entry.value, "programs")) {
                program_task_.try_emplace(
                    std::string(tasks_file->document->text(program)), task);
            }
        }
    }

    // A task and its short name, CF-1006 when another task has it.
    void add_task(std::string_view task, const Place& place) {
        std::string short_name = hooks_.task(task);
        const auto [entry, added] =
            task_by_short_.try_emplace(short_name, task);
        if (!added && entry->second != task) {
            error_place(place, CF_SHORT_NAME_TWICE,
                        "tasks " + std::string(entry->second) + " and " +
                            std::string(task) + " have the same short name " +
                            short_name + "; rename one");
        }
        task_source_.try_emplace(short_name,
                                 GeneratedName{.kind = GeneratedKind::TASK,
                                               .of = std::string(task),
                                               .protocol = {}});
        task_owner_.try_emplace(task, "control." + std::move(short_name));
    }

    // The outputs a program drives, and the internal tags its `out` writes,
    // with the task that lists it (CF-901 makes it one).
    void read_programs() {
        std::map<std::string_view, std::string_view, std::less<>> targets;
        for (const CheckedFile& file : files_) {
            if (file.source->path_class.type != FileType::OUTPUTS) {
                continue;
            }
            const Reader reader(*file.document);
            for (const NodeId output :
                 reader.items(file.document->root(), "outputs")) {
                const std::string_view target =
                    reader.text_of(output, "target");
                const std::string_view name = reader.text_of(output, "name");
                targets.try_emplace(name, target);
                command_targets_.insert(target);
                const std::optional<NodeId> name_node =
                    reader.scalar(output, "name");
                const std::optional<NodeId> task_node =
                    reader.scalar(output, "task");
                outputs_.try_emplace(
                    name,
                    Output{.target = target,
                           .task = reader.text_of(output, "task"),
                           .place = Place{.document = file.document,
                                          .node = name_node.value_or(
                                              file.document->root())},
                           .task_place = Place{.document = file.document,
                                               .node = task_node.value_or(
                                                   file.document->root())},
                           .node = output});
            }
            for (const NodeId interlock :
                 reader.items(file.document->root(), "interlocks")) {
                interlock_task_.try_emplace(reader.text_of(interlock, "name"),
                                            reader.text_of(interlock, "task"));
            }
        }
        for (const CheckedFile& file : files_) {
            if (file.source->path_class.type != FileType::PROGRAM) {
                continue;
            }
            read_program(file, targets);
        }
        check_output_tasks();
    }

    // Control schema 9.2: an output is driven only from the task that owns
    // its AUTO request. Stage 5 refuses a written `task` other than the task
    // of the program that drives it as CF-917 (D-373), so no tree that
    // reaches stage 6 has one; this CF-1011 at that `task` is kept as a
    // guard (the review of #208, M2; D-163).
    void check_output_tasks() {
        for (const auto& [name, output] : outputs_) {
            const auto driver = output_driver_.find(name);
            if (output.task.empty() || driver == output_driver_.end() ||
                driver->second == output.task) {
                continue;
            }
            error_place(output.task_place, CF_TAG_SET,
                        "tag set: output " + std::string(name) +
                            " has the task " + std::string(output.task) +
                            " but is driven from the task " +
                            std::string(driver->second));
        }
    }

    void read_program(const CheckedFile& file,
                      const std::map<std::string_view, std::string_view,
                                     std::less<>>& targets) {
        const Reader reader(*file.document);
        const NodeId root = file.document->root();
        const auto task = program_task_.find(reader.text_of(root, "program"));
        if (task == program_task_.end()) {
            return;  // CF-901 already
        }
        for (const NodeId block : reader.items(root, "blocks")) {
            for (const Entry& out : reader.entries(block, "out")) {
                if (file.document->kind(out.value) == NodeKind::SCALAR) {
                    internal_writer_.try_emplace(file.document->text(out.value),
                                                 task->second);
                }
            }
            const auto output = targets.find(reader.text_of(block, "output"));
            if (output == targets.end()) {
                continue;
            }
            driving_tasks_.insert(task->second);
            output_driver_.try_emplace(output->first, task->second);
            const std::optional<TagInfo> target = names_.find(output->second);
            if (target && !target->protocol.empty()) {
                driven_.emplace(task->second, target->protocol);
            }
        }
    }

    // --- Channels (12.3) ---------------------------------------------------

    void read_channels() {
        std::map<std::pair<std::string_view, std::string>, std::string_view>
            by_short;
        std::size_t devices = 0;
        for (const NodeId node :
             expanded_.items(expanded_.document().root(), "channels")) {
            Channel channel = read_channel(node);
            devices += channel.devices;
            if (channel.protocol != IO_PROTOCOL) {
                const std::string short_name = hooks_.channel(channel.name);
                const auto [entry, added] = by_short.try_emplace(
                    std::pair(channel.protocol, short_name), channel.name);
                if (!added && entry->second != channel.name) {
                    error_place(channel.place, CF_SHORT_NAME_TWICE,
                                "channels " + std::string(entry->second) +
                                    " and " + std::string(channel.name) +
                                    " have the same short name " + short_name +
                                    "; rename one");
                }
                channel.owner = process_of(channel.protocol) + "." + short_name;
                channel_source_.try_emplace(
                    channel.owner,
                    GeneratedName{.kind = GeneratedKind::CHANNEL,
                                  .of = std::string(channel.name),
                                  .protocol = std::string(channel.protocol)});
            } else {
                channel.owner = IO_SCAN_OWNER;
            }
            index_channel(node, channel);
            channels_.push_back(std::move(channel));
        }
        check_limit(devices, {"limits", "max_devices"}, DEFAULT_MAX_DEVICES,
                    "devices");
        check_limit(channels_.size(), {"limits", "max_channels"},
                    DEFAULT_MAX_CHANNELS, "channels");
    }

    // Remembers which channel the name nodes of `node` and of its devices,
    // and its devices' names, belong to: the next of `channels_`.
    void index_channel(NodeId node, const Channel& channel) {
        const std::size_t index = channels_.size();
        if (channel.place.document != nullptr) {
            node_channel_.try_emplace(channel.place.node, index);
        }
        for (const NodeId device : expanded_.items(node, "devices")) {
            if (const std::optional<NodeId> name =
                    expanded_.scalar(device, "name")) {
                node_channel_.try_emplace(*name, index);
                device_channel_.try_emplace(expanded_.document().text(*name),
                                            index);
            }
        }
    }

    [[nodiscard]] Channel read_channel(NodeId node) const {
        Channel channel{.name = {},
                        .protocol = expanded_.text_of(node, "protocol"),
                        .place = {},
                        .owner = {},
                        .devices = expanded_.items(node, "devices").size(),
                        .has_point = false,
                        .ring = std::nullopt,
                        .ring_place = {}};
        if (const std::optional<NodeId> keys =
                expanded_.child(node, "channel")) {
            if (const std::optional<NodeId> name =
                    expanded_.scalar(*keys, "name")) {
                channel.name = expanded_.document().text(*name);
                channel.place =
                    Place{.document = &expanded_.document(), .node = *name};
            }
            if (const std::optional<NodeId> ring =
                    expanded_.scalar(*keys, "change_ring_capacity")) {
                const std::optional<std::int64_t> value =
                    integer_of(expanded_.document().text(*ring));
                if (value && *value > 0) {
                    channel.ring = static_cast<std::uint32_t>(*value);
                    channel.ring_place =
                        Place{.document = &expanded_.document(), .node = *ring};
                }
            }
        }
        for (const NodeId device : expanded_.items(node, "devices")) {
            if (!expanded_.items(device, "points").empty()) {
                channel.has_point = true;
            }
        }
        return channel;
    }

    // CF-1002: `count` against `limits.<key>` of system.yaml.
    void check_limit(std::size_t count,
                     std::initializer_list<std::string_view> path,
                     std::int64_t fallback, std::string_view what) {
        const std::int64_t limit = system_integer(path).value_or(fallback);
        if (std::cmp_less_equal(count, limit)) {
            return;
        }
        error_at_system(path, CF_TOO_MANY_DEVICES,
                        std::to_string(count) + " " + std::string(what) +
                            ", the limit is " + std::to_string(limit));
    }

    // --- Processes (12.2) --------------------------------------------------

    Status make_processes() {
        std::set<std::string> names(ALWAYS.begin(), ALWAYS.end());
        for (const Channel& channel : channels_) {
            if (!channel.protocol.empty()) {
                names.insert(process_of(channel.protocol));
            }
        }
        std::map<std::uint32_t, std::string> by_uid;
        std::uint32_t placeholder = scada::tag::MAX_UID;
        for (const std::string& name : names) {
            const bool realtime =
                std::ranges::find(REALTIME, name) != REALTIME.end();
            const std::uint32_t fallback =
                realtime ? scada::tag::DEFAULT_REALTIME_HEARTBEAT_TIMEOUT_MS
                         : scada::tag::DEFAULT_HEARTBEAT_TIMEOUT_MS;
            scada::tag::ProcessDefinition process{
                .name = name,
                .uid = placeholder--,
                .heartbeat_timeout_ms = static_cast<std::uint32_t>(
                    system_integer({"data_plane", "processes", name,
                                    "heartbeat_timeout_ms"})
                        .value_or(fallback)),
                .realtime = realtime};
            if (const UidLookup* lookup = users_.lookup()) {
                Result<std::optional<std::uint32_t>> uid =
                    lookup->uid_of(std::string(SERVICE_PREFIX) + name);
                if (!uid.ok()) {
                    return uid.status();
                }
                const std::optional<std::uint32_t> found = uid.value();
                if (!check_uid(name, found, by_uid)) {
                    continue;
                }
                // check_uid accepts a uid only when there is one.
                process.uid = found.value_or(0);
            }
            set_.processes.push_back(std::move(process));
        }
        warn_unknown_processes(names);
        return {};
    }

    // CW-1017 (3, 10.10; #136 c61.5, D-392): a `data_plane.processes` entry
    // for a process the tree does not have has no effect, so a misspelt
    // name would silently keep the defaults.
    void warn_unknown_processes(const std::set<std::string>& names) {
        if (system_ == nullptr) {
            return;
        }
        const Reader reader(*system_);
        const std::optional<NodeId> data_plane =
            reader.child(system_->root(), "data_plane");
        const std::optional<NodeId> processes =
            data_plane ? reader.child(*data_plane, "processes") : std::nullopt;
        if (!processes || system_->kind(*processes) != NodeKind::MAP) {
            return;
        }
        for (const Entry& entry : system_->entries(*processes)) {
            const std::string name(system_->text(entry.key));
            if (!names.contains(name)) {
                reporter_.warning(*system_, entry.key, CW_UNKNOWN_PROCESS,
                                  "data_plane.processes." + name +
                                      " names no process of the tree");
            }
        }
    }

    // CF-1005 for the user of `process`; true if its uid is usable.
    bool check_uid(const std::string& process,
                   const std::optional<std::uint32_t>& uid,
                   std::map<std::uint32_t, std::string>& by_uid) {
        const std::string user = std::string(SERVICE_PREFIX) + process;
        const Place place = system_place({"data_plane", "processes", process});
        std::string reason;
        if (!uid) {
            reason = "the user " + user + " does not exist";
        } else if (*uid == 0) {
            reason = "the user " + user + " has uid 0";
        } else if (*uid > scada::tag::MAX_UID) {
            reason = "the user " + user + " has uid " + std::to_string(*uid);
        } else if (const auto [entry, added] =
                       by_uid.try_emplace(*uid, process);
                   !added) {
            reason = "the user " + user + " has uid " + std::to_string(*uid) +
                     ", as the user scada-" + entry->second + " has";
        }
        if (reason.empty()) {
            return true;
        }
        error_place(place, CF_SERVICE_USER,
                    "process " + process + ": " + reason);
        return false;
    }

    // --- Tags (12.4) and owners (12.3) -------------------------------------

    void make_process_owners() {
        for (const scada::tag::ProcessDefinition& process : set_.processes) {
            if (has_process_owner(process.name)) {
                owners_.try_emplace(process.name, Owner{.process = process.name,
                                                        .always = true,
                                                        .tags = 0,
                                                        .ring = std::nullopt,
                                                        .place = {},
                                                        .ring_place = {}});
            }
        }
    }

    // The owner of a tag, made when its first tag comes.
    Owner& owner(const std::string& name, std::string_view process) {
        return owners_
            .try_emplace(name, Owner{.process = std::string(process),
                                     .always = false,
                                     .tags = 0,
                                     .ring = std::nullopt,
                                     .place = {},
                                     .ring_place = {}})
            .first->second;
    }

    void add_tag(std::string name, const std::string& owner_name,
                 std::string_view process, TagType type, bool retain,
                 bool retain_now) {
        ++owner(owner_name, process).tags;
        const bool writable = command_targets_.contains(name);
        if (retain_now) {
            has_retain_now_ = true;
        }
        set_.tags.push_back(
            scada::tag::TagDefinition{.name = std::move(name),
                                      .owner = owner_name,
                                      .type = type,
                                      .retain = retain,
                                      .writable_by_command = writable,
                                      .retain_now = retain_now});
    }

    // The type of tag `name` that stage 5 found; CF-1011 at `place` if it
    // has none (a defect: stage 5 types every tag).
    [[nodiscard]] std::optional<TagType> type_of(const std::string& name,
                                                 const Place& place) {
        const std::optional<TagInfo> info = names_.find(name);
        const std::optional<TagType> type =
            info ? tag_type_of(info->value_type) : std::nullopt;
        if (!type) {
            error_place(place, CF_TAG_SET,
                        "tag set: tag " + name + " has no type");
        }
        return type;
    }

    void make_point_tags() {
        const NodeId root = expanded_.document().root();
        std::size_t index = 0;
        for (const NodeId node : expanded_.items(root, "channels")) {
            Channel& channel = channels_.at(index++);
            const std::string process = process_of(channel.protocol);
            Owner& channel_owner = owner(channel.owner, process);
            if (channel_owner.place.document == nullptr) {
                channel_owner.place = channel.place;
            }
            if (channel.ring &&
                (!channel_owner.ring || *channel.ring > *channel_owner.ring)) {
                channel_owner.ring = channel.ring;
                channel_owner.ring_place = channel.ring_place;
            }
            for (const NodeId device : expanded_.items(node, "devices")) {
                make_device_tags(device, channel, process);
            }
        }
    }

    void make_device_tags(NodeId device, const Channel& channel,
                          const std::string& process) {
        const std::string_view device_name = expanded_.text_of(device, "name");
        for (const NodeId point : expanded_.items(device, "points")) {
            const std::optional<NodeId> name = expanded_.scalar(point, "name");
            if (!name) {
                continue;
            }
            const Place place{.document = &expanded_.document(), .node = *name};
            if (expanded_.text_of(point, "tag") != "false") {
                std::string tag = std::string(device_name) + "." +
                                  std::string(expanded_.document().text(*name));
                if (const std::optional<TagType> type = type_of(tag, place)) {
                    add_tag(std::move(tag), channel.owner, process, *type,
                            expanded_.text_of(point, "retain") == "true",
                            false);
                }
            }
            for (const Entry& entry : expanded_.entries(point, "bits")) {
                make_bit_tag(entry.value, device_name, channel, process);
            }
        }
    }

    void make_bit_tag(NodeId bit, std::string_view device,
                      const Channel& channel, const std::string& process) {
        const bool scalar = expanded_.document().kind(bit) == NodeKind::SCALAR;
        const NodeId name =
            scalar ? bit : expanded_.scalar(bit, "name").value_or(0);
        if (name == 0) {
            return;
        }
        std::string tag = std::string(device) + "." +
                          std::string(expanded_.document().text(name));
        const bool retain =
            !scalar && expanded_.text_of(bit, "retain") == "true";
        add_tag(std::move(tag), channel.owner, process, TagType::BOOL, retain,
                false);
    }

    void make_file_tags() {
        for (const CheckedFile& file : files_) {
            if (file.source->path_class.type != FileType::TAGS) {
                continue;
            }
            const Reader reader(*file.document);
            for (const NodeId item :
                 reader.items(file.document->root(), "tags")) {
                make_file_tag(reader, item);
            }
        }
    }

    void make_file_tag(const Reader& reader, NodeId item) {
        const std::optional<NodeId> name_node = reader.scalar(item, "name");
        if (!name_node) {
            return;
        }
        const Place place{.document = &reader.document(), .node = *name_node};
        std::string name(reader.document().text(*name_node));
        const std::string_view kind = reader.text_of(item, "type");
        const std::optional<TagType> type = type_of(name, place);
        if (!type) {
            return;
        }
        const std::string_view retain_text = reader.text_of(item, "retain");
        // As check_retain: a manual tag is retained by default unless it is
        // a STRING tag (c35.25 of #591, D-377).
        const bool retain = retain_text.empty()
                                ? kind == "manual" && *type != TagType::STRING
                                : retain_text == "true";
        const bool retain_now = reader.text_of(item, "retain_now") == "true";
        if (kind == "manual") {
            add_tag(std::move(name), std::string(CMD), CMD, *type, retain,
                    retain_now);
            return;
        }
        std::string_view task = reader.text_of(item, "task");
        if (task.empty() && kind == "internal") {
            const auto writer = internal_writer_.find(name);
            task = writer == internal_writer_.end() ? DEFAULT_TASK
                                                    : writer->second;
        } else if (task.empty()) {
            task = DEFAULT_TASK;
        }
        // A task that does not exist is CF-310 of stage 5: given, of the
        // references; the default `normal`, of the task rules (D-374). This
        // CF-1011 is kept as a guard that no tree reaches.
        const auto owner_name = task_owner_.find(task);
        if (owner_name == task_owner_.end()) {
            error_place(place, CF_TAG_SET,
                        "tag set: " + std::string(kind) + " tag " + name +
                            " has the task " + std::string(task) +
                            ", which control/tasks.yaml does not define");
            return;
        }
        add_tag(std::move(name), owner_name->second, "control", *type, retain,
                kind == "internal" && retain_now);
    }

    // --- Generated tags (12.5) ---------------------------------------------

    // Every tag of `names_` that is not a tag of the tree: each with the
    // owner of the table of 12.5.
    void make_generated_tags() {
        names_.each_with_prefix(
            "", [this](std::string_view name, const TagInfo& info) {
                make_generated_tag(name, info);
                return true;
            });
    }

    void make_generated_tag(std::string_view name, const TagInfo& info) {
        switch (info.origin) {
            case TagOrigin::POINT:
            case TagOrigin::BIT:
            case TagOrigin::TAG_FILE:
                return;  // 12.4, made above
            case TagOrigin::INTERLOCK: {
                const auto task = interlock_task_.find(name);
                make_task_tag(name, info,
                              task == interlock_task_.end() ? std::string_view{}
                                                            : task->second,
                              "interlock");
                return;
            }
            case TagOrigin::ALARM_STATE:
                add_generated(name, info, std::string(ALARM), ALARM, true,
                              false);
                return;
            case TagOrigin::GENERATED:
                break;
        }
        if (info.document == &expanded_.document()) {
            // `sys.dev.<device>.*` and `sys.drv.<channel>.*`, at the name.
            if (const auto channel = node_channel_.find(info.node);
                channel != node_channel_.end()) {
                const Channel& owner = channels_.at(channel->second);
                add_generated(name, info, owner.owner,
                              process_of(owner.protocol), false, false);
                return;
            }
        }
        if (name.starts_with(PROCESS_PREFIX)) {
            const std::string_view rest = name.substr(PROCESS_PREFIX.size());
            const std::string process(rest.substr(0, rest.find('.')));
            add_generated(name, info, process, process, false, false);
            return;
        }
        if (name.starts_with(AREA_PREFIX)) {
            add_generated(name, info, std::string(CMD), CMD, true, true);
            return;
        }
        if (make_output_tag(name, info)) {
            return;
        }
        if (name.find(ALARM_INFIX) != std::string_view::npos) {
            // What reaches this point: the state tags of an expression
            // alarm, which is on no tag, and nothing else. The tags of an
            // output were placed above by where stage 5 made them, whatever
            // their names (the review of #208, M1); a process's, an
            // area's, a device's and a channel's tags have prefixes or
            // places of their own.
            add_generated(name, info, std::string(ALARM), ALARM, true, false);
        }
        // Anything else is not placed: the count check of `run` fails.
    }

    // A tag of an output's suffix; false for a name that is none. A tag is
    // an output's only when stage 5 made it at that output's `name`: a name
    // alone can also be an expression alarm's state tag, such as
    // `<o>.alarm.refresh` beside an output `<o>.alarm` (the review of
    // #208, M1).
    bool make_output_tag(std::string_view name, const TagInfo& info) {
        const std::size_t dot = name.rfind('.');
        if (dot == std::string_view::npos) {
            return false;
        }
        const auto output = outputs_.find(name.substr(0, dot));
        if (output == outputs_.end() ||
            info.document != output->second.place.document ||
            info.node != output->second.place.node) {
            return false;
        }
        const std::string_view suffix = name.substr(dot + 1);
        if (suffix == MODE || suffix == STATUS || suffix == REQ_MANUAL) {
            add_generated(name, info, std::string(CMD), CMD, suffix != STATUS,
                          suffix == MODE);
            return true;
        }
        if (suffix == REQ_AUTO) {
            std::string_view task = output->second.task;
            if (task.empty()) {
                const auto driver = output_driver_.find(output->first);
                task = driver == output_driver_.end() ? DEFAULT_TASK
                                                      : driver->second;
            }
            make_task_tag(name, info, task, "output");
            return true;
        }
        if (suffix == REFRESH || suffix == FAILSAFE ||
            suffix == DEVICE_SELECTED) {
            // The thread that writes the target (12.5).
            const std::optional<TagInfo> target =
                names_.find(output->second.target);
            if (!target) {
                return false;
            }
            const auto channel = device_channel_.find(target->device);
            if (channel == device_channel_.end()) {
                return false;
            }
            const Channel& owner = channels_.at(channel->second);
            // `.failsafe` carries the fail-safe latch, retained at once
            // (12.5; D-401).
            const bool retained =
                suffix == FAILSAFE && retains_latch(output->second, *target);
            add_generated(name, info, owner.owner, process_of(owner.protocol),
                          retained, retained);
            return true;
        }
        return false;
    }

    // True if `output`'s control-loss action, written or by its default, is
    // `safe` or `release` (`retains_failsafe`). A target is dangerous as
    // stage 5 reads it when it makes the tag: a point's own tag with
    // `dangerous: true`.
    [[nodiscard]] bool retains_latch(const Output& output,
                                     const TagInfo& target) const {
        const bool dangerous =
            target.point != 0 &&
            expanded_.text_of(target.point, "dangerous") == "true";
        const Reader reader(*output.place.document);
        return retains_failsafe(
            fail_safe_actions(reader, output.node, target.protocol, dangerous));
    }

    // A tag of a task's thread: `task`, or `normal` when it is empty. Stage
    // 5 refuses a task that does not exist (CF-310: the references, the
    // run-time expressions for interlocks, the task rules for an output's
    // default, D-374); this CF-1011 is kept as a guard that no tree reaches.
    void make_task_tag(std::string_view name, const TagInfo& info,
                       std::string_view task, std::string_view what) {
        if (task.empty()) {
            task = DEFAULT_TASK;
        }
        const auto owner_name = task_owner_.find(task);
        if (owner_name == task_owner_.end()) {
            error_place(place_of(info), CF_TAG_SET,
                        "tag set: " + std::string(what) + " tag " +
                            std::string(name) + " has the task " +
                            std::string(task) +
                            ", which control/tasks.yaml does not define");
            return;
        }
        add_generated(name, info, owner_name->second, "control", false, false);
    }

    [[nodiscard]] Place place_of(const TagInfo& info) const {
        return info.document == nullptr
                   ? system_place({})
                   : Place{.document = info.document, .node = info.node};
    }

    void add_generated(std::string_view name, const TagInfo& info,
                       const std::string& owner_name, std::string_view process,
                       bool retain, bool retain_now) {
        const std::optional<TagType> type = tag_type_of(info.value_type);
        if (!type) {
            error_place(place_of(info), CF_TAG_SET,
                        "tag set: tag " + std::string(name) + " has no type");
            return;
        }
        add_tag(std::string(name), owner_name, process, *type, retain,
                retain_now);
    }

    // --- The map of generated names (12.3) ---------------------------------

    [[nodiscard]] std::map<std::string, GeneratedName, std::less<>>
    generated_names(const scada::tag::TagSet& set) const {
        std::map<std::string, GeneratedName, std::less<>> names;
        for (const scada::tag::OwnerDefinition& owner : set.owners) {
            names.try_emplace(owner.name, owner_source(owner));
        }
        for (const scada::tag::QueueDefinition& queue : set.queues) {
            names.try_emplace(queue.name, queue_source(queue.name));
        }
        return names;
    }

    [[nodiscard]] GeneratedName owner_source(
        const scada::tag::OwnerDefinition& owner) const {
        if (owner.name == owner.process) {
            return {.kind = GeneratedKind::PROCESS,
                    .of = owner.process,
                    .protocol = {}};
        }
        if (owner.name == IO_SCAN_OWNER) {
            return {.kind = GeneratedKind::SCAN,
                    .of = std::string(IO_PROTOCOL),
                    .protocol = {}};
        }
        if (owner.name.starts_with(CONTROL_PREFIX)) {
            return task_source(owner.name.substr(CONTROL_PREFIX.size()));
        }
        const auto channel = channel_source_.find(owner.name);
        return channel == channel_source_.end()
                   ? GeneratedName{.kind = GeneratedKind::PROCESS,
                                   .of = owner.process,
                                   .protocol = {}}
                   : channel->second;
    }

    // `events.<process>`, `events.control.<T>`, and `cmd.<protocol>.<S>`
    // and `result.<protocol>.<S>` with `<S>` `cmd` or `T(task)`.
    [[nodiscard]] GeneratedName queue_source(std::string_view queue) const {
        constexpr std::string_view EVENTS_CONTROL = "events.control.";
        constexpr std::string_view EVENTS = "events.";
        if (queue.starts_with(EVENTS_CONTROL)) {
            return task_source(queue.substr(EVENTS_CONTROL.size()));
        }
        if (queue.starts_with(EVENTS)) {
            return {.kind = GeneratedKind::PROCESS,
                    .of = std::string(queue.substr(EVENTS.size())),
                    .protocol = {}};
        }
        // `cmd.<protocol>.<S>` or `result.<protocol>.<S>`: a protocol
        // has no dot (driver interface 11.1).
        const std::size_t first = queue.find('.');
        const std::size_t last = queue.rfind('.');
        std::string protocol(queue.substr(first + 1, last - first - 1));
        const std::string_view source = queue.substr(last + 1);
        GeneratedName name = source == CMD
                                 ? GeneratedName{.kind = GeneratedKind::PROCESS,
                                                 .of = std::string(CMD),
                                                 .protocol = {}}
                                 : task_source(source);
        name.protocol = std::move(protocol);
        return name;
    }

    [[nodiscard]] GeneratedName task_source(std::string_view short_name) const {
        const auto task = task_source_.find(short_name);
        return task == task_source_.end()
                   ? GeneratedName{.kind = GeneratedKind::TASK,
                                   .of = std::string(short_name),
                                   .protocol = {}}
                   : task->second;
    }

    void make_owners() {
        for (auto& [name, record] : owners_) {
            if (record.tags == 0 && !record.always) {
                continue;  // an owner without tags is not created (12.3)
            }
            std::uint32_t ring = computed_ring(record.tags);
            Place place = record.place;
            if (record.ring) {
                ring = *record.ring;
                place = record.ring_place;
            }
            if (place.document == nullptr) {
                // An owner of no channel: `cmd`, a task's, a process's.
                place = system_place({});
            }
            check_owner(name, record, ring, place);
            set_.owners.push_back(
                scada::tag::OwnerDefinition{.name = name,
                                            .process = record.process,
                                            .change_ring_capacity = ring});
        }
    }

    // CF-1003 and CF-1004 for one owner.
    void check_owner(const std::string& name, const Owner& record,
                     std::uint32_t ring, const Place& place) {
        if (name.size() > scada::tag::MAX_SHORT_NAME_LENGTH) {
            error_place(place, CF_NAME_TOO_LONG,
                        "name " + name + " is longer than 31 bytes");
        }
        if (record.tags > MAX_OWNER_TAGS) {
            error_place(place, CF_OWNER_RING,
                        "owner " + name + ": " + std::to_string(record.tags) +
                            " tags, the limit is " +
                            std::to_string(MAX_OWNER_TAGS));
        } else if (std::uint64_t{ring} <
                   std::uint64_t{record.tags} * MIN_RING_PER_TAG) {
            error_place(place, CF_OWNER_RING,
                        "owner " + name + ": a ring of " +
                            std::to_string(ring) +
                            " entries is less than twice its " +
                            std::to_string(record.tags) + " tags");
        }
    }

    // --- Queues (12.3) -----------------------------------------------------

    void add_queue(std::string name, std::string producer, std::string consumer,
                   std::uint32_t capacity) {
        set_.queues.push_back(
            scada::tag::QueueDefinition{.name = std::move(name),
                                        .producer = std::move(producer),
                                        .consumer = std::move(consumer),
                                        .capacity = capacity});
    }

    // `cmd.<protocol>.<source>` and its `result.` queue.
    void add_command_pair(std::string_view protocol, std::string_view source,
                          std::string_view producer) {
        const std::string driver = process_of(protocol);
        const std::string suffix =
            std::string(protocol) + "." + std::string(source);
        add_queue("cmd." + suffix, std::string(producer), driver,
                  command_capacity_);
        add_queue("result." + suffix, driver, std::string(producer),
                  command_capacity_);
        ++command_queues_[driver];
    }

    void make_queues() {
        add_queue("events.cmd", "cmd", "audit", event_capacity_);
        add_queue("events.alarm", "alarm", "audit", event_capacity_);
        std::set<std::string_view> with_point;
        for (const Channel& channel : channels_) {
            if (channel.has_point && !channel.protocol.empty()) {
                with_point.insert(channel.protocol);
            }
        }
        for (const std::string_view protocol : with_point) {
            add_command_pair(protocol, CMD, CMD);
        }
        for (const std::string_view task : driving_tasks_) {
            const auto owner_name = task_owner_.find(task);
            if (owner_name == task_owner_.end()) {
                continue;  // CF-901 already
            }
            const std::string short_name =
                owner_name->second.substr(std::string_view("control.").size());
            add_queue("events.control." + short_name, "control", "audit",
                      event_capacity_);
        }
        for (const auto& [task, protocol] : driven_) {
            const auto owner_name = task_owner_.find(task);
            if (owner_name == task_owner_.end()) {
                continue;
            }
            add_command_pair(
                protocol,
                owner_name->second.substr(std::string_view("control.").size()),
                "control");
        }
    }

    // --- Counts (12.6) -----------------------------------------------------

    void check_counts() {
        for (const scada::tag::QueueDefinition& queue : set_.queues) {
            if (queue.name.size() > scada::tag::MAX_SHORT_NAME_LENGTH) {
                error_at_system(
                    {}, CF_NAME_TOO_LONG,
                    "name " + queue.name + " is longer than 31 bytes");
            }
        }
        if (set_.queues.size() > scada::tag::MAX_QUEUES) {
            error_at_system({}, CF_TOO_MANY_QUEUES,
                            std::to_string(set_.queues.size()) +
                                " queues, the limit is 4096");
        }
        if (set_.owners.size() > scada::tag::MAX_OWNERS) {
            error_at_system({}, CF_TOO_MANY_OWNERS,
                            std::to_string(set_.owners.size()) +
                                " owners, the limit is 1023");
        }
        for (const auto& [driver, count] : command_queues_) {
            if (count > MAX_COMMAND_QUEUES) {
                error_place(driver_place(driver), CF_TOO_MANY_COMMAND_QUEUES,
                            "driver " + driver + " consumes " +
                                std::to_string(count) +
                                " command queues, the limit is 126");
            }
        }
    }

    // The first channel of driver process `driver`.
    [[nodiscard]] Place driver_place(const std::string& driver) const {
        for (const Channel& channel : channels_) {
            if (process_of(channel.protocol) == driver) {
                return channel.place;
            }
        }
        return system_place({});
    }

    void check_retain_now() {
        if (has_retain_now_ &&
            set_.heartbeat_check_ms > scada::tag::MAX_RETAIN_NOW_CHECK_MS) {
            error_at_system({"data_plane", "heartbeat_check_ms"},
                            CF_RETAIN_NOW_CHECK,
                            "heartbeat_check_ms must be at most 400 in a tag "
                            "set with a retain_now tag");
        }
    }

    // --- Errors ------------------------------------------------------------

    void error_place(const Place& place, std::uint16_t code,
                     std::string message) {
        if (place.document == nullptr) {
            reporter_.error_at({}, code, std::move(message));
            return;
        }
        reporter_.error(*place.document, place.node, code, std::move(message));
    }

    void error_at_system(std::initializer_list<std::string_view> path,
                         std::uint16_t code, std::string message) {
        error_place(system_place(path), code, std::move(message));
    }

    const TagNames& names_;
    std::span<const CheckedFile> files_;
    const Users& users_;
    Reader expanded_;
    Reporter reporter_;
    Diagnostics* diagnostics_;
    StageSixHooks hooks_;
    const Document* system_ = nullptr;

    scada::tag::TagSet set_;
    std::uint32_t event_capacity_ = DEFAULT_QUEUE_CAPACITY;
    std::uint32_t command_capacity_ = DEFAULT_QUEUE_CAPACITY;
    bool has_retain_now_ = false;

    std::vector<Channel> channels_;
    std::map<std::string, std::string_view, std::less<>> task_by_short_;
    std::map<std::string_view, std::string, std::less<>> task_owner_;
    std::map<std::string, std::string_view, std::less<>> program_task_;
    std::map<std::string_view, std::string_view, std::less<>> internal_writer_;
    std::set<std::string_view, std::less<>> command_targets_;
    std::set<std::string_view> driving_tasks_;
    std::set<std::pair<std::string_view, std::string_view>> driven_;
    std::map<std::string, Owner, std::less<>> owners_;
    std::map<std::string_view, Output, std::less<>> outputs_;
    std::map<std::string_view, std::string_view, std::less<>> output_driver_;
    std::map<std::string_view, std::string_view, std::less<>> interlock_task_;
    std::map<NodeId, std::size_t> node_channel_;
    std::map<std::string_view, std::size_t, std::less<>> device_channel_;
    std::map<std::string, GeneratedName, std::less<>> task_source_;
    std::map<std::string, GeneratedName, std::less<>> channel_source_;
    std::map<std::string, std::size_t, std::less<>> command_queues_;
};

}  // namespace

bool has_process_owner(std::string_view /*process*/) noexcept {
    return true;
}

Result<std::optional<BuiltTagSet>> build_tag_set(
    const TagNames& tags, const ExpandedTree& tree,
    std::span<const CheckedFile> files, const Users& users,
    Diagnostics& diagnostics, const StageSixHooks& hooks) {
    Builder builder(tags, tree, files, users, diagnostics, hooks);
    return builder.run();
}

}  // namespace scada::conf
