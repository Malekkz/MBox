#include "expanded_files.h"

#include "output_rules.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/defaults.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/conf/references.h"
#include "scada/conf/scalar.h"
#include "scada/conf/tree.h"
#include "scada/conf/types.h"
#include "scada/tag/tag_set.h"
#include "tag_names.h"
#include "tree_reader.h"

#include <cstddef>
#include <cstdint>
#include <functional>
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

constexpr std::uint16_t CF_EXPANDED_LIMIT = 1016;
constexpr Status COPY_FAILED(StatusCode::INTERNAL,
                             "an expanded configuration cannot be built");

// The process that runs the channels of `protocol` (12.2).
[[nodiscard]] std::string process_of(std::string_view protocol) {
    return protocol == "io" ? std::string("io")
                            : "drv-" + std::string(protocol);
}

// An output of an outputs file, and what its target says.
struct Output {
    const CheckedFile* file = nullptr;
    NodeId node = 0;
    FailSafeActions fail_safe;
};

// Copies nodes of the tree's Documents into one new Document, keeping each
// node's text, style, type, position (its file renumbered) and instance
// (renumbered to the instances the copy uses).
class Copier {
public:
    explicit Copier(const ExpandedTree& tree) : tree_(tree) {
        instance_map_.assign(tree.instances.size(), ExpandedTree::NO_INSTANCE);
    }

    // Copies the subtree at `node` of `document`, typed by `types`; its
    // nodes belong to their instances of the expanded tree if `expanded`.
    // NOLINTNEXTLINE(misc-no-recursion): bounded by the depth of a validated tree, 12 levels (D-192)
    [[nodiscard]] bool copy(const Document& document, const ScalarTypes& types,
                            NodeId node, bool expanded) {
        const std::optional<SourcePosition> where = position(document, node);
        if (!where) {
            return false;
        }
        switch (document.kind(node)) {
            case NodeKind::SCALAR:
                note(document, types, node, expanded);
                return builder_
                    .scalar(document.text(node), document.style(node), *where,
                            document.verbatim(node))
                    .ok();
            case NodeKind::MAP:
                note(document, types, node, expanded);
                if (!builder_.begin_map(*where).ok()) {
                    return false;
                }
                for (const Entry& entry : document.entries(node)) {
                    if (!copy_key(document, types, entry.key, expanded) ||
                        !copy(document, types, entry.value, expanded)) {
                        return false;
                    }
                }
                return builder_.end_map().ok();
            case NodeKind::SEQUENCE:
                note(document, types, node, expanded);
                if (!builder_.begin_sequence(*where).ok()) {
                    return false;
                }
                for (const NodeId item : document.items(node)) {
                    if (!copy(document, types, item, expanded)) {
                        return false;
                    }
                }
                return builder_.end_sequence().ok();
        }
        return false;
    }

    [[nodiscard]] bool copy_key(const Document& document,
                                const ScalarTypes& types, NodeId key,
                                bool expanded) {
        const std::optional<SourcePosition> where = position(document, key);
        if (!where) {
            return false;
        }
        note(document, types, key, expanded);
        return builder_.key(document.text(key), document.style(key), *where)
            .ok();
    }

    [[nodiscard]] bool begin_map(const Document& document, NodeId node) {
        const std::optional<SourcePosition> where = position(document, node);
        if (!where) {
            return false;
        }
        types_.push_back(ScalarType::NONE);
        instance_of_.push_back(ExpandedTree::NO_INSTANCE);
        return builder_.begin_map(*where).ok();
    }

    [[nodiscard]] bool begin_sequence(const Document& document, NodeId node) {
        const std::optional<SourcePosition> where = position(document, node);
        if (!where) {
            return false;
        }
        types_.push_back(ScalarType::NONE);
        instance_of_.push_back(ExpandedTree::NO_INSTANCE);
        return builder_.begin_sequence(*where).ok();
    }

