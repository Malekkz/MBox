// Stage 5 on run-time expressions (decision D-117). Virtual tags are typed
// first, in the order their inputs need, so that every later expression
// reads their derived types; a cycle among them is reported once and its
// tags stay of unknown type, which ends the checks of what reads them
// without a second error.

#include "runtime_expressions.h"

#include "expression_site.h"
#include "expression_types.h"
#include "grouped_errors.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/expression.h"
#include "scada/conf/name_pattern.h"
#include "scada/conf/node.h"
#include "scada/conf/references.h"
#include "scada/conf/scalar.h"
#include "scada/conf/tree.h"
#include "scada/conf/validate.h"
#include "tag_names.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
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

constexpr std::uint16_t CF_SIZE_LIMIT = 113;
constexpr std::uint16_t CF_NO_SUCH_NAME = 310;
// A reference or literal that reads as something else than the tag of the
// same name (D-371).
constexpr std::uint16_t CW_MISREAD_NAME = 531;
constexpr std::uint16_t CF_TYPE_MISMATCH = 523;
constexpr std::uint16_t CF_CYCLE = 525;
constexpr std::uint16_t CF_DERIVED_TYPE = 527;

// The tasks that exist without `control/tasks.yaml` (9.1), in ms.
constexpr std::int64_t FAST_MS = 10;
constexpr std::int64_t NORMAL_MS = 100;
constexpr std::int64_t SLOW_MS = 1000;

// The task of a virtual tag or an interlock without `task` (5.1, 7.3).
constexpr std::string_view DEFAULT_TASK = "normal";

// The bytes of text the kept summaries and results hold at most (S-1 of the
// delta check of #163): the pattern texts and the names and messages they
// keep. Past it, a pattern is resolved, and a text checked, at each use.
constexpr std::size_t MAX_KEPT_BYTES = std::size_t{16} << 20U;

// How a tag of `value_type` (4.7) is read: UINT64 as INT (5.6); a virtual
// tag not typed yet has none.
TagRead read_of(std::string_view value_type) {
    if (value_type.empty()) {
        return TagRead::UNKNOWN;
    }
    if (value_type == "bool") {
        return TagRead::BOOL;
    }
    if (value_type == "string") {
        return TagRead::STRING;
    }
    if (value_type == "float64") {
        return TagRead::REAL;
    }
    return TagRead::INT;
}

// The value type a virtual tag derives from its expression (5.6): BOOL
// gives bool, INT int64, REAL float64, TIME int64 milliseconds.
// A constant, as TagNames holds a view of it (D-116).
std::string_view derived_value_type(ValueType type) {
    switch (type) {
        case ValueType::BOOL:
            return "bool";
        case ValueType::REAL:
            return "float64";
        default:
            return "int64";
    }
}

// The bytes of a name pattern before its first wildcard: every name it
// matches starts with them.
std::size_t prefix_of(std::string_view pattern) {
    return std::min(pattern.find_first_of("*?"), pattern.size());
}

// The scalar at `key` of `map` in `document`, or nothing.
std::optional<NodeId> scalar_at(const Document& document, NodeId map,
                                std::string_view key) {
    if (document.kind(map) != NodeKind::MAP) {
        return std::nullopt;
    }
    const std::optional<NodeId> node = document.find(map, key);
    if (!node || document.kind(*node) != NodeKind::SCALAR) {
        return std::nullopt;
    }
    return node;
}

std::string text_at(const Document& document, NodeId map,
                    std::string_view key) {
    const std::optional<NodeId> node = scalar_at(document, map, key);
    return node ? std::string(document.text(*node)) : std::string();
}

// As `text_at`, a view into `document`.
std::string_view view_at(const Document& document, NodeId map,
                         std::string_view key) {
    const std::optional<NodeId> node = scalar_at(document, map, key);
    return node ? document.text(*node) : std::string_view();
}

// The items of the sequence at `key` of `map`; none if it is not one.
std::span<const NodeId> items_at(const Document& document, NodeId map,
                                 std::string_view key) {
    if (document.kind(map) != NodeKind::MAP) {
        return {};
    }
    const std::optional<NodeId> node = document.find(map, key);
    if (!node || document.kind(*node) != NodeKind::SEQUENCE) {
        return {};
    }
    return document.items(*node);
}

// One run-time expression where it stands.
struct Site {
    const Document* document = nullptr;
    NodeId scalar = 0;
    // The task that runs it, empty where none does (an alarm): a view into
    // the document, or DEFAULT_TASK.
    std::string_view task;
    // Its result must be BOOL: an alarm's `expr`, `suppress_when`, an
    // interlock's `condition`.
    bool needs_bool = false;
    // An alarm's `expr` or `suppress_when`, set by `check_alarm` only: the
    // window of a time function is an alarm's (D-397), whatever the task.
    bool alarm = false;
    // In the expanded tree: the device that holds it, and the note's detail.
    bool expanded = false;
    std::string device;
    std::string detail;
};

// What checking one expression found: its error, if any, and its warnings
// (CW-531), kept together for the next site of the same text.
struct Checked {
    std::optional<TypeError> error;
    std::vector<TypeError> warnings;
};

// A virtual tag or an interlock: a vertex of the graph of what reads what
// (an interlock is evaluated "like a virtual tag", 7.3; R1 of the review
// of #163).
struct Named {
    std::string name;
    const CheckedFile* file = nullptr;
    NodeId name_node = 0;
    bool is_virtual = true;
    std::optional<NodeId> value_type;
    Site site;
    // The vertices it reads: a virtual tag or an interlock by index, a
    // pattern by its own vertex; sorted.
    std::vector<std::size_t> inputs;
    // The task that evaluates it, given or `normal` (5.1, 7.3).
    std::string_view task;
};

