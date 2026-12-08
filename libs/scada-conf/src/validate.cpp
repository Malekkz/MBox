#include "scada/conf/validate.h"

#include "channel_rules.h"
#include "expanded_files.h"
#include "merged_points.h"
#include "modbus_rules.h"
#include "output_rules.h"
#include "point_rules.h"
#include "runtime_expressions.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/config_id.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/node.h"
#include "scada/conf/references.h"
#include "scada/conf/rules.h"
#include "scada/conf/scalar.h"
#include "scada/conf/schema.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/tree.h"
#include "scada/conf/types.h"
#include "scada/conf/yaml.h"
#include "tag_names.h"
#include "tag_rules.h"
#include "tag_set_builder.h"
#include "task_rules.h"
#include "validate_internal.h"

#include <cstdint>
#include <filesystem>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::conf {

namespace {

constexpr std::uint16_t CF_STRUCTURED_TEXT = 920;
constexpr std::uint16_t CF_FILE_NAME = 102;
constexpr std::uint16_t CF_MISSING_KEY = 202;
constexpr std::uint16_t CF_FORMAT = 211;

// The tree format this version reads (contract section 11).
constexpr std::uint64_t TREE_FORMAT = 1;

// A file that parsed in stage 2.
struct ParsedFile {
    const TreeFile* source = nullptr;
    Document document;
    // The types stage 3 gives its scalars (D-111).
    ScalarTypes types;
};

// The protocol of a template: its `protocol` key, if this version knows it.
std::string template_protocol(const Document& document) {
    const std::optional<NodeId> protocol =
        document.find(document.root(), "protocol");
    if (!protocol || document.kind(*protocol) != NodeKind::SCALAR ||
        !is_known_protocol(document.text(*protocol))) {
        return {};
    }
    return std::string(document.text(*protocol));
}

// The schema of a file: by its type, and for a channel by its protocol
// directory, for a template by its `protocol` key (section 4.1). A template
// whose `protocol` this version does not know is checked against the
// framework keys alone, with its object open, so that its protocol keys
// give no error: the unknown protocol is one error, at stage 5 (D-108).
// Empty for a file without one.
std::string schema_of(const ParsedFile& file) {
    const PathClass& path_class = file.source->path_class;
    switch (path_class.type) {
        case FileType::SYSTEM:
            return "system.schema.json";
        case FileType::AREAS:
            return "areas.schema.json";
        case FileType::ENUMS:
            return "enums.schema.json";
        case FileType::LOGGING:
            return "logging.schema.json";
        case FileType::TASKS:
            return "tasks.schema.json";
        case FileType::TAGS:
            return "tags.schema.json";
        case FileType::OUTPUTS:
            return "outputs.schema.json";
        case FileType::ALARMS:
            return "alarms.schema.json";
        case FileType::PROGRAM:
            return "program.schema.json";
        case FileType::CHANNEL:
            return path_class.protocol + ".schema.json#/$defs/channel_file";
        case FileType::TEMPLATE:
            break;
        case FileType::STRUCTURED_TEXT:
            return {};
    }
    const Document& document = file.document;
    const std::string protocol = template_protocol(document);
    if (!protocol.empty()) {
        return protocol + ".schema.json#/$defs/template";
    }
    if (document.kind(document.root()) == NodeKind::MAP &&
        document.find(document.root(), "protocol")) {
        return "template.schema.json#/$defs/template_keys";
    }
    return "template.schema.json";
}

// Rules of system.yaml that a schema cannot state (section 3).
void check_system(const Document& document, const ScalarTypes& types,
                  Diagnostics& diagnostics) {
    const NodeId root = document.root();
    if (const std::optional<NodeId> format = document.find(root, "format")) {
        const std::string text(document.text(*format));
        const std::optional<Integer> number = parse_integer(text);
        if (types.of(*format) == ScalarType::INTEGER && number &&
            (number->magnitude != TREE_FORMAT || number->negative)) {
            diagnostics.error(CF_FORMAT, document.location(*format),
                              "format " + text +
                                  " is not supported; this version reads "
                                  "format 1");
        }
    }
    // time.sync.servers is required unless time.sync.mode is none; the mode
    // defaults to ntp.
    const std::optional<NodeId> time = document.find(root, "time");
    if (!time || document.kind(*time) != NodeKind::MAP) {
        return;
    }
    const std::optional<NodeId> sync = document.find(*time, "sync");
    if (!sync) {
        diagnostics.error(CF_MISSING_KEY, document.location(*time),
                          "time needs sync");
        return;
    }
    if (document.kind(*sync) != NodeKind::MAP) {
        return;
    }
    const std::optional<NodeId> mode = document.find(*sync, "mode");
    const bool none = mode && document.text(*mode) == "none";
    if (!none && !document.find(*sync, "servers")) {
        diagnostics.error(CF_MISSING_KEY, document.location(*sync),
                          "time.sync needs servers");
    }
}

// CF-102 (section 1, at stage 3 since contract 0.6): the name key of a
// template, channel or program file must equal its file name. A missing or
// non-scalar key is the schema's error, not this one.
void check_name_key(const ParsedFile& file, Diagnostics& diagnostics) {
    const Document& document = file.document;
    const NodeId root = document.root();
    if (document.kind(root) != NodeKind::MAP) {
        return;
    }
    std::optional<NodeId> name;
    switch (file.source->path_class.type) {
        case FileType::TEMPLATE:
            name = document.find(root, "template");
            break;
        case FileType::PROGRAM:
            name = document.find(root, "program");
            break;
        case FileType::CHANNEL:
            if (const std::optional<NodeId> channel =
                    document.find(root, "channel");
                channel && document.kind(*channel) == NodeKind::MAP) {
                name = document.find(*channel, "name");
            }
            break;
        default:
            return;
    }
    if (!name || document.kind(*name) != NodeKind::SCALAR) {
        return;
    }
    const std::string text(document.text(*name));
    if (text != file.source->path_class.stem) {
        diagnostics.error(CF_FILE_NAME, document.location(*name),
                          file.source->path + ": the file name must be " +
                              quote_text(text + ".yaml"));
    }
}

// Stage 3 for one file.
void check_schema(ParsedFile& file, Diagnostics& diagnostics) {
    check_name_key(file, diagnostics);
    const std::string schema = schema_of(file);
    if (schema.empty()) {
        return;
    }
    SchemaSet::builtin().validate(file.document, file.types, schema,
                                  file.source->path, diagnostics);
    if (file.source->path_class.type == FileType::SYSTEM) {
        check_system(file.document, file.types, diagnostics);
    }
    const FileType type = file.source->path_class.type;
    std::string protocol;
    if (type == FileType::CHANNEL) {
        protocol = file.source->path_class.protocol;
    } else if (type == FileType::TEMPLATE) {
        protocol = template_protocol(file.document);
    }
    check_file_rules(file.document, file.types, type, protocol, diagnostics);
}

}  // namespace