    // As above, for a collection of the tree that its own nodes follow:
    // its type and instance are noted as `copy` notes them.
    [[nodiscard]] bool begin_map(const Document& document,
                                 const ScalarTypes& types, NodeId node,
                                 bool expanded) {
        const std::optional<SourcePosition> where = position(document, node);
        if (!where) {
            return false;
        }
        note(document, types, node, expanded);
        return builder_.begin_map(*where).ok();
    }

    [[nodiscard]] bool begin_sequence(const Document& document,
                                      const ScalarTypes& types, NodeId node,
                                      bool expanded) {
        const std::optional<SourcePosition> where = position(document, node);
        if (!where) {
            return false;
        }
        note(document, types, node, expanded);
        return builder_.begin_sequence(*where).ok();
    }

    [[nodiscard]] bool end_map() { return builder_.end_map().ok(); }
    [[nodiscard]] bool end_sequence() { return builder_.end_sequence().ok(); }

    // The tree of the copy, once every collection is ended.
    [[nodiscard]] std::optional<ExpandedTree> finish() {
        Result<Document> document = builder_.finish();
        if (!document.ok()) {
            return std::nullopt;
        }
        if (instance_of_.size() != document.value().size()) {
            return std::nullopt;
        }
        ScalarTypes types(document.value());
        for (NodeId node = 0; node < types_.size(); ++node) {
            types.set(node, types_[node]);
        }
        return ExpandedTree{.document = std::move(document).value(),
                            .types = std::move(types),
                            .instance_of = std::move(instance_of_),
                            .instances = std::move(instances_),
                            .computed = {},
                            .from_defaults = {},
                            .max_tags = ExpandedTree::DEFAULT_MAX_TAGS};
    }

    // Puts `path` in the copy's file table, if it is not there: a file that
    // a table beside the nodes names (the areas of `authority`).
    [[nodiscard]] bool keep_file(const std::string& path) {
        return file_index(path).has_value();
    }

private:
    // The node's position, its file renumbered in the copy's table.
    [[nodiscard]] std::optional<SourcePosition> position(
        const Document& document, NodeId node) {
        SourcePosition where = document.position(node);
        // The renumbering of the document being copied, by its own file
        // index: a lookup by path for each node costs more than the rest
        // of the copy (#222).
        if (&document != cached_document_) {
            cached_document_ = &document;
            cached_files_.assign(document.files().size(), std::nullopt);
        }
        if (where.file >= cached_files_.size()) {
            return std::nullopt;
        }
        std::optional<FileIndex>& cached = cached_files_[where.file];
        if (!cached) {
            cached = file_index(document.files()[where.file]);
            if (!cached) {
                return std::nullopt;
            }
        }
        where.file = cached.value();
        return where;
    }

    [[nodiscard]] std::optional<FileIndex> file_index(const std::string& path) {
        if (const auto found = files_.find(path); found != files_.end()) {
            return found->second;
        }
        const Result<FileIndex> added = builder_.add_file(path);
        if (!added.ok()) {
            return std::nullopt;
        }
        files_.emplace(path, added.value());
        return added.value();
    }

    // Records the type and instance of the node about to be added.
    void note(const Document& document, const ScalarTypes& types, NodeId node,
              bool expanded) {
        types_.push_back(document.kind(node) == NodeKind::SCALAR
                             ? types.of(node)
                             : ScalarType::NONE);
        std::uint32_t instance = ExpandedTree::NO_INSTANCE;
        if (expanded && node < tree_.instance_of.size()) {
            instance = renumbered(tree_.instance_of[node]);
        }
        instance_of_.push_back(instance);
    }

    [[nodiscard]] std::uint32_t renumbered(std::uint32_t instance) {
        if (instance >= instance_map_.size()) {
            return ExpandedTree::NO_INSTANCE;
        }
        std::uint32_t& mapped = instance_map_[instance];
        if (mapped == ExpandedTree::NO_INSTANCE) {
            const Location& location = tree_.instances[instance];
            // The writer finds an instance's file in the file table.
            if (!file_index(location.file)) {
                return ExpandedTree::NO_INSTANCE;
            }
            mapped = static_cast<std::uint32_t>(instances_.size());
            instances_.push_back(location);
        }
        return mapped;
    }