// What the tags a pattern matches are, for the task rules (D-125).
struct PatternInputs {
    std::string slowest;
    InputClass slowest_class;
    std::string driver_tag;
    std::string driver;
    // What the first virtual tag it matches, in name order, reaches
    // through the virtual tags it reads; found in the same walk (N1 of the
    // delta check of #189).
    std::string reach_tag;
    std::string reach_driver;
};

// The driver-owned tag a vertex reaches and its driver; empty for none.
struct Reach {
    std::string tag;
    std::string driver;
};

// A distinct name pattern that a virtual tag or an interlock reads: a
// vertex whose inputs are the names it matches, walked when needed from
// the sorted names, never stored (M1 of the review of #163).
struct Pattern {
    std::string text;
    std::size_t prefix = 0;  // the bytes before its first wildcard
};

// Tarjan's strongly connected components, iteratively (no recursion: a
// tree may hold many virtual tags). Each component is complete before any
// that reads it, so the virtual tags are typed in the order their inputs
// need. `next(node, cursor)` gives a node's next input, from a cursor that
// starts at 0, or nothing past the last: inputs may be made as they are
// walked.
class Components {
public:
    using Next =
        std::function<std::optional<std::size_t>(std::size_t, std::size_t&)>;

    Components(std::size_t size, Next next)
        : next_input_(std::move(next)),
          index_(size, UNSEEN),
          low_(size, 0),
          on_stack_(size, false) {}

    std::vector<std::vector<std::size_t>> run() {
        for (std::size_t start = 0; start < index_.size(); ++start) {
            if (index_[start] == UNSEEN) {
                walk_from(start);
            }
        }
        return std::move(out_);
    }

private:
    static constexpr std::size_t UNSEEN =
        std::numeric_limits<std::size_t>::max();

    void walk_from(std::size_t start) {
        walk_.emplace_back(start, 0);
        while (!walk_.empty()) {
            auto& [node, cursor] = walk_.back();
            if (index_[node] == UNSEEN) {
                open(node);
            }
            if (const std::optional<std::size_t> next =
                    next_input_(node, cursor)) {
                const std::size_t input = *next;
                if (index_[input] == UNSEEN) {
                    walk_.emplace_back(input, 0);
                } else if (on_stack_[input]) {
                    low_[node] = std::min(low_[node], index_[input]);
                }
                continue;
            }
            close(node);
        }
    }

    void open(std::size_t node) {
        index_[node] = low_[node] = next_++;
        stack_.push_back(node);
        on_stack_[node] = true;
    }

    void close(std::size_t done) {
        walk_.pop_back();
        if (!walk_.empty()) {
            const std::size_t parent = walk_.back().first;
            low_[parent] = std::min(low_[parent], low_[done]);
        }
        if (low_[done] != index_[done]) {
            return;
        }
        std::vector<std::size_t> component;
        std::size_t member = UNSEEN;
        while (member != done) {
            member = stack_.back();
            stack_.pop_back();
            on_stack_[member] = false;
            component.push_back(member);
        }
        std::ranges::sort(component);
        out_.push_back(std::move(component));
    }

    Next next_input_;
    std::vector<std::size_t> index_;
    std::vector<std::size_t> low_;
    std::vector<bool> on_stack_;
    std::vector<std::size_t> stack_;
    // The walk: a node and the cursor of its next input.
    std::vector<std::pair<std::size_t, std::size_t>> walk_;
    std::vector<std::vector<std::size_t>> out_;
    std::size_t next_ = 0;
};

class Checker {
public:
    Checker(TagNames& tags, const ExpandedTree& tree,
            std::span<const CheckedFile> files, Diagnostics& diagnostics,
            std::size_t kept, std::uint64_t pattern_work, RunTimeCounts* counts,
            TaskInputs* task_inputs)
        : tags_(&tags),
          tree_(&tree),
          files_(files),
          diagnostics_(&diagnostics),
          kept_(kept),
          pattern_budget_(pattern_work),
          counts_out_(counts),
          task_inputs_(task_inputs),
          grouped_(MAX_KEPT_ERRORS) {}

    void run() {
        // Past `limits.max_tags` the tags are not whole (CF-1001): nothing
        // is looked up, as for the references of D-116 (M4 of the review).
        if (!tags_->complete()) {
            return;
        }
        read_tasks();
        collect_named();
        type_virtuals();
        for (const CheckedFile& file : files_) {
            check_file(file);
        }
        check_expanded();
        export_inputs();
        grouped_.flush(*diagnostics_);
        if (counts_out_ != nullptr) {
            *counts_out_ = counts_;
        }
    }

private:
    // --- The inputs of the task rules (D-125) ------------------------------

    // Counts tag `name` among what `inputs` reads.
    void note_input(PatternInputs& inputs, std::string_view name,
                    const TagInfo& info) const {
        if (task_inputs_ == nullptr || !task_inputs_->classify) {
            return;
        }
        InputClass read = task_inputs_->classify(name, info);
        if (read.poll_ms > inputs.slowest_class.poll_ms) {
            inputs.slowest = std::string(name);
            inputs.slowest_class = read;
        }
        if (!read.driver.empty() && inputs.driver_tag.empty()) {
            inputs.driver_tag = std::string(name);
            inputs.driver = std::move(read.driver);
        }
    }