namespace {

// Stage 6 on the tags of stage 5: the tag set into `validation`, and its
// errors into its report.
Status run_stage6(const TagNames& tags, const ExpandedTree& expanded,
                  std::span<const CheckedFile> checked, const Users& users,
                  const StageSixHooks& hooks, Validation& validation) {
    Diagnostics stage6;
    Result<std::optional<BuiltTagSet>> built =
        build_tag_set(tags, expanded, checked, users, stage6, hooks);
    if (!built.ok()) {
        return built.status();
    }
    validation.tag_set = std::move(built).value();
    stage6.move_into(validation.report);
    return {};
}

// Stage 7's files for the validation child (StageSevenHooks::on_file): one
// at a time, never kept.
Status stream_stage7_files(const TagNames& tags, const ExpandedTree& expanded,
                           std::span<const CheckedFile> checked,
                           const StageSevenHooks& stage7,
                           const ExpandedHeader& header,
                           Validation& validation) {
    if (!validation.tag_set) {
        return {StatusCode::INTERNAL, "stage 7 without a tag set"};
    }
    Result<ExpandedBuilder> builder = ExpandedBuilder::create(
        tags, expanded, checked, validation.tag_set->tag_set.queues, header);
    if (!builder.ok()) {
        return builder.status();
    }
    // Each file once, for its limits; its text goes at once.
    Diagnostics limits;
    for (const std::string& process : builder.value().processes()) {
        const Result<ExpandedConfig> config =
            builder.value().build(process, stage7.limits.bytes);
        if (!config.ok() && text_over_limit(config.status())) {
            refuse_text(process, stage7.limits, checked, limits);
            continue;
        }
        if (!config.ok()) {
            return config.status();
        }
        const Result<std::optional<std::string>> text =
            write_expanded_file(config.value(), stage7.limits, checked, limits);
        if (!text.ok()) {
            return text.status();
        }
    }
    const bool refused = limits.error_count() > 0;
    limits.move_into(validation.report);
    if (refused) {
        return {};
    }
    if (stage7.before_files) {
        if (Status status = stage7.before_files(validation); !status.ok()) {
            return status;
        }
    }
    // Again, each handed over as it is written. The same input gives the
    // same file, so none can fail its limits now.
    for (const std::string& process : builder.value().processes()) {
        const Result<ExpandedConfig> config = builder.value().build(process);
        if (!config.ok()) {
            return config.status();
        }
        Diagnostics again;
        Result<std::optional<std::string>> text = write_expanded_file(
            config.value(), stage7.second_pass_limits.value_or(stage7.limits),
            checked, again);
        if (!text.ok()) {
            return text.status();
        }
        std::optional<std::string>& written = text.value();
        if (!written) {
            return {StatusCode::INTERNAL,
                    "an expanded file passed its limits once only"};
        }
        const std::span<const std::string> names =
            config.value().tree.document.files();
        if (Status status = stage7.on_file(ExpandedFile{
                .process = process,
                .text = std::move(*written),
                .files = std::vector<std::string>(names.begin(), names.end())});
            !status.ok()) {
            return status;
        }
    }
    return {};
}

// The first part of stage 7 (D-192): the expanded file of each process,
// into `validation`, CF-1016 into its report. The check modes of the
// protocols are run on these files by `run_checks` (check_run.h).
Status run_stage7_files(const TagNames& tags, const ExpandedTree& expanded,
                        std::span<const CheckedFile> checked,
                        const StageSevenHooks& stage7, Validation& validation) {
    if (!validation.tag_set || !validation.config_id) {
        return {};
    }
    ExpandedHeader header{.writer = stage7.writer,
                          .config_id = hex_text(*validation.config_id),
                          .config_hash = std::nullopt};
    if (validation.tag_set->config_hash) {
        header.config_hash = hex_text(*validation.tag_set->config_hash);
    }
    if (stage7.on_file) {
        return stream_stage7_files(tags, expanded, checked, stage7, header,
                                   validation);
    }
    Result<std::vector<ExpandedConfig>> configs = build_expanded_configs(
        tags, expanded, checked, validation.tag_set->tag_set.queues, header);
    if (!configs.ok()) {
        return configs.status();
    }
    Diagnostics stage7_diagnostics;
    Result<std::vector<ExpandedText>> texts = write_expanded_files(
        configs.value(), stage7.limits, checked, stage7_diagnostics);
    if (!texts.ok()) {
        return texts.status();
    }
    for (ExpandedText& text : texts.value()) {
        std::vector<std::string> files;
        for (const ExpandedConfig& config : configs.value()) {
            if (config.process == text.process) {
                const std::span<const std::string> names =
                    config.tree.document.files();
                files.assign(names.begin(), names.end());
            }
        }
        validation.expanded_files.push_back(
            ExpandedFile{.process = std::move(text.process),
                         .text = std::move(text.text),
                         .files = std::move(files)});
    }
    if (stage7.keep != nullptr) {
        *stage7.keep = std::move(configs).value();
    }
    stage7_diagnostics.move_into(validation.report);
    return {};
}

// Stage 5 on `expanded`, the expanded tree of `validation`, into `stage5`;
// then stage 6, when stage 5 found no error and its tags are complete.
Status check_expanded(const ExpandedTree& expanded,
                      std::span<const CheckedFile> checked,
                      const ExpandLimits& expand_limits,
                      const SchemaSet& stage5_schemas, const Users& users,
                      const StageSixHooks& hooks, const StageSevenHooks& stage7,
                      Diagnostics& stage5, Validation& validation) {
    const TestSkips& skips = stage7.test_skips;
    TestStageWork unused_work;
    TestStageWork& work =
        stage7.test_work != nullptr ? *stage7.test_work : unused_work;
    if (!skips.merged_points) {
        const Status merged = check_merged_points(
            expanded, checked, stage5, stage5_schemas, &work.merged_points);
        if (!merged.ok()) {
            return merged;
        }
    }
    // The tags of the expanded tree and the references to them
    // (D-116, slice 7a of #100).
    TagNames tags = collect_tags(expanded, checked, stage5);
    // Virtual tags get their types from their expressions before
    // any reference reads them (D-117, slice 7b of #100).
    // What each virtual tag and interlock reads, for the task
    // rules (D-125).
    TaskInputs task_inputs{.classify = input_classifier(expanded),
                           .expressions = {},
                           .whole = true};
    check_run_time_expressions(tags, expanded, checked, stage5,
                               expand_limits.kept_run_time,
                               expand_limits.run_time_pattern_work,
                               &validation.run_time, &task_inputs);
    check_tag_references(tags, expanded, checked, stage5,
                         expand_limits.applies_to_pattern_work);
    if (!skips.stage5_rules) {
        check_tag_rules(tags, expanded, checked, stage5);
        check_point_rules(expanded, checked, stage5,
                          expand_limits.health_pattern_work, &work.rule_points);
        check_modbus_rules(expanded, stage5);
        // The channels against the limits and each other (D-123,
        // slice 7d-3 of #100).
        check_channel_rules(expanded, checked, stage5);
        // Areas, outputs and their safe states (D-124, slice 7e-1
        // of #100).
        check_output_rules(tags, expanded, checked, stage5);
        // The control tasks (D-125, slice 7e-2 of #100).
        check_task_rules(tags, expanded, checked, task_inputs, stage5);
    }
    if (skips.stages_6_and_7) {
        return {};
    }
    // Stage 6: the tag set (#101), on the tags stage 5 checked.
    if (stage5.error_count() == 0 && tags.complete()) {
        const Status stage6 =
            run_stage6(tags, expanded, checked, users, hooks, validation);
        if (!stage6.ok()) {
            return stage6;
        }
        if (passed(validation.report)) {
            const Status files =
                run_stage7_files(tags, expanded, checked, stage7, validation);
            if (!files.ok()) {
                return files;
            }
        }
    }
    return {};
}

}  // namespace