    const ExpandedTree& tree_;
    // Every map copied comes from a validated Document, the expanded tree or
    // an outputs file, whose keys are unique; the root's two keys differ.
    // So the copy skips the duplicate check (ValidatedSource; D-192).
    DocumentBuilder builder_{DocumentBuilder::ValidatedSource()};
    std::map<std::string, FileIndex, std::less<>> files_;
    const Document* cached_document_ = nullptr;
    std::vector<std::optional<FileIndex>> cached_files_;
    std::vector<std::uint32_t> instance_map_;
    std::vector<Location> instances_;
    std::vector<ScalarType> types_;
    std::vector<std::uint32_t> instance_of_;
};

// The outputs of `files` by the process that writes their target, in the
// order of the files and of each file.
std::map<std::string, std::vector<Output>, std::less<>> outputs_by_process(
    const TagNames& tags, const ExpandedTree& tree,
    std::span<const CheckedFile> files) {
    std::map<std::string, std::vector<Output>, std::less<>> out;
    const Reader expanded(tree.document);
    for (const CheckedFile& file : files) {
        if (file.source->path_class.type != FileType::OUTPUTS) {
            continue;
        }
        const Reader reader(*file.document);
        for (const NodeId output :
             reader.items(file.document->root(), "outputs")) {
            const std::optional<TagInfo> target =
                tags.find(reader.text_of(output, "target"));
            // A target that is not a point's own tag or bit is written by
            // no driver (validation refuses it, D-124).
            if (!target || target->protocol.empty() ||
                (target->origin != TagOrigin::POINT &&
                 target->origin != TagOrigin::BIT)) {
                continue;
            }
            const bool dangerous =
                target->point != 0 &&
                expanded.text_of(target->point, "dangerous") == "true";
            const FailSafe actions =
                fail_safe_actions(reader, output, target->protocol, dangerous);
            out[process_of(target->protocol)].push_back(Output{
                .file = &file,
                .node = output,
                .fail_safe = FailSafeActions{
                    .output = std::string(reader.text_of(output, "name")),
                    .on_shutdown = std::string(actions.on_shutdown),
                    .on_control_loss = std::string(actions.on_control_loss),
                    .control_loss_after =
                        std::string(actions.on_control_loss_after),
                    .on_generation_change =
                        std::string(actions.on_generation_change),
                    .failsafe_retry = std::string(actions.failsafe_retry),
                    .failsafe_max_refusals =
                        std::string(actions.failsafe_max_refusals)}});
        }
    }
    return out;
}

// The entry of `key` in the root map of `document`.
[[nodiscard]] std::optional<Entry> root_entry(const Document& document,
                                              std::string_view key) {
    for (const Entry& entry : document.entries(document.root())) {
        if (document.text(entry.key) == key) {
            return entry;
        }
    }
    return std::nullopt;
}

// The authority of an area (7.1) as the expanded file carries it.
// The sources of the command queues of `process` (12.3): the last part of
// each `cmd.<protocol>.<source>` queue it consumes, `cmd` first, the
// tasks' short names after it in byte order.
[[nodiscard]] std::vector<std::string> sources_of(
    std::span<const scada::tag::QueueDefinition> queues,
    std::string_view process) {
    bool from_cmd = false;
    std::set<std::string, std::less<>> tasks;
    for (const scada::tag::QueueDefinition& queue : queues) {
        if (queue.consumer != process || !queue.name.starts_with("cmd.")) {
            continue;
        }
        std::string source = queue.name.substr(queue.name.rfind('.') + 1);
        if (source == "cmd") {
            from_cmd = true;
        } else {
            tasks.insert(std::move(source));
        }
    }
    std::vector<std::string> out;
    if (from_cmd) {
        out.emplace_back("cmd");
    }
    out.insert(out.end(), tasks.begin(), tasks.end());
    return out;
}