    [[nodiscard]] static std::size_t bytes_of(const PatternInputs& inputs) {
        return inputs.slowest.size() + inputs.driver_tag.size() +
               inputs.driver.size() + inputs.slowest_class.poll_text.size() +
               inputs.reach_tag.size() + inputs.reach_driver.size();
    }

    // Notes what matched tag `name` reaches, if it is the first virtual
    // tag that reaches one. `cursor` walks `names_` beside the tags, which
    // are walked in the same name order.
    void note_reach(PatternInputs& inputs, std::string_view name,
                    std::size_t& cursor) const {
        if (task_inputs_ == nullptr || !inputs.reach_tag.empty()) {
            return;
        }
        while (cursor < names_.size() && names_[cursor].first < name) {
            ++cursor;
        }
        if (cursor < names_.size() && names_[cursor].first == name) {
            const Reach& reach = reach_[names_[cursor].second];
            inputs.reach_tag = reach.tag;
            inputs.reach_driver = reach.driver;
        }
    }

    // Adds what `pattern` matches to `inputs`: from the summary kept, else
    // from a walk of its own, counted in the budget as any walk past the
    // kept summaries is.
    void add_pattern(PatternInputs& inputs, std::string_view pattern) {
        const auto kept = pattern_inputs_.find(pattern);
        const PatternInputs* matched = nullptr;
        if (kept != pattern_inputs_.end()) {
            matched = &kept->second;
        } else {
            matches_.erase(std::string(pattern));
            static_cast<void>(matching(pattern));
            matched = &last_inputs_;
        }
        if (matched->slowest_class.poll_ms > inputs.slowest_class.poll_ms) {
            inputs.slowest = matched->slowest;
            inputs.slowest_class = matched->slowest_class;
        }
        if (inputs.driver_tag.empty() && !matched->driver_tag.empty()) {
            inputs.driver_tag = matched->driver_tag;
            inputs.driver = matched->driver;
        }
        pattern_reach_.insert_or_assign(
            std::string(pattern),
            Reach{.tag = matched->reach_tag, .driver = matched->reach_driver});
    }

    // Adds tag `name` to `inputs`, if it is one.
    void add_name(PatternInputs& inputs, std::string_view name) const {
        if (const std::optional<TagInfo> info = tags_->find(name)) {
            note_input(inputs, name, *info);
        }
    }

    // Adds what one node of an expression reads: a tag, its `.quality` or
    // `.age` reading the tag, or the tags a pattern matches.
    void add_node(PatternInputs& inputs, const ExprNode& node) {
        if (node.op == ExprOp::REFERENCE) {
            add_name(inputs, node.text);
            for (const std::string_view suffix : {".quality", ".age"}) {
                if (node.text.ends_with(suffix)) {
                    add_name(inputs, std::string_view(node.text).substr(
                                         0, node.text.size() - suffix.size()));
                }
            }
        } else if (node.op == ExprOp::PATTERN) {
            if (is_name_pattern(node.text)) {
                add_pattern(inputs, node.text);
            } else {
                add_name(inputs, node.text);
            }
        }
    }

    // What each virtual tag and interlock reads (ruling T1 of D-125), in
    // the order they are defined: a virtual tag's as it is typed (below),
    // an interlock's here.
    void export_inputs() {
        if (task_inputs_ == nullptr) {
            return;
        }
        for (std::size_t index = 0; index < named_.size(); ++index) {
            if (over_budget_) {
                break;
            }
            std::optional<ExpressionInputs>& exported = exported_[index];
            if (!exported.has_value()) {
                if (const std::optional<Expression> tree =
                        tree_of(named_[index])) {
                    exported = export_vertex(index, *tree);
                }
            }
            if (exported.has_value()) {
                task_inputs_->expressions.push_back(std::move(*exported));
            }
        }
        task_inputs_->whole = !over_budget_;
    }

    // What vertex `index` reads, and the first driver-owned tag it reaches
    // (ruling T2 of D-125): its own first driver-owned input, else what the
    // first virtual tag or pattern it reads reaches, in the order of its
    // inputs. Every input is exported before what reads it, in the order
    // of the components of the graph. A vertex of a cycle (CF-525) follows
    // nothing, and no reader follows it; nor does any reader follow an
    // interlock.
    ExpressionInputs export_vertex(std::size_t index, const Expression& tree) {
        const Named& vertex = named_[index];
        // A pattern walked again is charged to the budget, and a CF-113 is
        // placed at the expression it is read for.
        place_at(*vertex.site.document, vertex.site.scalar);
        pattern_reach_.clear();
        PatternInputs inputs;
        for (const ExprNode& node : tree.nodes) {
            add_node(inputs, node);
        }
        const bool follows = !in_cycle_[index];
        for (const std::size_t input : vertex.inputs) {
            if (!follows || !inputs.driver_tag.empty()) {
                break;
            }
            Reach reach;
            if (input < named_.size()) {
                reach = reach_[input];
            } else if (!in_cycle_[input]) {
                const auto found =
                    pattern_reach_.find(patterns_[input - named_.size()].text);
                if (found != pattern_reach_.end()) {
                    reach = found->second;
                }
            }
            if (!reach.tag.empty()) {
                inputs.driver_tag = std::move(reach.tag);
                inputs.driver = std::move(reach.driver);
            }
        }
        if (follows && vertex.is_virtual) {
            reach_[index] =
                Reach{.tag = inputs.driver_tag, .driver = inputs.driver};
        }
        return ExpressionInputs{
            .name = vertex.name,
            .is_virtual = vertex.is_virtual,
            .task = std::string(vertex.task),
            .document = vertex.site.document,
            .at = vertex.site.scalar,
            .slowest = std::move(inputs.slowest),
            .slowest_class = std::move(inputs.slowest_class),
            .driver_tag = std::move(inputs.driver_tag),
            .driver = std::move(inputs.driver)};
    }