Result<Report> validate_tree(const std::filesystem::path& root,
                             const Users& users, const ScanLimits& limits) {
    Result<Validation> validation = validate_and_expand(root, users, limits);
    if (!validation.ok()) {
        return validation.status();
    }
    return std::move(validation).value().report;
}

Result<Validation> validate_and_expand(const std::filesystem::path& root,
                                       const Users& users,
                                       const ScanLimits& limits,
                                       const ExpandLimits& expand_limits) {
    return validate_and_expand_with(root, users, limits, expand_limits,
                                    SchemaSet::builtin());
}

Result<Validation> validate_and_expand(int dir, const Users& users,
                                       const ScanLimits& limits,
                                       const ExpandLimits& expand_limits) {
    return validate_and_expand_with(TreeSource{.path = nullptr, .dir = dir},
                                    users, limits, expand_limits,
                                    SchemaSet::builtin());
}

namespace {

// `validate_and_expand_with`, which may throw when memory runs out: the YAML
// parser and the containers of every stage allocate as they go.
Result<Validation> validate_unguarded(
    const TreeSource& source, const Users& users, const ScanLimits& limits,
    const ExpandLimits& expand_limits, const SchemaSet& stage5_schemas,
    const StageSixHooks& hooks, const StageSevenHooks& stage7) {
    Validation validation;
    Report& report = validation.report;
    Diagnostics stage1;
    Result<Tree> tree = source.path != nullptr
                            ? scan_tree(*source.path, stage1, limits)
                            : scan_tree(source.dir, stage1, limits);
    if (!tree.ok()) {
        return tree.status();
    }
    const bool stage1_failed = stage1.error_count() > 0;
    stage1.move_into(report);
    if (stage1_failed) {
        return validation;
    }
    // Before stage 2 frees the bytes of each file it parsed.
    validation.config_id = config_id(tree.value());

    // Stage 2: every YAML file. Structured text is not available in this
    // version: a `.st` file is refused, so that a program that is not run
    // cannot look accepted (contract 9.3).
    Diagnostics stage2;
    NodeBudget budget;
    std::vector<ParsedFile> parsed;
    for (TreeFile& file : tree.value().files) {
        if (file.path_class.type == FileType::STRUCTURED_TEXT) {
            stage2.error(CF_STRUCTURED_TEXT,
                         Location{.file = file.path, .line = 1, .column = 1},
                         "structured text is not available in this version");
            continue;
        }
        std::optional<Document> document =
            parse_yaml(file.content, file.path, stage2, {}, &budget);
        // The document holds its own text: the file's bytes are freed now,
        // so that a tree at its limits is not held twice (README, memory).
        std::string().swap(file.content);
        if (document) {
            ScalarTypes types(*document);
            parsed.push_back(ParsedFile{.source = &file,
                                        .document = std::move(*document),
                                        .types = std::move(types)});
        }
    }

    // Stage 3 checks every file that parsed, also when another did not
    // (section 1.4).
    Diagnostics stage3;
    for (ParsedFile& file : parsed) {
        check_schema(file, stage3);
    }
    const bool stage3_failed =
        stage2.error_count() > 0 || stage3.error_count() > 0;
    stage2.move_into(report);
    stage3.move_into(report);
    if (!stage3_failed) {
        std::vector<CheckedFile> checked;
        checked.reserve(parsed.size());
        for (const ParsedFile& file : parsed) {
            checked.push_back(CheckedFile{.source = file.source,
                                          .document = &file.document,
                                          .types = &file.types});
        }
        // Stage 4: templates and instances (D-114).
        Diagnostics stage4;
        validation.expanded =
            expand_tree(checked, stage4, expand_limits, &validation.expansion);
        const bool stage4_failed = stage4.error_count() > 0;
        stage4.move_into(report);
        if (!stage4_failed) {
            // Stage 5: what needs no point tags (D-113), the merged points
            // (D-115) and the tag references (D-116); the rest comes with
            // slices 7b to 7e of #100.
            Diagnostics stage5;
            check_references(checked, stage5);
            if (validation.expanded) {
                const Status expanded = check_expanded(
                    *validation.expanded, checked, expand_limits,
                    stage5_schemas, users, hooks, stage7, stage5, validation);
                if (!expanded.ok()) {
                    return expanded;
                }
            }
            stage5.move_into(report);
        }
    }
    if (!passed(report)) {
        // Section 1.4: warnings are reported only when no stage gave an
        // error.
        report.warnings.clear();
        report.warning_count = 0;
        validation.expanded.reset();
        validation.tag_set.reset();
        validation.expanded_files.clear();
    }
    return validation;
}

}  // namespace