constexpr Status UNREADABLE_SETTING{
    StatusCode::INTERNAL,
    "a setting of system.yaml that validation did not refuse is out of its "
    "range"};

// The settings of system.yaml that `process` acts on (13.3), each as
// written or by its default (defaults.h). Validation has checked their
// forms and ranges; a tree without system.yaml gives every default.
[[nodiscard]] Result<ProcessSettings> process_settings_of(
    std::span<const CheckedFile> files, std::string_view process) {
    const bool is_io = process == "io";
    ProcessSettings settings{
        .generation_change_limit =
            std::string(defaults::GENERATION_CHANGE_LIMIT),
        .control_attach_grace = std::string(defaults::CONTROL_ATTACH_GRACE),
        .cpus = {},
        .io_priority =
            is_io ? std::optional<std::string>(defaults::IO_PRIORITY_TEXT)
                  : std::nullopt,
        .generation_change_limit_ns = 0,
        .control_attach_grace_ns = 0,
        .cpu_numbers = {},
        .io_priority_value = std::nullopt};
    for (const CheckedFile& file : files) {
        if (file.source->path_class.type != FileType::SYSTEM) {
            continue;
        }
        const Document& document = *file.document;
        const Reader reader(document);
        const auto take = [&](std::optional<NodeId> map, std::string_view key,
                              std::string& out) {
            if (const std::optional<NodeId> value =
                    map ? reader.scalar(*map, key) : std::nullopt) {
                out = std::string(document.text(*value));
            }
        };
        const std::optional<NodeId> data_plane =
            reader.child(document.root(), "data_plane");
        take(data_plane, "generation_change_limit",
             settings.generation_change_limit);
        const std::optional<NodeId> processes =
            data_plane ? reader.child(*data_plane, "processes") : std::nullopt;
        take(processes ? reader.child(*processes, process) : std::nullopt,
             "control_attach_grace", settings.control_attach_grace);
        const std::optional<NodeId> realtime =
            reader.child(document.root(), "realtime");
        if (realtime) {
            for (const NodeId cpu : reader.items(*realtime, "cpus")) {
                settings.cpus.emplace_back(document.text(cpu));
            }
        }
        if (is_io) {
            std::string priority(defaults::IO_PRIORITY_TEXT);
            take(realtime, "io_priority", priority);
            settings.io_priority = std::move(priority);
        }
    }
    if (!resolve_process_settings(settings, process)) {
        return UNREADABLE_SETTING;
    }
    return settings;
}

// The expanded configuration of `process`, which runs the channels of
// `protocol`.
// The process-level parts of one expanded file, made before its copy.
// A table of enums.yaml (5.5): the file, its root `enums` entry, and the
// table's entry in it.
struct EnumTable {
    const CheckedFile* file = nullptr;
    Entry enums;  // the root's `enums` key and map
    Entry table;  // `<name>: <map>`
};

using EnumTables = std::map<std::string, EnumTable, std::less<>>;

// The tables of enums.yaml by name.
[[nodiscard]] EnumTables enum_tables(std::span<const CheckedFile> files) {
    EnumTables out;
    for (const CheckedFile& file : files) {
        if (file.source->path_class.type != FileType::ENUMS) {
            continue;
        }
        const Document& document = *file.document;
        for (const Entry& root : document.entries(document.root())) {
            if (document.text(root.key) != "enums" ||
                document.kind(root.value) != NodeKind::MAP) {
                continue;
            }
            for (const Entry& table : document.entries(root.value)) {
                out.try_emplace(
                    std::string(document.text(table.key)),
                    EnumTable{.file = &file, .enums = root, .table = table});
            }
        }
    }
    return out;
}

struct ProcessParts {
    std::span<const CheckedFile> files;
    std::span<const scada::tag::QueueDefinition> queues;
    const AreaAuthorities* areas = nullptr;
    const EnumTables* enums = nullptr;
};