    // --- Tasks --------------------------------------------------------------

    void read_tasks() {
        periods_ = {
            {"fast", FAST_MS}, {"normal", NORMAL_MS}, {"slow", SLOW_MS}};
        for (const CheckedFile& file : files_) {
            if (file.source->path_class.type != FileType::TASKS) {
                continue;
            }
            // A tasks file replaces the default tasks (9.1).
            periods_.clear();
            tasks_given_ = true;
            const Document& document = *file.document;
            const std::optional<NodeId> tasks =
                document.find(document.root(), "tasks");
            if (!tasks || document.kind(*tasks) != NodeKind::MAP) {
                continue;
            }
            for (const Entry& entry : document.entries(*tasks)) {
                task_names_.emplace(document.text(entry.key));
                const std::optional<std::uint64_t> period =
                    parse_duration_ms(text_at(document, entry.value, "period"));
                if (period &&
                    *period <= static_cast<std::uint64_t>(
                                   std::numeric_limits<std::int64_t>::max())) {
                    periods_.emplace(std::string(document.text(entry.key)),
                                     static_cast<std::int64_t>(*period));
                }
            }
        }
    }

    // --- What a run-time expression is checked against --------------------

    // The context of a site: its task's, and an alarm's when `check_alarm`
    // gave it (D-397).
    [[nodiscard]] RunTimeContext context_of_site(const Site& site) {
        RunTimeContext context = context_of(site.task);
        context.alarm = site.alarm;
        return context;
    }

    [[nodiscard]] RunTimeContext context_of(std::string_view task) {
        RunTimeContext context;
        context.tag = [this](std::string_view name) -> std::optional<TagRead> {
            const std::optional<TagInfo> info = tags_->find(name);
            if (!info) {
                return std::nullopt;
            }
            return read_of(info->value_type);
        };
        context.matching = [this](std::string_view pattern) {
            return matching(pattern);
        };
        if (const auto found = periods_.find(task); found != periods_.end()) {
            context.task = std::string(task);
            context.period_ms = found->second;
        }
        return context;
    }

    // How the tags `pattern` matches are read (PatternReads), found once
    // and kept: at most `kept_` patterns (65,536 by default), each a few
    // names in size, whatever
    // it matches (M2 of the review of #163). Every virtual tag a pattern
    // matches is an input of what reads it, so it is typed before the
    // pattern is first resolved, and the summary does not change.
    PatternReads matching(std::string_view pattern) {
        if (const auto kept = matches_.find(pattern); kept != matches_.end()) {
            return kept->second;
        }
        PatternReads reads;
        if (over_budget_) {
            return reads;  // not read: what checks it reports nothing
        }
        last_inputs_ = PatternInputs{};
        const std::string_view prefix = pattern.substr(0, prefix_of(pattern));
        std::size_t cursor = static_cast<std::size_t>(
            std::ranges::lower_bound(
                names_, prefix, {},
                &std::pair<std::string_view, std::size_t>::first) -
            names_.begin());
        tags_->each_with_prefix(
            prefix, [this, &reads, &cursor, pattern](std::string_view name,
                                                     const TagInfo& info) {
                ++counts_.comparisons;
                std::uint64_t steps = 0;
                const bool matched = matches_name_pattern(pattern, name, steps);
                if (!spend(RUN_TIME_NAME_WORK + steps)) {
                    return false;  // past the budget: stop at once
                }
                if (matched) {
                    add_read(reads, name, read_of(info.value_type));
                    note_input(last_inputs_, name, info);
                    note_reach(last_inputs_, name, cursor);
                }
                return true;
            });
        if (over_budget_) {
            return reads;  // not read: what checks it reports nothing
        }
        if (task_inputs_ != nullptr && matches_.size() < kept_ &&
            keep_bytes(bytes_of(last_inputs_))) {
            pattern_inputs_.emplace(std::string(pattern), last_inputs_);
        }
        const std::size_t bytes =
            pattern.size() + reads.first_odd.size() + reads.first_bool.size();
        if (matches_.size() < kept_ && keep_bytes(bytes)) {
            matches_.emplace(std::string(pattern), reads);
            counts_.kept_patterns = matches_.size();
        }
        return reads;
    }

    // True if `bytes` more of text may be kept (MAX_KEPT_BYTES), and counts
    // them.
    bool keep_bytes(std::size_t bytes) {
        if (bytes > MAX_KEPT_BYTES - counts_.kept_bytes) {
            return false;
        }
        counts_.kept_bytes += bytes;
        return true;
    }

    // Counts `units` of the work of matching patterns; false past the
    // budget, which is CF-113 once, at the place being checked (item 1 of
    // the delta check of #163).
    bool spend(std::uint64_t units) {
        if (over_budget_) {
            return false;
        }
        counts_.pattern_work =
            units > std::numeric_limits<std::uint64_t>::max() -
                        counts_.pattern_work
                ? std::numeric_limits<std::uint64_t>::max()
                : counts_.pattern_work + units;
        if (counts_.pattern_work <= pattern_budget_) {
            return true;
        }
        over_budget_ = true;
        diagnostics_->error(
            CF_SIZE_LIMIT,
            place_document_ == nullptr ? Location{}
                                       : place_document_->location(place_node_),
            "the pattern matching of run-time expressions exceeds its limit "
            "of " +
                std::to_string(pattern_budget_) + " units");
        return false;
    }