Result<Validation> validate_and_expand_with(const std::filesystem::path& root,
                                            const Users& users,
                                            const ScanLimits& limits,
                                            const ExpandLimits& expand_limits,
                                            const SchemaSet& stage5_schemas,
                                            const StageSixHooks& hooks,
                                            const StageSevenHooks& stage7) {
    return validate_and_expand_with(TreeSource{.path = &root, .dir = -1}, users,
                                    limits, expand_limits, stage5_schemas,
                                    hooks, stage7);
}

Result<Validation> validate_and_expand_with(
    const TreeSource& source, const Users& users, const ScanLimits& limits,
    const ExpandLimits& expand_limits, const SchemaSet& stage5_schemas,
    const StageSixHooks& hooks, const StageSevenHooks& stage7) {
    // No exception leaves the library (coding standard): memory that runs
    // out in any stage, the YAML parser's included, is RESOURCE_EXHAUSTED,
    // and what was made is freed on the way out.
    try {
        return validate_unguarded(source, users, limits, expand_limits,
                                  stage5_schemas, hooks, stage7);
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "validation ran out of memory");
    } catch (const std::length_error&) {
        return Status(StatusCode::RESOURCE_EXHAUSTED,
                      "validation ran out of memory");
    }
}

}  // namespace scada::conf