// The names of enumerations that the points of `device` name (a scalar
// `enum` anywhere below it, its own `enums` aside), into `names`.
void named_enums(const Document& document, NodeId device,
                 std::set<std::string, std::less<>>& names) {
    std::vector<NodeId> stack{device};
    while (!stack.empty()) {
        const NodeId node = stack.back();
        stack.pop_back();
        if (document.kind(node) == NodeKind::SEQUENCE) {
            for (const NodeId item : document.items(node)) {
                stack.push_back(item);
            }
            continue;
        }
        if (document.kind(node) != NodeKind::MAP) {
            continue;
        }
        for (const Entry& entry : document.entries(node)) {
            const std::string_view key = document.text(entry.key);
            if (key == "enum" &&
                document.kind(entry.value) == NodeKind::SCALAR) {
                names.emplace(document.text(entry.value));
            } else if (node != device || key != "enums") {
                stack.push_back(entry.value);
            }
        }
    }
}

// Copies the entries of the map `map` of the expanded tree into the map
// being copied.
[[nodiscard]] bool copy_entries(Copier& copier, const Document& document,
                                const ScalarTypes& types, NodeId map) {
    for (const Entry& entry : document.entries(map)) {
        if (!copier.copy_key(document, types, entry.key, true) ||
            !copier.copy(document, types, entry.value, true)) {
            return false;
        }
    }
    return true;
}

// Copies the tables of `names` from enums.yaml as entries of the map being
// copied.
[[nodiscard]] bool copy_tables(Copier& copier,
                               const std::set<std::string, std::less<>>& names,
                               const EnumTables& tables) {
    for (const std::string& name : names) {
        const EnumTable& table = tables.find(name)->second;
        const CheckedFile& file = *table.file;
        if (!copier.copy_key(*file.document, *file.types, table.table.key,
                             false) ||
            !copier.copy(*file.document, *file.types, table.table.value,
                         false)) {
            return false;
        }
    }
    return true;
}

// A device, its points' enumerations made its own (13.3): each table of
// enums.yaml that a point names and the device's `enums` lacks is added to
// the device's `enums`, which is made if it has none, so that a driver finds
// every enumeration in its own file. Fails for a name in neither place,
// which validation refuses (CF-310).
[[nodiscard]] bool copy_device(Copier& copier, const ExpandedTree& tree,
                               NodeId device, const EnumTables& tables) {
    const Document& document = tree.document;
    std::set<std::string, std::less<>> needed;
    named_enums(document, device, needed);
    const std::optional<NodeId> own = document.find(device, "enums");
    if (own && document.kind(*own) == NodeKind::MAP) {
        for (const Entry& entry : document.entries(*own)) {
            needed.erase(std::string(document.text(entry.key)));
        }
    }
    for (const std::string& name : needed) {
        if (!tables.contains(name)) {
            return false;
        }
    }
    if (!copier.begin_map(document, tree.types, device, true)) {
        return false;
    }
    bool added = needed.empty();
    for (const Entry& entry : document.entries(device)) {
        if (!copier.copy_key(document, tree.types, entry.key, true)) {
            return false;
        }
        const bool tables_here = document.text(entry.key) == "enums" &&
                                 document.kind(entry.value) == NodeKind::MAP;
        if (!tables_here) {
            if (!copier.copy(document, tree.types, entry.value, true)) {
                return false;
            }
            continue;
        }
        if (!copier.begin_map(document, tree.types, entry.value, true) ||
            !copy_entries(copier, document, tree.types, entry.value) ||
            !copy_tables(copier, needed, tables) || !copier.end_map()) {
            return false;
        }
        added = true;
    }
    if (!added) {
        // No `enums` of its own: the key and map of enums.yaml stand for it.
        const EnumTable& first = tables.find(*needed.begin())->second;
        const CheckedFile& file = *first.file;
        if (!copier.copy_key(*file.document, *file.types, first.enums.key,
                             false) ||
            !copier.begin_map(*file.document, *file.types, first.enums.value,
                              false) ||
            !copy_tables(copier, needed, tables) || !copier.end_map()) {
            return false;
        }
    }
    return copier.end_map();
}