    // Where CF-113 goes: what is being checked.
    void place_at(const Document& document, NodeId node) {
        place_document_ = &document;
        place_node_ = node;
    }

    // --- Virtual tags and interlocks ---------------------------------------

    void collect_named() {
        for (const CheckedFile& file : files_) {
            const FileType type = file.source->path_class.type;
            if (type == FileType::TAGS) {
                collect_virtuals(file);
            } else if (type == FileType::OUTPUTS) {
                collect_interlocks(file);
            }
        }
        // The names in order, for the inputs of a pattern; the views stay
        // valid, as `named_` no longer grows.
        names_.reserve(by_name_.size());
        for (const auto& [name, index] : by_name_) {
            names_.emplace_back(named_[index].name, index);
        }
        for (Named& vertex : named_) {
            vertex.inputs = inputs_of(vertex);
        }
    }

    void collect_virtuals(const CheckedFile& file) {
        const Document& document = *file.document;
        for (const NodeId tag : items_at(document, document.root(), "tags")) {
            const std::optional<NodeId> name = scalar_at(document, tag, "name");
            const std::optional<NodeId> expr = scalar_at(document, tag, "expr");
            if (text_at(document, tag, "type") != "virtual" || !name || !expr) {
                continue;
            }
            const std::string_view task = task_of(document, tag, *name);
            add_named(
                Named{.name = std::string(document.text(*name)),
                      .file = &file,
                      .name_node = *name,
                      .is_virtual = true,
                      .value_type = scalar_at(document, tag, "value_type"),
                      .site = Site{.document = &document,
                                   .scalar = *expr,
                                   .task = task,
                                   .needs_bool = false,
                                   .expanded = false,
                                   .device = {},
                                   .detail = {}},
                      .inputs = {},
                      .task = task});
        }
    }

    // An interlock is a vertex only for its cycles: its condition is
    // checked with the other expressions.
    void collect_interlocks(const CheckedFile& file) {
        const Document& document = *file.document;
        for (const NodeId interlock :
             items_at(document, document.root(), "interlocks")) {
            const std::optional<NodeId> name =
                scalar_at(document, interlock, "name");
            const std::optional<NodeId> condition =
                scalar_at(document, interlock, "condition");
            if (!name || !condition) {
                continue;
            }
            const std::string_view task = task_of(document, interlock, *name);
            add_named(Named{.name = std::string(document.text(*name)),
                            .file = &file,
                            .name_node = *name,
                            .is_virtual = false,
                            .value_type = std::nullopt,
                            .site = Site{.document = &document,
                                         .scalar = *condition,
                                         .task = task,
                                         .needs_bool = true,
                                         .expanded = false,
                                         .device = {},
                                         .detail = {}},
                            .inputs = {},
                            .task = task});
        }
    }

    // A vertex for the tag that defines its name: one of two of one name is
    // CF-302 (D-116), and the other is not read as this one (S3 of the
    // review of #163).
    void add_named(Named vertex) {
        const std::optional<TagInfo> info = tags_->find(vertex.name);
        if (!info || info->document != vertex.file->document ||
            info->node != vertex.name_node) {
            return;
        }
        if (by_name_.try_emplace(vertex.name, named_.size()).second) {
            named_.push_back(std::move(vertex));
        }
    }

    // The task of a virtual tag or an interlock: its `task`, else `normal`
    // (5.1, 7.3), which a tasks file without it does not have: CF-310 at
    // the name (S4 of the review of #163).
    std::string_view task_of(const Document& document, NodeId map,
                             NodeId name) {
        const std::string_view task = view_at(document, map, "task");
        if (!task.empty()) {
            return task;
        }
        if (tasks_given_ && !task_names_.contains(DEFAULT_TASK)) {
            diagnostics_->error(
                CF_NO_SUCH_NAME, document.location(name),
                "task " + quote_text(DEFAULT_TASK) + " does not exist");
        }
        return DEFAULT_TASK;
    }

    // A vertex's expression, parsed again for each use: held for every
    // vertex at once, the trees of a large tree took GiB (D-205).
    static std::optional<Expression> tree_of(const Named& vertex) {
        return parse(*vertex.site.document, vertex.site.scalar);
    }

    static std::optional<Expression> parse(const Document& document,
                                           NodeId scalar) {
        ExpressionError unused;
        return parse_expression(document.text(scalar), ExpressionKind::RUN_TIME,
                                unused);
    }

    // The vertices that `vertex`'s expression reads: virtual tags and
    // interlocks by name, with `.quality` or `.age`, or through
    // `tag("...")`, and the vertex of each distinct pattern (5.6: a cycle
    // through a pattern that matches the tag itself is one).
    [[nodiscard]] std::vector<std::size_t> inputs_of(const Named& vertex) {
        std::vector<std::size_t> inputs;
        const std::optional<Expression> tree = tree_of(vertex);
        if (!tree) {
            return inputs;
        }
        const auto add_named = [this, &inputs](std::string_view name) {
            if (const auto found = by_name_.find(name);
                found != by_name_.end()) {
                inputs.push_back(found->second);
            }
        };
        for (const ExprNode& node : tree->nodes) {
            if (node.op == ExprOp::REFERENCE) {
                add_named(node.text);
                for (const std::string_view suffix : {".quality", ".age"}) {
                    if (node.text.ends_with(suffix)) {
                        add_named(std::string_view(node.text).substr(
                            0, node.text.size() - suffix.size()));
                    }
                }
            } else if (node.op == ExprOp::PATTERN) {
                if (!is_name_pattern(node.text)) {
                    add_named(node.text);
                    continue;
                }
                const auto [entry, added] =
                    pattern_index_.try_emplace(node.text, patterns_.size());
                if (added) {
                    patterns_.push_back(Pattern{
                        .text = node.text, .prefix = prefix_of(node.text)});
                }
                inputs.push_back(named_.size() + entry->second);
            }
        }
        std::ranges::sort(inputs);
        const auto [first, last] = std::ranges::unique(inputs);
        inputs.erase(first, last);
        return inputs;
    }