// A channel, each of its devices by `copy_device`.
[[nodiscard]] bool copy_channel(Copier& copier, const ExpandedTree& tree,
                                NodeId channel, const EnumTables& tables) {
    const Document& document = tree.document;
    if (!copier.begin_map(document, tree.types, channel, true)) {
        return false;
    }
    for (const Entry& entry : document.entries(channel)) {
        if (!copier.copy_key(document, tree.types, entry.key, true)) {
            return false;
        }
        if (document.text(entry.key) != "devices" ||
            document.kind(entry.value) != NodeKind::SEQUENCE) {
            if (!copier.copy(document, tree.types, entry.value, true)) {
                return false;
            }
            continue;
        }
        if (!copier.begin_sequence(document, tree.types, entry.value, true)) {
            return false;
        }
        for (const NodeId device : document.items(entry.value)) {
            if (!copy_device(copier, tree, device, tables)) {
                return false;
            }
        }
        if (!copier.end_sequence()) {
            return false;
        }
    }
    return copier.end_map();
}

// The outputs of the process, each with its fail-safe actions and its
// authority, appended to the root map being copied.
[[nodiscard]] Status copy_outputs(Copier& copier,
                                  std::span<const Output> outputs,
                                  const ProcessParts& parts,
                                  std::vector<FailSafeActions>& fail_safe,
                                  std::vector<OutputAuthority>& authority) {
    if (outputs.empty()) {
        return {};
    }
    // The `outputs` key and sequence of the first outputs file stand for
    // the outputs of every file.
    const Document& first = *outputs.front().file->document;
    const std::optional<Entry> entry = root_entry(first, "outputs");
    if (!entry ||
        !copier.copy_key(first, *outputs.front().file->types, entry->key,
                         false) ||
        !copier.begin_sequence(first, entry->value)) {
        return COPY_FAILED;
    }
    for (const Output& output : outputs) {
        if (!copier.copy(*output.file->document, *output.file->types,
                         output.node, false)) {
            return COPY_FAILED;
        }
        fail_safe.push_back(output.fail_safe);
        const Reader reader(*output.file->document);
        Result<OutputAuthority> resolved =
            output_authority(output.fail_safe.output,
                             reader.text_of(output.node, "area"), *parts.areas);
        if (!resolved.ok()) {
            return resolved.status();
        }
        authority.push_back(std::move(resolved).value());
    }
    return copier.end_sequence() ? Status() : COPY_FAILED;
}

Result<ExpandedConfig> build_one(const ExpandedTree& tree,
                                 std::string_view protocol,
                                 std::span<const Output> outputs,
                                 const ProcessParts& parts,
                                 const ExpandedHeader& header) {
    const Document& document = tree.document;
    const std::optional<Entry> channels = root_entry(document, "channels");
    if (!channels) {
        return COPY_FAILED;
    }
    Copier copier(tree);
    if (!copier.begin_map(document, document.root()) ||
        !copier.copy_key(document, tree.types, channels->key, false) ||
        !copier.begin_sequence(document, channels->value)) {
        return COPY_FAILED;
    }
    const Reader reader(document);
    for (const NodeId channel : document.items(channels->value)) {
        if (reader.text_of(channel, "protocol") == protocol &&
            !copy_channel(copier, tree, channel, *parts.enums)) {
            return COPY_FAILED;
        }
    }
    if (!copier.end_sequence()) {
        return COPY_FAILED;
    }
    std::vector<FailSafeActions> fail_safe;
    std::vector<OutputAuthority> authority;
    if (const Status status =
            copy_outputs(copier, outputs, parts, fail_safe, authority);
        !status.ok()) {
        return status;
    }
    if (!copier.end_map()) {
        return COPY_FAILED;
    }
    for (const OutputAuthority& entry : authority) {
        if (!copier.keep_file(entry.at.file)) {
            return COPY_FAILED;
        }
    }
    std::optional<ExpandedTree> copied = copier.finish();
    if (!copied) {
        return COPY_FAILED;
    }
    std::string process = process_of(protocol);
    Result<ProcessSettings> settings =
        process_settings_of(parts.files, process);
    if (!settings.ok()) {
        return settings.status();
    }
    std::vector<std::string> sources = sources_of(parts.queues, process);
    return ExpandedConfig{.process = std::move(process),
                          .writer = header.writer,
                          .config_id = header.config_id,
                          .config_hash = header.config_hash,
                          .secrets = {},
                          .tree = std::move(*copied),
                          .fail_safe = std::move(fail_safe),
                          .authority = std::move(authority),
                          .sources = std::move(sources),
                          .process_settings = std::move(settings).value()};
}

// The location of the root of system.yaml, where CF-1016 stands.
[[nodiscard]] Location system_location(std::span<const CheckedFile> files) {
    for (const CheckedFile& file : files) {
        if (file.source->path_class.type == FileType::SYSTEM) {
            return file.document->location(file.document->root());
        }
    }
    return Location{.file = "system.yaml", .line = 1, .column = 1};
}

}  // namespace

namespace {

constexpr Status UNREADABLE_BOOLEAN{
    StatusCode::INTERNAL,
    "an area's authority holds a boolean that validation did not refuse"};
constexpr Status UNKNOWN_AREA{
    StatusCode::INTERNAL,
    "an output names an area that validation did not refuse"};

// A boolean of the tree as "true" or "false"; nothing for another text.
[[nodiscard]] std::optional<std::string> bool_text(std::string_view text) {
    const std::optional<bool> value = parse_boolean(text);
    if (!value) {
        return std::nullopt;
    }
    return std::string(*value ? "true" : "false");
}

}  // namespace

Result<AreaAuthorities> area_authorities(
    std::span<const Document* const> areas) {
    AreaAuthorities out;
    for (const Document* document : areas) {
        const Reader reader(*document);
        for (const Entry& area : reader.entries(document->root(), "areas")) {
            AreaAuthority authority{
                .local_blocks_auto = std::string(defaults::LOCAL_BLOCKS_AUTO),
                .panel_input = {},
                .panel_active = {},
                .at = document->location(area.key)};
            const std::optional<NodeId> map =
                reader.child(area.value, "authority");
            if (const std::optional<NodeId> blocks =
                    map ? reader.scalar(*map, "local_blocks_auto")
                        : std::nullopt) {
                std::optional<std::string> text =
                    bool_text(document->text(*blocks));
                if (!text) {
                    return UNREADABLE_BOOLEAN;
                }
                authority.local_blocks_auto = std::move(*text);
            }
            if (const std::optional<NodeId> panel =
                    map ? reader.child(*map, "local_panel") : std::nullopt) {
                std::optional<std::string> active =
                    bool_text(reader.text_of(*panel, "active"));
                if (!active) {
                    return UNREADABLE_BOOLEAN;
                }
                authority.panel_input = reader.text_of(*panel, "input");
                authority.panel_active = std::move(*active);
            }
            out.insert_or_assign(std::string(document->text(area.key)),
                                 std::move(authority));
        }
    }
    return out;
}

Result<OutputAuthority> output_authority(std::string output,
                                         std::string_view area,
                                         const AreaAuthorities& areas) {
    const auto found = areas.find(area);
    if (found == areas.end()) {
        return UNKNOWN_AREA;
    }
    return OutputAuthority{.output = std::move(output),
                           .area = std::string(area),
                           .local_blocks_auto = found->second.local_blocks_auto,
                           .panel_input = found->second.panel_input,
                           .panel_active = found->second.panel_active,
                           .at = found->second.at};
}