    // The next input of `vertex` from `cursor`: of a virtual tag or an
    // interlock, the next it reads; of a pattern, the next name it
    // matches, from the sorted names that start with its prefix. A pattern
    // is walked once, however many read it.
    std::optional<std::size_t> next_input(std::size_t vertex,
                                          std::size_t& cursor) {
        if (vertex < named_.size()) {
            place_at(*named_[vertex].file->document, named_[vertex].name_node);
            const std::vector<std::size_t>& inputs = named_[vertex].inputs;
            if (cursor < inputs.size()) {
                return inputs[cursor++];
            }
            return std::nullopt;
        }
        const Pattern& pattern = patterns_[vertex - named_.size()];
        const std::string_view prefix =
            std::string_view(pattern.text).substr(0, pattern.prefix);
        if (cursor == 0) {
            // The cursor is one past the position of the next name.
            cursor =
                1 + static_cast<std::size_t>(
                        std::ranges::lower_bound(
                            names_, prefix, {},
                            &std::pair<std::string_view, std::size_t>::first) -
                        names_.begin());
        }
        while (!over_budget_ && cursor - 1 < names_.size() &&
               names_[cursor - 1].first.starts_with(prefix)) {
            const auto [name, index] = names_[cursor - 1];
            ++cursor;
            ++counts_.comparisons;
            std::uint64_t steps = 0;
            const bool matched =
                matches_name_pattern(pattern.text, name, steps);
            if (spend(RUN_TIME_NAME_WORK + steps) && matched) {
                return index;
            }
        }
        cursor = names_.size() + 1;
        return std::nullopt;
    }

    // Each component of the graph, complete before any that reads it (a
    // cycle is one component).
    [[nodiscard]] std::vector<std::vector<std::size_t>> components() {
        return Components(named_.size() + patterns_.size(),
                          [this](std::size_t vertex, std::size_t& cursor) {
                              return next_input(vertex, cursor);
                          })
            .run();
    }

    void type_virtuals() {
        exported_.resize(named_.size());
        reach_.resize(named_.size());
        in_cycle_.assign(named_.size() + patterns_.size(), false);
        for (const std::vector<std::size_t>& component : components()) {
            // Past the budget the graph is not whole: no cycle and no type
            // is told from it.
            if (over_budget_) {
                return;
            }
            // A component's virtual tags and interlocks, without patterns:
            // a component is sorted, so they come first.
            const auto end = std::ranges::lower_bound(component, named_.size());
            const std::span<const std::size_t> members(component.begin(), end);
            if (members.empty()) {
                continue;
            }
            const Named& first = named_[members.front()];
            const bool reads_itself =
                std::ranges::binary_search(first.inputs, members.front());
            if (component.size() > 1 || reads_itself) {
                for (const std::size_t member : component) {
                    in_cycle_[member] = true;
                }
                report_cycle(members);
                continue;
            }
            if (first.is_virtual) {
                const std::optional<Expression> tree = tree_of(first);
                if (!tree) {
                    continue;
                }
                type_virtual(first, *tree);
                // Exported now, so that the patterns its readers match
                // find what it reaches in their first walk.
                if (task_inputs_ != nullptr && !over_budget_) {
                    exported_[members.front()] =
                        export_vertex(members.front(), *tree);
                }
            }
        }
    }

    // CF-525 once for a cycle, at its first tag in the order written, also
    // for a cycle through interlocks (R1 of the review of #163); its
    // virtual tags stay of unknown type.
    void report_cycle(std::span<const std::size_t> members) {
        // The message is cut at MAX_DIAGNOSTIC_TEXT_BYTES: no name past the
        // cut is written.
        std::string names;
        for (const std::size_t member : members) {
            if (names.size() > MAX_DIAGNOSTIC_TEXT_BYTES) {
                break;
            }
            names += (names.empty() ? "" : ", ") + named_[member].name;
        }
        const Named& first = named_[members.front()];
        diagnostics_->error(CF_CYCLE,
                            first.file->document->location(first.name_node),
                            "virtual tags form a cycle: " + names);
    }

    void type_virtual(const Named& tag, const Expression& tree) {
        TypeError error;
        place_at(*tag.site.document, tag.site.scalar);
        for (const TypeError& warning :
             misreadings(tree, tag.site.document->text(tag.site.scalar))) {
            report(tag.site, warning, Severity::WARNING);
        }
        const std::optional<ValueType> type =
            run_time_type(tree, context_of(tag.site.task), error);
        if (over_budget_) {
            return;
        }
        if (!type) {
            report(tag.site, error);
            return;
        }
        const std::string_view derived = derived_value_type(*type);
        if (tag.value_type) {
            // A view into the tag file, which outlives the TagNames.
            const std::string_view given =
                tag.file->document->text(*tag.value_type);
            if (given != derived) {
                diagnostics_->error(
                    CF_DERIVED_TYPE,
                    tag.file->document->location(*tag.value_type),
                    quote_text(tag.name) + ": the expression gives " +
                        std::string(derived));
            }
            // The given type is the one its readers expect.
            tags_->set_value_type(tag.name, given);
            return;
        }
        tags_->set_value_type(tag.name, derived);
    }