Result<std::vector<ExpandedConfig>> build_expanded_configs(
    const TagNames& tags, const ExpandedTree& tree,
    std::span<const CheckedFile> files,
    std::span<const scada::tag::QueueDefinition> queues,
    const ExpandedHeader& header) {
    std::vector<const Document*> areas_files;
    for (const CheckedFile& file : files) {
        if (file.source->path_class.type == FileType::AREAS) {
            areas_files.push_back(file.document);
        }
    }
    const Result<AreaAuthorities> resolved = area_authorities(areas_files);
    if (!resolved.ok()) {
        return resolved.status();
    }
    const AreaAuthorities& areas = resolved.value();
    const EnumTables enums = enum_tables(files);
    const ProcessParts parts{
        .files = files, .queues = queues, .areas = &areas, .enums = &enums};
    std::set<std::string, std::less<>> protocols;
    const Reader reader(tree.document);
    for (const NodeId channel :
         reader.items(tree.document.root(), "channels")) {
        protocols.emplace(reader.text_of(channel, "protocol"));
    }
    const auto outputs = outputs_by_process(tags, tree, files);
    std::map<std::string, ExpandedConfig, std::less<>> by_process;
    for (const std::string& protocol : protocols) {
        const auto found = outputs.find(process_of(protocol));
        const std::span<const Output> own =
            found == outputs.end() ? std::span<const Output>()
                                   : std::span<const Output>(found->second);
        Result<ExpandedConfig> config =
            build_one(tree, protocol, own, parts, header);
        if (!config.ok()) {
            return config.status();
        }
        std::string process = config.value().process;
        by_process.emplace(std::move(process), std::move(config).value());
    }
    std::vector<ExpandedConfig> out;
    out.reserve(by_process.size());
    for (auto& [process, config] : by_process) {
        out.push_back(std::move(config));
    }
    return out;
}

Result<std::vector<ExpandedText>> write_expanded_files(
    std::span<const ExpandedConfig> configs, const ExpandedFileLimits& limits,
    std::span<const CheckedFile> files, Diagnostics& diagnostics) {
    std::vector<ExpandedText> out;
    const auto refuse = [&](const ExpandedConfig& config, std::size_t n,
                            std::string_view unit, std::size_t limit) {
        diagnostics.error(CF_EXPANDED_LIMIT, system_location(files),
                          "process " + config.process +
                              ": the expanded configuration has " +
                              std::to_string(n) + " " + std::string(unit) +
                              ", the limit is " + std::to_string(limit));
    };
    for (const ExpandedConfig& config : configs) {
        const ExpandedMeasure size = measure(config);
        if (size.nodes > limits.nodes) {
            refuse(config, size.nodes, "nodes", limits.nodes);
            continue;
        }
        if (size.depth > limits.depth) {
            refuse(config, size.depth, "levels", limits.depth);
            continue;
        }
        // The header's tables: no valid tree passes them (CF-1002 bounds
        // the devices, CF-1001 the outputs, 1.3 the files), so these are
        // guards that only a test reaches.
        if (config.tree.document.files().size() > limits.files) {
            refuse(config, config.tree.document.files().size(), "files",
                   limits.files);
            continue;
        }
        if (config.tree.instances.size() > limits.instances) {
            refuse(config, config.tree.instances.size(), "instances",
                   limits.instances);
            continue;
        }
        if (config.fail_safe.size() > limits.outputs) {
            refuse(config, config.fail_safe.size(), "outputs", limits.outputs);
            continue;
        }
        // Written up to the size limit and no further (13.3): the text of
        // a file over it is never held whole.
        Result<std::string> text = write_expanded_config(config, limits.bytes);
        if (!text.ok() && text.status().code() == StatusCode::OUT_OF_RANGE) {
            diagnostics.error(CF_EXPANDED_LIMIT, system_location(files),
                              "process " + config.process +
                                  ": the expanded configuration has more "
                                  "than " +
                                  std::to_string(limits.bytes) +
                                  " bytes, the limit is " +
                                  std::to_string(limits.bytes));
            continue;
        }
        if (!text.ok()) {
            return text.status().code() == StatusCode::RESOURCE_EXHAUSTED
                       ? text.status()
                       : Status(StatusCode::INTERNAL,
                                "an expanded configuration cannot be written");
        }
        out.push_back(ExpandedText{.process = config.process,
                                   .text = std::move(text).value()});
    }
    return out;
}

}  // namespace scada::conf