    // --- The other expressions ----------------------------------------------

    void check_file(const CheckedFile& file) {
        const Document& document = *file.document;
        const NodeId root = document.root();
        switch (file.source->path_class.type) {
            case FileType::TAGS:
                for (const NodeId tag : items_at(document, root, "tags")) {
                    for (const NodeId alarm :
                         items_at(document, tag, "alarms")) {
                        check_alarm(document, alarm, {}, {});
                    }
                }
                break;
            case FileType::ALARMS:
                for (const NodeId alarm : items_at(document, root, "alarms")) {
                    check_alarm(document, alarm, {}, {});
                }
                break;
            case FileType::OUTPUTS:
                for (const NodeId interlock :
                     items_at(document, root, "interlocks")) {
                    const std::optional<NodeId> condition =
                        scalar_at(document, interlock, "condition");
                    if (!condition) {
                        continue;
                    }
                    const std::string_view task =
                        view_at(document, interlock, "task");
                    check(Site{.document = &document,
                               .scalar = *condition,
                               .task = task.empty() ? DEFAULT_TASK : task,
                               .needs_bool = true,
                               .expanded = false,
                               .device = {},
                               .detail = {}});
                }
                break;
            default:
                break;
        }
    }

    // An alarm's `expr` (of an expression alarm) and `suppress_when`: BOOL,
    // with no task (D-117: an alarm runs in no control task).
    void check_alarm(const Document& document, NodeId alarm,
                     const std::string& device, const std::string& point) {
        for (const std::string_view key : {"expr", "suppress_when"}) {
            const std::optional<NodeId> scalar =
                scalar_at(document, alarm, key);
            if (!scalar) {
                continue;
            }
            check(Site{
                .document = &document,
                .scalar = *scalar,
                .task = {},
                .needs_bool = true,
                .alarm = true,
                .expanded = &document == &tree_->document,
                .device = device,
                .detail = point.empty() ? std::string() : "point " + point});
        }
    }

    // The alarms of every point and bit of the expanded tree.
    void check_expanded() {
        const Document& document = tree_->document;
        for (const NodeId channel :
             items_at(document, document.root(), "channels")) {
            for (const NodeId device : items_at(document, channel, "devices")) {
                const std::string device_name =
                    text_at(document, device, "name");
                for (const NodeId point :
                     items_at(document, device, "points")) {
                    const std::string point_name =
                        text_at(document, point, "name");
                    for (const NodeId alarm :
                         items_at(document, point, "alarms")) {
                        check_alarm(document, alarm, device_name, point_name);
                    }
                    const std::optional<NodeId> bits =
                        document.find(point, "bits");
                    if (!bits || document.kind(*bits) != NodeKind::MAP) {
                        continue;
                    }
                    for (const Entry& entry : document.entries(*bits)) {
                        for (const NodeId alarm :
                             items_at(document, entry.value, "alarms")) {
                            check_alarm(document, alarm, device_name,
                                        point_name);
                        }
                    }
                }
            }
        }
    }

    void check(const Site& site) {
        if (over_budget_) {
            return;
        }
        const std::string_view text = site.document->text(site.scalar);
        // One template line comes back at every instance with the same
        // text, and every tag has its type: the result is kept.
        // Views into the documents, which outlive the check: a kept result
        // copies no text but its error's message.
        const std::pair<std::string_view, std::string_view> key(site.task,
                                                                text);
        if (const auto kept = results_.find(key); kept != results_.end()) {
            report_checked(site, kept->second);
            return;
        }
        place_at(*site.document, site.scalar);
        Checked checked;
        const std::optional<Expression> tree =
            parse(*site.document, site.scalar);
        // Without a tree, stage 3 refused the expression already.
        if (tree) {
            checked.error = type_of(site, *tree);
            checked.warnings = misreadings(*tree, text);
        }
        if (over_budget_) {
            return;
        }
        if (results_.size() < kept_ && keep_bytes(bytes_of(checked))) {
            results_.emplace(key, checked);
            counts_.kept_results = results_.size();
        }
        report_checked(site, checked);
    }

    // The error and the warnings of one expression, as kept.
    void report_checked(const Site& site, const Checked& checked) {
        for (const TypeError& warning : checked.warnings) {
            report(site, warning, Severity::WARNING);
        }
        if (checked.error.has_value()) {
            report(site, checked.error.value());
        }
    }

    [[nodiscard]] static std::size_t bytes_of(const Checked& checked) {
        std::size_t bytes =
            checked.error ? checked.error->message.size() : std::size_t{0};
        for (const TypeError& warning : checked.warnings) {
            bytes += warning.message.size();
        }
        return bytes;
    }

    // CW-531 (D-371): what in `tree`, the expression `text`, reads as
    // something else than an existing tag of the same name. A subtraction
    // written with no space or parenthesis, whose text is a tag's name
    // (`ps1.pump-2`); a spaced one (`a - 2`) is meant as one, since a tag
    // name holds no space. A literal word whose text, exactly as written,
    // is a tag's name (`good`); `GOOD` beside a tag `good` is not.
    [[nodiscard]] std::vector<TypeError> misreadings(
        const Expression& tree, std::string_view text) const {
        std::vector<TypeError> found;
        for (const ExprNode& node : tree.nodes) {
            const bool subtraction = node.op == ExprOp::SUBTRACT;
            const bool word =
                node.op == ExprOp::BOOLEAN || node.op == ExprOp::QUALITY;
            if ((!subtraction && !word) || node.end > text.size() ||
                node.begin >= node.end) {
                continue;
            }
            const std::string_view written =
                text.substr(node.begin, node.end - node.begin);
            if (subtraction && !is_name_text(written)) {
                continue;
            }
            if (!tags_->find(written)) {
                continue;
            }
            const std::string reading =
                subtraction ? std::string("a subtraction")
                            : "the literal " + upper_case(written);
            found.push_back(TypeError{
                .code = CW_MISREAD_NAME,
                .column = node.begin + 1,
                .message = std::string(written) + " is read as " + reading +
                           ", but tag " + std::string(written) +
                           " exists; write tag(\"" + std::string(written) +
                           "\")"});
        }
        return found;
    }

    // True if `text` holds only characters a tag name can (letters, digits,
    // `_`, `.` and `-`): no space and no parenthesis.
    [[nodiscard]] static bool is_name_text(std::string_view text) noexcept {
        return std::ranges::all_of(text, [](char chr) {
            return (chr >= 'a' && chr <= 'z') || (chr >= 'A' && chr <= 'Z') ||
                   (chr >= '0' && chr <= '9') || chr == '_' || chr == '.' ||
                   chr == '-';
        });
    }

    [[nodiscard]] static std::string upper_case(std::string_view text) {
        std::string upper(text);
        for (char& chr : upper) {
            if (chr >= 'a' && chr <= 'z') {
                chr = static_cast<char>(chr - 'a' + 'A');
            }
        }
        return upper;
    }

    // The error of the expression `tree` at `site`, or nothing if it fits.
    std::optional<TypeError> type_of(const Site& site, const Expression& tree) {
        TypeError error;
        const std::optional<ValueType> type =
            run_time_type(tree, context_of_site(site), error);
        if (!type) {
            return error;
        }
        if (site.needs_bool && *type != ValueType::BOOL) {
            return TypeError{
                .code = CF_TYPE_MISMATCH,
                .column = tree.nodes.at(tree.root).column,
                .message = "expression: the result must be BOOL, not " +
                           std::string(value_type_name(*type))};
        }
        return std::nullopt;
    }

    // `error` at its character of the expression at `site` (D-109); in the
    // expanded tree at the instance, with the template note, grouped.
    void report(const Site& site, const TypeError& error,
                Severity severity = Severity::ERROR) {
        if (error.code == 0) {
            return;
        }
        ExpressionSite place =
            expression_site(*site.document, site.scalar, error.column);
        std::string message = error.message;
        if (!site.document->verbatim(site.scalar)) {
            message += place.where;
        }
        Diagnostic diagnostic{.severity = severity,
                              .code = error.code,
                              .location = std::move(place.location),
                              .message = message,
                              .notes = {}};
        if (site.expanded) {
            const std::uint32_t instance =
                site.scalar < tree_->instance_of.size()
                    ? tree_->instance_of[site.scalar]
                    : ExpandedTree::NO_INSTANCE;
            if (instance < tree_->instances.size() &&
                tree_->instances[instance].file != diagnostic.location.file) {
                diagnostic.notes.push_back(
                    Diagnostic::Note{.kind = "template",
                                     .location = std::move(diagnostic.location),
                                     .detail = site.detail});
                diagnostic.location = tree_->instances[instance];
            }
        }
        grouped_.add(std::move(diagnostic), message, site.device,
                     *diagnostics_);
    }

    TagNames* tags_;
    const ExpandedTree* tree_;
    std::span<const CheckedFile> files_;
    Diagnostics* diagnostics_;
    // The summaries of patterns and the results of texts kept, at most.
    std::size_t kept_;
    // The work of matching patterns allowed, and whether it is spent.
    std::uint64_t pattern_budget_;
    bool over_budget_ = false;
    const Document* place_document_ = nullptr;
    NodeId place_node_ = 0;
    RunTimeCounts* counts_out_;
    TaskInputs* task_inputs_ = nullptr;
    // The inputs of each pattern kept, and of the last walked (D-125).
    std::map<std::string, PatternInputs, std::less<>> pattern_inputs_;
    PatternInputs last_inputs_;
    // By the index of a named vertex: its exported inputs until they are
    // handed over, and the driver-owned tag it reaches for its readers;
    // by vertex, whether it is in a cycle (D-125).
    std::vector<std::optional<ExpressionInputs>> exported_;
    std::vector<Reach> reach_;
    std::vector<bool> in_cycle_;
    // What each pattern read by the vertex being exported reaches.
    std::map<std::string, Reach, std::less<>> pattern_reach_;
    GroupedErrors grouped_;
    std::map<std::string, std::int64_t, std::less<>> periods_;
    std::set<std::string, std::less<>> task_names_;
    bool tasks_given_ = false;
    std::vector<Named> named_;
    std::map<std::string, std::size_t, std::less<>> by_name_;
    std::vector<std::pair<std::string_view, std::size_t>> names_;
    std::vector<Pattern> patterns_;
    std::map<std::string, std::size_t, std::less<>> pattern_index_;
    // What the tags of each pattern are read as.
    std::map<std::string, PatternReads, std::less<>> matches_;
    std::map<std::pair<std::string_view, std::string_view>, Checked> results_;
    RunTimeCounts counts_;
};

}  // namespace

void check_run_time_expressions(TagNames& tags, const ExpandedTree& tree,
                                std::span<const CheckedFile> files,
                                Diagnostics& diagnostics, std::size_t kept,
                                std::uint64_t pattern_work,
                                RunTimeCounts* counts,
                                TaskInputs* task_inputs) {
    Checker(tags, tree, files, diagnostics, kept, pattern_work, counts,
            task_inputs)
        .run();
}

}  // namespace scada::conf
