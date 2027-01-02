#include "scada/conf/expanded_config.h"

#include "scada/common/json_strings.h"
#include "scada/common/large_allocator.h"
#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expand.h"
#include "scada/conf/names.h"
#include "scada/conf/node.h"
#include "scada/conf/scalar.h"
#include "scada/conf/tree.h"
#include "scada/conf/types.h"

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

// The encoding (D-192). One JSON object, its keys in this order:
//
//   format, format_version, writer, process, config_id, config_hash (a
//   string, or null offline), secrets [names], counts [nodes, text bytes,
//   sequence items, map entries], files [paths], instances [[file, line,
//   column]], fail_safe [[output, on_shutdown, on_control_loss, after,
//   on_generation_change, failsafe_retry, failsafe_max_refusals,
//   latch_after, latch_window, latch_clear_after]],
//   authority [{output, area, local_blocks_auto, panel_input,
//   panel_active, at "<file>:<line>.<column>"}], sources [names],
//   process_settings {generation_change_limit, control_attach_grace, cpus
//   [numbers], io_priority and scan_period (both for `io` only)}, root
//   <node>
//
// Every value is a string. A node:
//   scalar or key   "<type><style>[v]<position> <text>"
//   map             ["m<position>", key, value, key, value, ...]
//   sequence        ["s<position>", item, ...]
// <type> is a letter of TYPE_LETTERS, <style> one of STYLE_LETTERS, `v`
// marks a verbatim scalar (Document::verbatim; never a key). <position> is
// `[f<file>:][i<instance>:|i-:]<line>.<column>`, decimal without leading
// zeros: the file and the instance are those of the enclosing collection
// unless given (the root gives its file; its instance is none).

namespace scada::conf {

// SCADA_CONF_VERSION is the project's version, from the build.
const std::string_view EXPANDED_WRITER = "scada-conf " SCADA_CONF_VERSION;

namespace {

constexpr std::string_view TYPE_LETTERS = "nsidbtzpex";
constexpr std::string_view STYLE_LETTERS = "PSDLF";
constexpr std::uint32_t NO_INSTANCE = ExpandedTree::NO_INSTANCE;

// Line breaks of the writer: before each entry of the header and of a
// collection down to the points of a device (the root 1, channels 2, a
// channel 3, its devices 4, a device 5, its points 6), so that a point, and
// an output's key, is a line.
constexpr std::size_t LINES_DEPTH = 6;

// The longest prefix of a node's string before its text: three letters
// and a position of two indexes and two 32-bit numbers with separators.
constexpr std::size_t MAX_NODE_PREFIX = 64;

// The fewest bytes of the file one node takes: `"nP1.1 "` and a comma, or
// `["s1.1"]`.
constexpr std::size_t MIN_NODE_BYTES = 8;

constexpr std::size_t HEX_ID_LENGTH = 64;
// The bounds of a fail-safe entry (7.2, 7.4): a tag name, `after` up to
// 10 minutes, the retry from 1 s to 60 s, 1 to 10 refusals; the latch
// (D-401) after 0 to 100 actions, its window from 1 min to 24 h, its clear
// from 0 s to 24 h.
constexpr std::size_t MAX_OUTPUT_NAME = 127;
constexpr std::uint64_t MAX_LOSS_AFTER_MS = 10ULL * 60 * 1000;
constexpr std::uint64_t MIN_RETRY_MS = 1000;
constexpr std::uint64_t MAX_RETRY_MS = 60'000;
constexpr std::uint64_t MAX_REFUSALS = 10;
constexpr std::uint64_t MAX_LATCH_AFTER = 100;
constexpr std::uint64_t DAY_MS = 24ULL * 60 * 60 * 1000;
constexpr std::uint64_t MIN_LATCH_WINDOW_MS = 60'000;
// The bounds of `process_settings` (section 3): the generation change
// limit from 1 s to 60 s, the attach grace from 0 s to 600 s, CPU numbers
// up to 4095, the I/O priority from 2 to 98.
constexpr std::uint64_t MIN_GENERATION_CHANGE_MS = 1000;
constexpr std::uint64_t MAX_GENERATION_CHANGE_MS = 60'000;
constexpr std::uint64_t MAX_ATTACH_GRACE_MS = 600'000;
constexpr std::int64_t MAX_CPU = 4095;
constexpr std::int64_t MIN_IO_PRIORITY = 2;
constexpr std::int64_t MAX_IO_PRIORITY = 98;
// The process whose settings carry `io_priority` and `scan_period`.
constexpr std::string_view IO_PROCESS = "io";
// The longest key of the header, `generation_change_limit` (23 bytes), with
// room.
constexpr std::size_t HEADER_KEY_BYTES = 24;
constexpr std::size_t MAX_WRITER_BYTES = 256;
constexpr std::size_t MAX_PROCESS_BYTES = 31;
// The digits of a uint32_t in decimal, at most.
constexpr std::size_t DECIMAL_DIGITS = 10;
constexpr std::size_t MAX_SECRET_BYTES = 64;

constexpr Status WRITE_REFUSED(StatusCode::INVALID_ARGUMENT,
                               "the expanded configuration cannot be written");
constexpr Status WRITE_TOO_LARGE(StatusCode::OUT_OF_RANGE,
                                 "the expanded file passes its size limit");
constexpr Status NO_MEMORY(StatusCode::RESOURCE_EXHAUSTED,
                           "no memory for the expanded configuration");
constexpr Status NOT_EXPANDED(StatusCode::DATA_CORRUPT,
                              "the file is not an expanded configuration");
constexpr Status OVER_LIMIT(StatusCode::OUT_OF_RANGE,
                            "the expanded file passes a limit");
constexpr Status OTHER_VERSION(StatusCode::UNSUPPORTED,
                               "the expanded file has another format version");

[[nodiscard]] char type_letter(ScalarType type) noexcept {
    return TYPE_LETTERS[static_cast<std::size_t>(type)];
}

[[nodiscard]] char style_letter(ScalarStyle style) noexcept {
    return STYLE_LETTERS[static_cast<std::size_t>(style)];
}

[[nodiscard]] bool is_hex_id(std::string_view text) noexcept {
    if (text.size() != HEX_ID_LENGTH) {
        return false;
    }
    return std::ranges::all_of(text, [](char character) {
        return (character >= '0' && character <= '9') ||
               (character >= 'a' && character <= 'f');
    });
}

// A process that loads an expanded file: `io` or `drv-<protocol>` (12.2,
// 13.3), never `drv-io`.
[[nodiscard]] bool is_loading_process(std::string_view text) noexcept {
    return text.size() <= MAX_PROCESS_BYTES &&
           (text == "io" ||
            (text.starts_with("drv-") && is_process_name(text)));
}

// A secret's name (2.6): letters, digits, `_`, `-` and `.`.
[[nodiscard]] bool is_secret_name(std::string_view text) noexcept {
    if (text.empty() || text.size() > MAX_SECRET_BYTES) {
        return false;
    }
    return std::ranges::all_of(text, [](char character) {
        return (character >= 'a' && character <= 'z') ||
               (character >= 'A' && character <= 'Z') ||
               (character >= '0' && character <= '9') || character == '_' ||
               character == '-' || character == '.';
    });
}

[[nodiscard]] bool is_action(std::string_view text,
                             bool with_release) noexcept {
    return text == "hold" || text == "safe" ||
           (with_release && text == "release");
}

// A decimal without leading zeros, at most `max`.
[[nodiscard]] std::optional<std::uint64_t> read_decimal(std::string_view text,
                                                        std::uint64_t max) {
    if (text.empty() || (text.size() > 1 && text.front() == '0')) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc() || end != text.data() + text.size() ||
        value > max) {
        return std::nullopt;
    }
    return value;
}

// A duration of `text` from `low_ms` to `high_ms`.
[[nodiscard]] bool duration_within(std::string_view text, std::uint64_t low_ms,
                                   std::uint64_t high_ms) {
    const std::optional<std::uint64_t> value = parse_duration_ms(text);
    return value.has_value() && *value >= low_ms && *value <= high_ms;
}

// The fields of a fail-safe entry (13.3), in the file's order, and whether
// each is one of the latch's (D-401).
struct FailSafeField {
    std::string_view name;
    std::string FailSafeActions::*member;
    bool latch;
};
constexpr std::array<FailSafeField, 10> FAIL_SAFE_FIELDS{{
    {"output", &FailSafeActions::output, false},
    {"on_shutdown", &FailSafeActions::on_shutdown, false},
    {"on_control_loss", &FailSafeActions::on_control_loss, false},
    {"after", &FailSafeActions::control_loss_after, false},
    {"on_generation_change", &FailSafeActions::on_generation_change, false},
    {"failsafe_retry", &FailSafeActions::failsafe_retry, false},
    {"failsafe_max_refusals", &FailSafeActions::failsafe_max_refusals, false},
    {"latch_after", &FailSafeActions::latch_after, true},
    {"latch_window", &FailSafeActions::latch_window, true},
    {"latch_clear_after", &FailSafeActions::latch_clear_after, true},
}};
// What the refusal of a file without the latch's fields says to do (D-401;
// configuration schemas 0.69, migration).
constexpr std::string_view LATCH_REMEDY =
    " (the file was written before configuration schemas 0.69): commit the "
    "tree again right after the upgrade; until then no channel is served and "
    "outputs stay at their on_shutdown";

// The rules of one fail-safe entry on its own (FailSafeActions; 7.2, 7.4):
// the actions that exist; `after` from 0s to 10m, given for `safe` and
// `release`; the retry from 1s to 60s and 1 to 10 refusals; the latch
// (D-401) after 0 to 100 actions, 0 for `hold` (CF-726), its window from
// 1m to 24h, its clear from 0s to 24h.
[[nodiscard]] bool valid_fail_safe(const FailSafeActions& actions) {
    if (actions.output.empty() || actions.output.size() > MAX_OUTPUT_NAME ||
        !is_action(actions.on_shutdown, true) ||
        !is_action(actions.on_control_loss, true) ||
        !is_action(actions.on_generation_change, false)) {
        return false;
    }
    const bool timed = actions.on_control_loss != "hold";
    if ((timed || !actions.control_loss_after.empty()) &&
        !duration_within(actions.control_loss_after, 0, MAX_LOSS_AFTER_MS)) {
        return false;
    }
    const std::optional<std::uint64_t> refusals =
        read_decimal(actions.failsafe_max_refusals, MAX_REFUSALS);
    const std::optional<std::uint64_t> latch =
        read_decimal(actions.latch_after, MAX_LATCH_AFTER);
    return duration_within(actions.failsafe_retry, MIN_RETRY_MS,
                           MAX_RETRY_MS) &&
           refusals.has_value() && *refusals >= 1 && latch.has_value() &&
           (timed || *latch == 0) &&
           duration_within(actions.latch_window, MIN_LATCH_WINDOW_MS, DAY_MS) &&
           duration_within(actions.latch_clear_after, 0, DAY_MS);
}

// An integer of the schema's form from `low` to `high`, or nothing.
[[nodiscard]] std::optional<std::int64_t> integer_in(std::string_view text,
                                                     std::int64_t low,
                                                     std::int64_t high) {
    const std::optional<Integer> value = parse_integer(text);
    const std::optional<std::int64_t> number =
        value ? as_int64(*value) : std::nullopt;
    if (!number || *number < low || *number > high) {
        return std::nullopt;
    }
    return number;
}

// A duration from `low_ms` to `high_ms`, in nanoseconds, or nothing.
[[nodiscard]] std::optional<std::int64_t> duration_ns_in(
    std::string_view text, std::uint64_t low_ms, std::uint64_t high_ms) {
    if (!duration_within(text, low_ms, high_ms)) {
        return std::nullopt;
    }
    constexpr std::int64_t NS_PER_MS = 1'000'000;
    return static_cast<std::int64_t>(parse_duration_ms(text).value_or(0)) *
           NS_PER_MS;
}

// The canonical text of a scan period (13.3, D-317), `[1-9][0-9]*ms`, in
// nanoseconds, or nothing for another form or a period out of its range. The
// range is checked on the 64-bit number, so nothing is ever wrapped.
[[nodiscard]] std::optional<std::int64_t> scan_period_ns_of(
    std::string_view text) {
    constexpr std::string_view UNIT = "ms";
    constexpr std::int64_t NS_PER_MS = 1'000'000;
    if (!text.ends_with(UNIT)) {
        return std::nullopt;
    }
    const std::string_view digits = text.substr(0, text.size() - UNIT.size());
    if (digits.empty() || digits.front() < '1' || digits.front() > '9') {
        return std::nullopt;
    }
    std::uint64_t period = 0;
    const char* const end = digits.data() + digits.size();
    const auto [stop, error] = std::from_chars(digits.data(), end, period);
    if (error != std::errc{} || stop != end || period < MIN_SCAN_PERIOD_MS ||
        period > MAX_SCAN_PERIOD_MS) {
        return std::nullopt;
    }
    return static_cast<std::int64_t>(period) * NS_PER_MS;
}

// True if `settings` holds the values its text gives for `process`.
[[nodiscard]] bool resolved(const ProcessSettings& settings,
                            std::string_view process) {
    ProcessSettings again = settings;
    return resolve_process_settings(again, process) && again == settings;
}

// True if each entry of `fail_safe` belongs to the item of `outputs` at its
// place, by its `name`, and `release` stands only on a setpoint (7.2): an
// entry swapped, missing or extra, or a release of a switching output, is
// refused. `outputs` is nothing when the root has no `outputs`.
[[nodiscard]] bool pairs_with_outputs(
    const Document& document, std::optional<NodeId> outputs,
    std::span<const FailSafeActions> fail_safe) {
    const std::span<const NodeId> items =
        outputs ? document.items(*outputs) : std::span<const NodeId>();
    if (items.size() != fail_safe.size()) {
        return false;
    }
    for (std::size_t i = 0; i < items.size(); ++i) {
        const std::optional<NodeId> name = document.find(items[i], "name");
        const std::optional<NodeId> kind = document.find(items[i], "kind");
        if (!name || !kind || document.text(*name) != fail_safe[i].output) {
            return false;
        }
        const bool release = fail_safe[i].on_shutdown == "release" ||
                             fail_safe[i].on_control_loss == "release";
        if (release && document.text(*kind) != "setpoint") {
            return false;
        }
    }
    return true;
}

// True if the map `map` holds the key `name`.
[[nodiscard]] bool map_has(const Document& document, std::optional<NodeId> map,
                           std::string_view name) {
    return map && document.kind(*map) == NodeKind::MAP &&
           document.find(*map, name).has_value();
}

// True if `device` names by a scalar `enum`, anywhere below it, only tables
// of its own `enums` or of the process's section `process` (13.3: the file
// is self-contained for enumerations; 5.5: the device's first).
[[nodiscard]] bool device_enums_complete(const Document& document,
                                         NodeId device,
                                         std::optional<NodeId> process) {
    const std::optional<NodeId> own = document.find(device, "enums");
    const auto has = [&](std::string_view name) {
        return map_has(document, own, name) || map_has(document, process, name);
    };
    LargeVector<NodeId> stack{device};  // can grow large (D-240)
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
                if (!has(document.text(entry.value))) {
                    return false;
                }
            } else if (node != device || key != "enums") {
                stack.push_back(entry.value);
            }
        }
    }
    return true;
}

// The root of an expanded file (13.3): `channels`, then `outputs` with at
// least one item if any, then `enums`, a map of at least one table, if any.
[[nodiscard]] bool valid_root(const Document& document) {
    const NodeId root = document.root();
    if (document.kind(root) != NodeKind::MAP) {
        return false;
    }
    const std::optional<NodeId> channels = document.find(root, "channels");
    const std::optional<NodeId> outputs = document.find(root, "outputs");
    const std::optional<NodeId> enums = document.find(root, "enums");
    const std::size_t keys =
        std::size_t{1} + (outputs ? 1U : 0U) + (enums ? 1U : 0U);
    const auto non_empty = [&](std::optional<NodeId> node, NodeKind kind) {
        return !node || (document.kind(*node) == kind &&
                         document.entry_count(*node) != 0);
    };
    if (!channels || document.kind(*channels) != NodeKind::SEQUENCE ||
        document.entry_count(root) != keys ||
        !non_empty(outputs, NodeKind::SEQUENCE) ||
        !non_empty(enums, NodeKind::MAP)) {
        return false;
    }
    return !enums || std::ranges::all_of(
                         document.entries(*enums), [&](const Entry& table) {
                             return document.kind(table.value) == NodeKind::MAP;
                         });
}

// `device_enums_complete` for every device of every channel.
[[nodiscard]] bool enums_complete(const Document& document) {
    const NodeId root = document.root();
    const std::optional<NodeId> channels = document.find(root, "channels");
    const std::optional<NodeId> process = document.find(root, "enums");
    if (!channels || document.kind(*channels) != NodeKind::SEQUENCE) {
        return true;
    }
    for (const NodeId channel : document.items(*channels)) {
        const std::optional<NodeId> devices =
            document.kind(channel) == NodeKind::MAP
                ? document.find(channel, "devices")
                : std::nullopt;
        if (!devices || document.kind(*devices) != NodeKind::SEQUENCE) {
            continue;
        }
        for (const NodeId device : document.items(*devices)) {
            if (document.kind(device) == NodeKind::MAP &&
                !device_enums_complete(document, device, process)) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool is_bool_text(std::string_view text) noexcept {
    return text == "true" || text == "false";
}

// The rules of one authority entry on its own (OutputAuthority; 7.1,
// CF-718): an output and an area named, `local_blocks_auto` a boolean, the
// panel's input and value both given or both empty, and blocking only with
// a panel.
[[nodiscard]] bool valid_authority(const OutputAuthority& authority) {
    const bool panel = !authority.panel_input.empty();
    return !authority.output.empty() &&
           authority.output.size() <= MAX_OUTPUT_NAME &&
           !authority.at.file.empty() && authority.at.line != 0 &&
           authority.at.column != 0 && is_identifier(authority.area) &&
           is_bool_text(authority.local_blocks_auto) &&
           (panel ? is_tag_name(authority.panel_input) &&
                        is_bool_text(authority.panel_active)
                  : authority.panel_active.empty() &&
                        authority.local_blocks_auto == "false");
}

// True if each authority entry belongs to the item of `outputs` at its
// place, by the output's `name` and `area`: an entry swapped, missing or
// extra is refused. `outputs` is nothing when the root has no `outputs`.
[[nodiscard]] bool authority_pairs_with_outputs(
    const Document& document, std::optional<NodeId> outputs,
    std::span<const OutputAuthority> authority) {
    const std::span<const NodeId> items =
        outputs ? document.items(*outputs) : std::span<const NodeId>();
    if (items.size() != authority.size()) {
        return false;
    }
    for (std::size_t i = 0; i < items.size(); ++i) {
        const std::optional<NodeId> name = document.find(items[i], "name");
        const std::optional<NodeId> area = document.find(items[i], "area");
        if (!name || !area || document.text(*name) != authority[i].output ||
            document.text(*area) != authority[i].area) {
            return false;
        }
    }
    return true;
}

// A queue source (12.3): `cmd`, a task name of at most 12 bytes, or a
// shortened one, its first 3 bytes, `-` and 8 lower-case hex digits.
[[nodiscard]] bool is_source_name(std::string_view text) {
    if (text == "cmd") {
        return true;
    }
    if (text.size() > EXPANDED_MAX_SOURCE_BYTES) {
        return false;
    }
    if (is_identifier(text)) {
        return true;
    }
    constexpr std::size_t KEPT = EXPANDED_MAX_SOURCE_BYTES - 9;
    return text.size() == EXPANDED_MAX_SOURCE_BYTES &&
           is_identifier(text.substr(0, KEPT)) && text[KEPT] == '-' &&
           std::ranges::all_of(text.substr(KEPT + 1), [](char digit) {
               return (digit >= '0' && digit <= '9') ||
                      (digit >= 'a' && digit <= 'f');
           });
}

// The sources of a process (12.3): each a source name, `cmd` first if
// there, then the tasks' short names in strictly increasing byte order.
[[nodiscard]] bool valid_sources(std::span<const std::string> sources) {
    if (sources.size() > EXPANDED_MAX_SOURCES) {
        return false;
    }
    const std::size_t tasks =
        !sources.empty() && sources.front() == "cmd" ? 1 : 0;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        if (!is_source_name(sources[i]) ||
            (i >= tasks && sources[i] == "cmd") ||
            (i > tasks && !(sources[i - 1] < sources[i]))) {
            return false;
        }
    }
    return true;
}

// --------------------------------------------------------------- writing

class Encoder {
public:
    Encoder(const ExpandedConfig& config, std::size_t max_bytes)
        : config_(&config),
          document_(&config.tree.document),
          max_bytes_(max_bytes) {}

    Result<std::string> run() {
        if (!check_header()) {
            return WRITE_REFUSED;
        }
        // The text is checked against `max_bytes_` before each node, and a
        // node adds at most a scalar of 64 KiB, escaped: with this room the
        // buffer is never copied into a larger one on the way to the limit
        // (the systems review of PR 250, #222 S3), so a file over its limit
        // holds at most the limit and the margin.
        constexpr std::size_t MARGIN = std::size_t{1} << 20U;
        writer_.reserve(std::min(max_bytes_, EXPANDED_MAX_BYTES) + MARGIN);
        writer_.begin_object(true);
        field("format", EXPANDED_FORMAT);
        field("format_version", EXPANDED_FORMAT_VERSION);
        field("writer", config().writer);
        field("process", config().process);
        field("config_id", config().config_id);
        writer_.key("config_hash");
        if (config().config_hash) {
            writer_.string(*config().config_hash);
        } else {
            writer_.null();
        }
        writer_.key("secrets");
        writer_.begin_array();
        for (const std::string& secret : config().secrets) {
            writer_.string(secret);
        }
        writer_.end_array();
        write_counts();
        writer_.key("files");
        writer_.begin_array();
        for (const std::string& file : document_->files()) {
            writer_.string(file);
        }
        writer_.end_array();
        if (!write_instances()) {
            return WRITE_REFUSED;
        }
        writer_.key("fail_safe");
        writer_.begin_array();
        for (const FailSafeActions& actions : config().fail_safe) {
            writer_.begin_array();
            for (const std::string* field :
                 {&actions.output, &actions.on_shutdown,
                  &actions.on_control_loss, &actions.control_loss_after,
                  &actions.on_generation_change, &actions.failsafe_retry,
                  &actions.failsafe_max_refusals, &actions.latch_after,
                  &actions.latch_window, &actions.latch_clear_after}) {
                writer_.string(*field);
            }
            writer_.end_array();
        }
        writer_.end_array();
        if (!write_authority()) {
            return WRITE_REFUSED;
        }
        writer_.key("sources");
        writer_.begin_array();
        for (const std::string& source : config().sources) {
            writer_.string(source);
        }
        writer_.end_array();
        write_process_settings();
        writer_.key("root");
        if (!write_node(document_->root(), NO_FILE, NO_INSTANCE, false, 1)) {
            return too_large_ ? WRITE_TOO_LARGE : WRITE_REFUSED;
        }
        writer_.end_object();
        Result<std::string> text = writer_.finish();
        if (!text.ok()) {
            return WRITE_REFUSED;
        }
        if (text.value().size() > max_bytes_) {
            return WRITE_TOO_LARGE;
        }
        // A caller that keeps the text keeps its size, not the room.
        text.value().shrink_to_fit();
        return text;
    }

private:
    static constexpr std::uint32_t NO_FILE = 0xFFFFFFFF;

    void field(std::string_view key, std::string_view value) {
        writer_.key(key);
        writer_.string(value);
    }

    // The index of `path` in the file table, or nothing.
    [[nodiscard]] std::optional<std::size_t> file_index_of(
        std::string_view path) const {
        const auto files = document_->files();
        for (std::size_t i = 0; i < files.size(); ++i) {
            if (files[i] == path) {
                return i;
            }
        }
        return std::nullopt;
    }

    // False if an entry's area is in a file outside the file table.
    [[nodiscard]] bool write_authority() {
        writer_.key("authority");
        writer_.begin_array();
        for (const OutputAuthority& entry : config().authority) {
            const std::optional<std::size_t> file =
                file_index_of(entry.at.file);
            if (!file) {
                return false;
            }
            writer_.begin_object(false);
            field("output", entry.output);
            field("area", entry.area);
            field("local_blocks_auto", entry.local_blocks_auto);
            field("panel_input", entry.panel_input);
            field("panel_active", entry.panel_active);
            field("at", std::to_string(*file) + ":" +
                            std::to_string(entry.at.line) + "." +
                            std::to_string(entry.at.column));
            writer_.end_object();
        }
        writer_.end_array();
        return true;
    }

    void write_process_settings() {
        const ProcessSettings& settings = config().process_settings;
        writer_.key("process_settings");
        writer_.begin_object(false);
        field("generation_change_limit", settings.generation_change_limit);
        field("control_attach_grace", settings.control_attach_grace);
        writer_.key("cpus");
        writer_.begin_array();
        for (const std::string& cpu : settings.cpus) {
            writer_.string(cpu);
        }
        writer_.end_array();
        if (settings.io_priority) {
            field("io_priority", *settings.io_priority);
        }
        if (settings.scan_period) {
            field("scan_period", *settings.scan_period);
        }
        writer_.end_object();
    }

    // The fields the loader checks, so that what is written reads back.
    [[nodiscard]] bool check_header() const {
        const ExpandedConfig& whole = config();
        const ExpandedTree& tree = whole.tree;
        const std::optional<std::string>& hash = whole.config_hash;
        if (!is_loading_process(whole.process) ||
            whole.writer.size() > MAX_WRITER_BYTES ||
            !is_hex_id(whole.config_id) ||
            (hash.has_value() && !is_hex_id(*hash)) ||
            tree.instance_of.size() != document_->size()) {
            return false;
        }
        for (const std::string& secret : config().secrets) {
            if (!is_secret_name(secret)) {
                return false;
            }
        }
        for (const FailSafeActions& actions : config().fail_safe) {
            if (!valid_fail_safe(actions)) {
                return false;
            }
        }
        if (!resolved(whole.process_settings, whole.process) ||
            !valid_sources(whole.sources) ||
            !std::ranges::all_of(whole.authority, valid_authority)) {
            return false;
        }
        for (const std::string& file : document_->files()) {
            if (!classify_path(file, false)) {
                return false;
            }
        }
        if (!valid_root(*document_)) {
            return false;
        }
        const std::optional<NodeId> outputs =
            document_->find(document_->root(), "outputs");
        return pairs_with_outputs(*document_, outputs, config().fail_safe) &&
               authority_pairs_with_outputs(*document_, outputs,
                                            config().authority) &&
               enums_complete(*document_);
    }

    void write_counts() {
        std::size_t text = 0;
        std::size_t items = 0;
        std::size_t entries = 0;
        for (NodeId node = 0; node < document_->size(); ++node) {
            switch (document_->kind(node)) {
                case NodeKind::SCALAR:
                    text += document_->text(node).size();
                    break;
                case NodeKind::SEQUENCE:
                    items += document_->entry_count(node);
                    break;
                case NodeKind::MAP:
                    entries += document_->entry_count(node);
                    break;
            }
        }
        writer_.key("counts");
        writer_.begin_array();
        for (const std::size_t count :
             {document_->size(), text, items, entries}) {
            writer_.string(std::to_string(count));
        }
        writer_.end_array();
    }

    [[nodiscard]] bool write_instances() {
        writer_.key("instances");
        writer_.begin_array();
        const auto files = document_->files();
        for (const Location& instance : config().tree.instances) {
            std::size_t index = files.size();
            for (std::size_t i = 0; i < files.size(); ++i) {
                if (files[i] == instance.file) {
                    index = i;
                    break;
                }
            }
            if (index == files.size() || instance.line == 0 ||
                instance.column == 0) {
                return false;
            }
            writer_.begin_array();
            writer_.string(std::to_string(index));
            writer_.string(std::to_string(instance.line));
            writer_.string(std::to_string(instance.column));
            writer_.end_array();
        }
        writer_.end_array();
        return true;
    }

    // The position of `node` relative to its parent's file and instance.
    // Appends the decimal of `value` to `out`.
    // Digit by digit from the end: the same text as std::to_chars, and in
    // the unoptimised builds a fraction of its cost, once per position of
    // every node (#342, D-267).
    static void append_decimal(std::string& out, std::uint32_t value) {
        constexpr std::uint32_t BASE = 10;
        std::array<char, DECIMAL_DIGITS> digits{};
        std::size_t first = digits.size();
        for (;;) {
            --first;  // ten digits always fit a uint32_t
            digits.at(first) = static_cast<char>('0' + (value % BASE));
            value /= BASE;
            if (value == 0) {
                break;
            }
        }
        out.append(
            std::string_view(digits.data(), digits.size()).substr(first));
    }

    // Appends the position of `node` to `out`, its file and instance when
    // they are not those of the enclosing collection.
    void append_position(std::string& out, NodeId node, std::uint32_t file,
                         std::uint32_t instance) const {
        const SourcePosition where = document_->position(node);
        if (where.file != file) {
            out += 'f';
            append_decimal(out, where.file);
            out += ':';
        }
        const std::uint32_t own = config().tree.instance_of[node];
        if (own != instance) {
            if (own == NO_INSTANCE) {
                out += "i-";
            } else {
                out += 'i';
                append_decimal(out, own);
            }
            out += ':';
        }
        append_decimal(out, where.line);
        out += '.';
        append_decimal(out, where.column);
    }

    [[nodiscard]] bool write_scalar(NodeId node, std::uint32_t file,
                                    std::uint32_t instance, bool is_key) {
        const ScalarType type = config().tree.types.of(node);
        if (static_cast<std::size_t>(type) >= TYPE_LETTERS.size() ||
            static_cast<std::size_t>(document_->style(node)) >=
                STYLE_LETTERS.size()) {
            return false;
        }
        // One buffer for every node's string: its capacity is kept.
        std::string& out = scratch_;
        out.clear();
        out += type_letter(type);
        out += style_letter(document_->style(node));
        if (document_->verbatim(node)) {
            if (is_key) {
                return false;
            }
            out += 'v';
        }
        append_position(out, node, file, instance);
        out += ' ';
        out += document_->text(node);
        writer_.string(out);
        return true;
    }

    // NOLINTNEXTLINE(misc-no-recursion): bounded by EXPANDED_MAX_DEPTH, checked first
    [[nodiscard]] bool write_node(NodeId node, std::uint32_t file,
                                  std::uint32_t instance, bool is_key,
                                  std::size_t depth) {
        if (depth > EXPANDED_MAX_DEPTH) {
            return false;
        }
        // The size is checked as the text grows, so that a file over its
        // limit is never held whole (the review of #222).
        if (writer_.size() > max_bytes_) {
            too_large_ = true;
            return false;
        }
        if (config().tree.instance_of[node] != NO_INSTANCE &&
            config().tree.instance_of[node] >= config().tree.instances.size()) {
            return false;
        }
        const NodeKind kind = document_->kind(node);
        if (kind == NodeKind::SCALAR) {
            return write_scalar(node, file, instance, is_key);
        }
        if (is_key) {
            return false;
        }
        writer_.begin_array(depth <= LINES_DEPTH);
        scratch_.clear();
        scratch_ += kind == NodeKind::MAP ? 'm' : 's';
        append_position(scratch_, node, file, instance);
        writer_.string(scratch_);
        const std::uint32_t own_file = document_->position(node).file;
        const std::uint32_t own_instance = config().tree.instance_of[node];
        if (kind == NodeKind::MAP) {
            for (const Entry& entry : document_->entries(node)) {
                if (!write_node(entry.key, own_file, own_instance, true,
                                depth + 1) ||
                    !write_node(entry.value, own_file, own_instance, false,
                                depth + 1)) {
                    return false;
                }
            }
        } else {
            for (const NodeId item : document_->items(node)) {
                if (!write_node(item, own_file, own_instance, false,
                                depth + 1)) {
                    return false;
                }
            }
        }
        writer_.end_array();
        return true;
    }

    // Borrowed for the call of `write_expanded_config` that made this.
    [[nodiscard]] const ExpandedConfig& config() const noexcept {
        return *config_;
    }
    const ExpandedConfig* config_;
    const Document* document_;
    std::size_t max_bytes_;
    bool too_large_ = false;
    json::Writer writer_;
    // The string of the node being written (write_scalar, write_node).
    std::string scratch_;
};

// The depth of `document`: its collections open at once, the root as 1. A
// work list, so that a document of any depth is measured.
[[nodiscard]] std::size_t measure_depth(const Document& document) {
    std::size_t deepest = 0;
    std::vector<std::pair<NodeId, std::size_t>> pending{{document.root(), 1}};
    while (!pending.empty()) {
        const auto [node, depth] = pending.back();
        pending.pop_back();
        if (document.kind(node) == NodeKind::SCALAR) {
            continue;
        }
        deepest = std::max(deepest, depth);
        if (document.kind(node) == NodeKind::MAP) {
            for (const Entry& entry : document.entries(node)) {
                pending.emplace_back(entry.value, depth + 1);
            }
        } else {
            for (const NodeId item : document.items(node)) {
                pending.emplace_back(item, depth + 1);
            }
        }
    }
    return deepest;
}

// --------------------------------------------------------------- loading

// The position of a node as read.
struct Position {
    std::uint32_t file = 0;
    std::uint32_t instance = NO_INSTANCE;
    std::uint32_t line = 1;
    std::uint32_t column = 1;
};

class Decoder {
public:
    Decoder(std::string_view text, std::string_view process,
            const ExpandedFileLimits& limits, ExpandedLoadError* error)
        : expected_process_(process),
          reader_(text, reader_limits(limits)),
          limits_(limits),
          error_(error),
          input_bytes_(text.size()) {}
    Decoder(std::string_view text, ProcessPredicate accepts,
            const ExpandedFileLimits& limits, ExpandedLoadError* error)
        : accepts_(accepts),
          reader_(text, reader_limits(limits)),
          limits_(limits),
          error_(error),
          input_bytes_(text.size()) {}

    Result<ExpandedConfig> run() {
        std::string format;
        if (!expect(json::Token::BEGIN_OBJECT) ||
            !string_field("format", format) || format != EXPANDED_FORMAT) {
            return refuse(NOT_EXPANDED, "not an expanded file");
        }
        std::string version;
        if (!string_field("format_version", version)) {
            return refuse(NOT_EXPANDED, "no format_version");
        }
        if (version != EXPANDED_FORMAT_VERSION) {
            return refuse(OTHER_VERSION, "format_version " + version);
        }
        if (!string_field("writer", config_.writer) ||
            config_.writer.size() > MAX_WRITER_BYTES ||
            !string_field("process", config_.process) ||
            !is_loading_process(config_.process) || !own_process() ||
            !string_field("config_id", config_.config_id) ||
            !is_hex_id(config_.config_id) || !read_config_hash() ||
            !read_secrets() || !read_counts() || !read_files() ||
            !read_instances() || !read_fail_safe() || !read_authority() ||
            !read_sources() || !read_process_settings() || !key("root")) {
            return failure();
        }
        Result<Document> document = read_document();
        if (!document.ok()) {
            return failure();
        }
        if (!expect(json::Token::END_OBJECT) || !expect(json::Token::END) ||
            !check_envelope(document.value())) {
            return failure();
        }
        ScalarTypes types(document.value());
        for (NodeId node = 0; node < types_.size(); ++node) {
            types.set(node, static_cast<ScalarType>(types_[node]));
        }
        return ExpandedConfig{
            .process = std::move(config_.process),
            .writer = std::move(config_.writer),
            .config_id = std::move(config_.config_id),
            .config_hash = std::move(config_.config_hash),
            .secrets = std::move(config_.secrets),
            .tree = ExpandedTree{.document = std::move(document).value(),
                                 .types = std::move(types),
                                 .instance_of = std::move(instance_of_),
                                 .instances = std::move(config_.instances),
                                 .computed = {},
                                 .from_defaults = {},
                                 .max_tags = ExpandedTree::DEFAULT_MAX_TAGS},
            .fail_safe = std::move(config_.fail_safe),
            .authority = std::move(config_.authority),
            .sources = std::move(config_.sources),
            .process_settings = std::move(config_.process_settings)};
    }

private:
    static json::ReaderLimits reader_limits(const ExpandedFileLimits& limits) {
        json::ReaderLimits out;
        out.bytes = limits.bytes;
        // The header object, then the Document's collections.
        out.depth = limits.depth + 1;
        out.string_bytes =
            std::max(limits.scalar_bytes, MAX_WRITER_BYTES) + MAX_NODE_PREFIX;
        out.key_bytes = HEADER_KEY_BYTES;
        out.allow_null = true;
        return out;
    }

    // Records the first reason; the reader's own refusal comes first.
    bool reason(std::string text) {
        if (status_.ok()) {
            status_ = NOT_EXPANDED;
            reason_ = std::move(text);
            offset_ = reader_.offset();
        }
        return false;
    }

    bool limit(std::string text) {
        if (status_.ok()) {
            status_ = OVER_LIMIT;
            reason_ = std::move(text);
            offset_ = reader_.offset();
        }
        return false;
    }

    Status refuse(Status status, std::string text) {
        if (status_.ok()) {
            status_ = status;
            reason_ = std::move(text);
            offset_ = reader_.offset();
        }
        return failure();
    }

    Status failure() {
        if (status_.ok()) {
            status_ = NOT_EXPANDED;
            reason_ = "malformed";
            offset_ = reader_.offset();
        }
        if (error_ != nullptr) {
            error_->offset = offset_;
            error_->reason = reason_;
        }
        return status_;
    }

    std::optional<json::Token> next() {
        const Result<json::Token> token = reader_.next();
        if (!token.ok()) {
            if (status_.ok()) {
                status_ = token.status().code() == StatusCode::OUT_OF_RANGE
                              ? OVER_LIMIT
                              : NOT_EXPANDED;
                reason_ = std::string(token.status().message());
                offset_ = reader_.offset();
            }
            return std::nullopt;
        }
        return token.value();
    }

    bool expect(json::Token wanted) {
        const std::optional<json::Token> token = next();
        if (!token) {
            return false;
        }
        return *token == wanted || reason("unexpected token");
    }

    bool key(std::string_view name) {
        return expect(json::Token::KEY) &&
               (reader_.text() == name ||
                reason("expected key " + std::string(name)));
    }

    // A string, as the next value.
    bool string(std::string& out) {
        if (!expect(json::Token::STRING)) {
            return false;
        }
        out.assign(reader_.text());
        return true;
    }

    bool string_field(std::string_view name, std::string& out) {
        return key(name) && string(out);
    }

    // The next item of an array of strings, or its end: true with `out`
    // set, true with `end` set, or false.
    bool item(std::string& out, bool& end) {
        const std::optional<json::Token> token = next();
        if (!token) {
            return false;
        }
        end = *token == json::Token::END_ARRAY;
        if (end) {
            return true;
        }
        if (*token != json::Token::STRING) {
            return reason("expected a string");
        }
        out.assign(reader_.text());
        return true;
    }

    bool read_config_hash() {
        if (!key("config_hash")) {
            return false;
        }
        const std::optional<json::Token> token = next();
        if (!token) {
            return false;
        }
        if (*token == json::Token::NULL_VALUE) {
            return true;
        }
        if (*token != json::Token::STRING || !is_hex_id(reader_.text())) {
            return reason("bad config_hash");
        }
        config_.config_hash = std::string(reader_.text());
        return true;
    }

    bool read_secrets() {
        if (!key("secrets") || !expect(json::Token::BEGIN_ARRAY)) {
            return false;
        }
        while (true) {
            std::string secret;
            bool end = false;
            if (!item(secret, end)) {
                return false;
            }
            if (end) {
                return true;
            }
            if (!is_secret_name(secret) ||
                config_.secrets.size() >= limits_.files) {
                return reason("bad secret name");
            }
            config_.secrets.push_back(std::move(secret));
        }
    }

    // Exactly `count` strings in an array, each a decimal at most `max`.
    template <std::size_t N>
    bool numbers(std::array<std::uint64_t, N>& out, std::uint64_t max) {
        if (!expect(json::Token::BEGIN_ARRAY)) {
            return false;
        }
        for (std::uint64_t& value : out) {
            std::string text;
            if (!string(text)) {
                return false;
            }
            const std::optional<std::uint64_t> read = read_decimal(text, max);
            if (!read) {
                return reason("bad number");
            }
            value = *read;
        }
        return expect(json::Token::END_ARRAY);
    }

    bool read_counts() {
        std::array<std::uint64_t, 4> counts{};
        if (!key("counts") ||
            !numbers(counts, std::numeric_limits<std::uint32_t>::max())) {
            return false;
        }
        // Each count is checked against its limit before it sizes memory:
        // nodes against the limit, the others against the nodes and the
        // file, which bound them.
        const auto [nodes, text, items, entries] = counts;
        if (nodes > limits_.nodes) {
            return limit("more nodes than the limit");
        }
        // A node takes at least MIN_NODE_BYTES of the file, so a header
        // cannot make the loader reserve more than the file holds.
        if (nodes == 0 || nodes > input_bytes_ / MIN_NODE_BYTES ||
            text > input_bytes_ || items >= nodes || 2 * entries >= nodes) {
            return reason("counts that cannot be");
        }
        counts_ = counts;
        const Status reserved = builder_.reserve(nodes, text, items, entries);
        if (!reserved.ok()) {
            // Memory, not a limit of the file: RESOURCE_EXHAUSTED.
            static_cast<void>(refuse(NO_MEMORY, "no memory for the counts"));
            return false;
        }
        types_.reserve(nodes);
        instance_of_.reserve(nodes);
        return true;
    }

    bool read_files() {
        if (!key("files") || !expect(json::Token::BEGIN_ARRAY)) {
            return false;
        }
        while (true) {
            std::string file;
            bool end = false;
            if (!item(file, end)) {
                return false;
            }
            if (end) {
                return true;
            }
            if (file_count_ >= limits_.files) {
                return limit("more files than the limit");
            }
            if (!classify_path(file, false)) {
                return reason("bad file name");
            }
            file_names_.push_back(file);
            const Result<FileIndex> index = builder_.add_file(std::move(file));
            if (!index.ok()) {
                return limit("more files than a Document holds");
            }
            ++file_count_;
        }
    }

    bool read_instances() {
        if (!key("instances") || !expect(json::Token::BEGIN_ARRAY)) {
            return false;
        }
        while (true) {
            const std::optional<json::Token> token = next();
            if (!token) {
                return false;
            }
            if (*token == json::Token::END_ARRAY) {
                return true;
            }
            if (*token != json::Token::BEGIN_ARRAY) {
                return reason("bad instance");
            }
            if (config_.instances.size() >= limits_.instances) {
                return limit("more instances than the limit");
            }
            std::array<std::uint64_t, 3> fields{};
            for (std::uint64_t& value : fields) {
                std::string text;
                if (!string(text)) {
                    return false;
                }
                const std::optional<std::uint64_t> read = read_decimal(
                    text, std::numeric_limits<std::uint32_t>::max());
                if (!read) {
                    return reason("bad instance");
                }
                value = *read;
            }
            if (!expect(json::Token::END_ARRAY)) {
                return false;
            }
            if (fields[0] >= file_count_ || fields[1] == 0 || fields[2] == 0) {
                return reason("bad instance");
            }
            config_.instances.push_back(
                Location{.file = file_names_.at(fields[0]),
                         .line = static_cast<std::uint32_t>(fields[1]),
                         .column = static_cast<std::uint32_t>(fields[2])});
        }
    }

    // The fields of one fail-safe entry, in the file's order. No field has
    // a default here: an entry without one is refused by the key's name, and
    // one without the latch's also with the remedy (D-401): a file written
    // before the latch has none, and only a new commit writes them.
    bool fail_safe_fields(FailSafeActions& actions) {
        for (const FailSafeField& field : FAIL_SAFE_FIELDS) {
            bool end = false;
            if (!item(actions.*field.member, end)) {
                return false;
            }
            if (end) {
                return reason(
                    "a fail_safe entry has no " + std::string(field.name) +
                    (field.latch ? std::string(LATCH_REMEDY) : std::string()));
            }
        }
        return true;
    }

    bool read_fail_safe() {
        if (!key("fail_safe") || !expect(json::Token::BEGIN_ARRAY)) {
            return false;
        }
        while (true) {
            const std::optional<json::Token> token = next();
            if (!token) {
                return false;
            }
            if (*token == json::Token::END_ARRAY) {
                return true;
            }
            if (*token != json::Token::BEGIN_ARRAY) {
                return reason("bad fail_safe entry");
            }
            if (config_.fail_safe.size() >= limits_.outputs) {
                return limit("more fail_safe entries than the limit");
            }
            FailSafeActions actions;
            if (!fail_safe_fields(actions) || !expect(json::Token::END_ARRAY)) {
                return false;
            }
            if (!valid_fail_safe(actions)) {
                return reason("bad fail_safe entry");
            }
            config_.fail_safe.push_back(std::move(actions));
        }
    }

    // One entry per output (13.3, 7.1), required in format 1 from 0.11.
    bool read_authority() {
        if (!key("authority") || !expect(json::Token::BEGIN_ARRAY)) {
            return false;
        }
        while (true) {
            const std::optional<json::Token> token = next();
            if (!token) {
                return false;
            }
            if (*token == json::Token::END_ARRAY) {
                return true;
            }
            if (*token != json::Token::BEGIN_OBJECT) {
                return reason("bad authority entry");
            }
            if (config_.authority.size() >= limits_.outputs) {
                return limit("more authority entries than the limit");
            }
            OutputAuthority entry;
            if (!string_field("output", entry.output) ||
                !string_field("area", entry.area) ||
                !string_field("local_blocks_auto", entry.local_blocks_auto) ||
                !string_field("panel_input", entry.panel_input) ||
                !string_field("panel_active", entry.panel_active) ||
                !read_area_place(entry.at) ||
                !expect(json::Token::END_OBJECT)) {
                return false;
            }
            if (!valid_authority(entry)) {
                return reason("bad authority entry");
            }
            config_.authority.push_back(std::move(entry));
        }
    }

    // `at`: `<file>:<line>.<column>`, the file an index of the file table,
    // line and column from 1, decimal without leading zeros.
    bool read_area_place(Location& place) {
        std::string text;
        if (!string_field("at", text)) {
            return false;
        }
        const std::size_t colon = text.find(':');
        const std::size_t dot =
            text.find('.', colon == std::string::npos ? text.size() : colon);
        if (colon == std::string::npos || dot == std::string::npos) {
            return reason("bad authority entry");
        }
        constexpr std::uint64_t MAX = std::numeric_limits<std::uint32_t>::max();
        const std::string_view view(text);
        const std::optional<std::uint64_t> file =
            read_decimal(view.substr(0, colon), MAX);
        const std::optional<std::uint64_t> line =
            read_decimal(view.substr(colon + 1, dot - colon - 1), MAX);
        const std::optional<std::uint64_t> column =
            read_decimal(view.substr(dot + 1), MAX);
        if (!file || !line || !column || *file >= file_count_ || *line == 0 ||
            *column == 0) {
            return reason("bad authority entry");
        }
        place = Location{.file = file_names_.at(*file),
                         .line = static_cast<std::uint32_t>(*line),
                         .column = static_cast<std::uint32_t>(*column)};
        return true;
    }

    // The sources of the command queues (12.3), required in format 1 from
    // 0.11; their order is checked once all are read.
    bool read_sources() {
        if (!key("sources") || !expect(json::Token::BEGIN_ARRAY)) {
            return false;
        }
        while (true) {
            const std::optional<json::Token> token = next();
            if (!token) {
                return false;
            }
            if (*token == json::Token::END_ARRAY) {
                break;
            }
            if (*token != json::Token::STRING) {
                return reason("bad sources");
            }
            if (config_.sources.size() >= EXPANDED_MAX_SOURCES) {
                return limit("more sources than the limit");
            }
            config_.sources.emplace_back(reader_.text());
        }
        return valid_sources(config_.sources) || reason("bad sources");
    }

    // If `token`, just read, is the key `name`, its string into `out` and the
    // token after it into `token`. False when reading fails.
    bool optional_field(json::Token& token, std::string_view name,
                        std::optional<std::string>& out) {
        if (token != json::Token::KEY || reader_.text() != name) {
            return true;
        }
        std::string value;
        if (!string(value)) {
            return false;
        }
        const std::optional<json::Token> after = next();
        if (!after) {
            return false;
        }
        out = std::move(value);
        token = *after;
        return true;
    }

    // Required in format 1 (13.3): a file without it is outside the
    // encoding. `io_priority` and `scan_period` close the object for `io`
    // only: which process has them is `resolve_process_settings`' to check.
    bool read_process_settings() {
        ProcessSettings& settings = config_.process_settings;
        if (!key("process_settings") || !expect(json::Token::BEGIN_OBJECT) ||
            !string_field("generation_change_limit",
                          settings.generation_change_limit) ||
            !string_field("control_attach_grace",
                          settings.control_attach_grace) ||
            !key("cpus") || !expect(json::Token::BEGIN_ARRAY)) {
            return false;
        }
        while (true) {
            const std::optional<json::Token> token = next();
            if (!token) {
                return false;
            }
            if (*token == json::Token::END_ARRAY) {
                break;
            }
            if (*token != json::Token::STRING) {
                return reason("bad cpus entry");
            }
            if (settings.cpus.size() >= EXPANDED_MAX_CPUS) {
                return limit("more cpus than the limit");
            }
            settings.cpus.emplace_back(reader_.text());
        }
        const std::optional<json::Token> after_cpus = next();
        if (!after_cpus) {
            return false;
        }
        json::Token token = *after_cpus;
        if (!optional_field(token, "io_priority", settings.io_priority) ||
            !optional_field(token, "scan_period", settings.scan_period)) {
            return false;
        }
        if (token != json::Token::END_OBJECT) {
            return reason("bad process_settings");
        }
        if (!resolve_process_settings(settings, config_.process)) {
            return reason("bad process_settings");
        }
        return true;
    }

    // `[f<file>:][i<instance>:|i-:]<line>.<column>` at the start of `text`,
    // inheriting from `parent`; the rest of `text` after it.
    bool read_position(std::string_view& text, const Position& parent,
                       bool root, Position& out) {
        out = parent;
        const auto field = [&](char letter, bool allow_none,
                               std::uint32_t& value) {
            if (text.empty() || text.front() != letter) {
                return true;
            }
            const std::size_t colon = text.find(':');
            if (colon == std::string_view::npos) {
                return false;
            }
            const std::string_view digits = text.substr(1, colon - 1);
            text.remove_prefix(colon + 1);
            if (allow_none && digits == "-") {
                value = NO_INSTANCE;
                return true;
            }
            const std::optional<std::uint64_t> read = read_decimal(
                digits, std::numeric_limits<std::uint32_t>::max() - 1);
            if (!read) {
                return false;
            }
            value = static_cast<std::uint32_t>(*read);
            return true;
        };
        const bool had_file = !text.empty() && text.front() == 'f';
        if (!field('f', false, out.file) || !field('i', true, out.instance) ||
            (root && !had_file)) {
            return reason("bad position");
        }
        const std::size_t dot = text.find('.');
        if (dot == std::string_view::npos) {
            return reason("bad position");
        }
        std::size_t end = text.find(' ', dot);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        const std::optional<std::uint64_t> line = read_decimal(
            text.substr(0, dot), std::numeric_limits<std::uint32_t>::max());
        const std::optional<std::uint64_t> column =
            read_decimal(text.substr(dot + 1, end - dot - 1),
                         std::numeric_limits<std::uint32_t>::max());
        if (!line || !column || *line == 0 || *column == 0) {
            return reason("bad position");
        }
        out.line = static_cast<std::uint32_t>(*line);
        out.column = static_cast<std::uint32_t>(*column);
        text.remove_prefix(end);
        if (out.file >= file_count_ ||
            (out.instance != NO_INSTANCE &&
             out.instance >= config_.instances.size())) {
            return reason("position outside its table");
        }
        return true;
    }

    // Counts a node before it is added.
    bool count_node(const Position& where, ScalarType type) {
        if (types_.size() >= counts_[0]) {
            return types_.size() >= limits_.nodes
                       ? limit("more nodes than the limit")
                       : reason("more nodes than counted");
        }
        types_.push_back(static_cast<std::uint8_t>(type));
        instance_of_.push_back(where.instance);
        return true;
    }

    [[nodiscard]] static SourcePosition source(const Position& where) {
        return SourcePosition{.file = static_cast<FileIndex>(where.file),
                              .line = where.line,
                              .column = where.column};
    }

    // A scalar or a key, from the string the reader holds.
    bool scalar(const Position& parent, bool is_key) {
        std::string_view text = reader_.text();
        if (text.size() < 3) {
            return reason("bad scalar");
        }
        const std::size_t type = TYPE_LETTERS.find(text[0]);
        const std::size_t style = STYLE_LETTERS.find(text[1]);
        if (type == std::string_view::npos || style == std::string_view::npos) {
            return reason("bad scalar");
        }
        text.remove_prefix(2);
        const bool verbatim = text.front() == 'v';
        if (verbatim) {
            if (is_key) {
                return reason("a verbatim key");
            }
            text.remove_prefix(1);
        }
        Position where;
        if (!read_position(text, parent, false, where)) {
            return false;
        }
        if (text.empty() || text.front() != ' ') {
            return reason("bad scalar");
        }
        text.remove_prefix(1);
        if (text.size() > (is_key ? limits_.key_bytes : limits_.scalar_bytes)) {
            return limit(is_key ? "a key longer than the limit"
                                : "a scalar longer than the limit");
        }
        if (!count_node(where, static_cast<ScalarType>(type))) {
            return false;
        }
        const auto style_value = static_cast<ScalarStyle>(style);
        const Result<NodeId> added =
            is_key
                ? builder_.key(text, style_value, source(where))
                : builder_.scalar(text, style_value, source(where), verbatim);
        return added.ok() ||
               reason(added.status().code() == StatusCode::ALREADY_EXISTS
                          ? "a map holds a key twice"
                          : "the node cannot be added");
    }

    // A node; the reader's last token is its first. `depth` is that of the
    // node if it is a collection.
    // NOLINTNEXTLINE(misc-no-recursion): bounded by `limits_.depth`, checked before a collection is entered
    bool node(json::Token token, const Position& parent, bool root,
              std::size_t depth) {
        if (token == json::Token::STRING) {
            return !root && scalar(parent, false);
        }
        if (token != json::Token::BEGIN_ARRAY) {
            return reason("expected a node");
        }
        if (depth > limits_.depth) {
            return limit("nested deeper than the limit");
        }
        std::string header;
        if (!string(header) || header.empty() ||
            (header.front() != 'm' && header.front() != 's')) {
            return reason("bad collection");
        }
        const bool map = header.front() == 'm';
        std::string_view text(header);
        text.remove_prefix(1);
        Position where;
        if (!read_position(text, parent, root, where) || !text.empty()) {
            return reason("bad collection");
        }
        if (!count_node(where, ScalarType::NONE)) {
            return false;
        }
        const Result<NodeId> begun =
            map ? builder_.begin_map(source(where))
                : builder_.begin_sequence(source(where));
        if (!begun.ok()) {
            return reason("the node cannot be added");
        }
        if (!entries(map, where, depth)) {
            return false;
        }
        const Status ended = map ? builder_.end_map() : builder_.end_sequence();
        return ended.ok() || reason("the node cannot be ended");
    }

    // The entries of a map (key, value) or the items of a sequence, to the
    // end of its array; `depth` is the collection's.
    // NOLINTNEXTLINE(misc-no-recursion): bounded as `node`
    bool entries(bool map, const Position& where, std::size_t depth) {
        while (true) {
            const std::optional<json::Token> token = next();
            if (!token) {
                return false;
            }
            if (*token == json::Token::END_ARRAY) {
                return true;
            }
            if (!map) {
                if (!node(*token, where, false, depth + 1)) {
                    return false;
                }
                continue;
            }
            if (*token != json::Token::STRING || !scalar(where, true)) {
                return reason("bad key");
            }
            const std::optional<json::Token> value = next();
            if (!value) {
                return false;
            }
            if (*value == json::Token::END_ARRAY) {
                return reason("a key without a value");
            }
            if (!node(*value, where, false, depth + 1)) {
                return false;
            }
        }
    }

    Result<Document> read_document() {
        const std::optional<json::Token> token = next();
        if (!token) {
            return failure();
        }
        if (!node(
                *token,
                Position{
                    .file = 0, .instance = NO_INSTANCE, .line = 1, .column = 1},
                true, 1)) {
            return failure();
        }
        if (types_.size() != counts_[0]) {
            reason("fewer nodes than counted");
            return failure();
        }
        Result<Document> document = builder_.finish();
        if (!document.ok()) {
            reason("the document cannot be built");
            return failure();
        }
        return document;
    }

    // The root: a map of `channels`, a sequence, and `outputs`, a sequence
    // with one item per fail-safe entry, when it has any.
    bool check_envelope(const Document& document) {
        const NodeId root = document.root();
        if (document.kind(root) != NodeKind::MAP) {
            return reason("the root is not a map");
        }
        const std::optional<NodeId> outputs = document.find(root, "outputs");
        if (!valid_root(document)) {
            return reason("the root is not channels, outputs and enums");
        }
        if (!pairs_with_outputs(document, outputs, config_.fail_safe)) {
            return reason(
                "a fail_safe table that does not pair with the outputs");
        }
        if (!authority_pairs_with_outputs(document, outputs,
                                          config_.authority)) {
            return reason(
                "an authority table that does not pair with the outputs");
        }
        if (!enums_complete(document)) {
            return reason("an enum name that its device's enums lacks");
        }
        return true;
    }

    // The file is of the process that loads it, or of one `accepts_` takes.
    bool own_process() {
        if (accepts_ != nullptr) {
            return accepts_(config_.process) ||
                   reason("the file of process " + config_.process +
                          ", which this reader does not take");
        }
        return config_.process == expected_process_ ||
               reason("the file of process " + config_.process + ", not " +
                      std::string(expected_process_));
    }

    std::string_view expected_process_;
    ProcessPredicate accepts_ = nullptr;
    json::Reader reader_;
    ExpandedFileLimits limits_;
    ExpandedLoadError* error_;
    // The fields read so far; the ExpandedConfig is made at the end, as a
    // Document is made only by its builder.
    struct Fields {
        std::string process;
        std::string writer;
        std::string config_id;
        std::optional<std::string> config_hash;
        std::vector<std::string> secrets;
        std::vector<Location> instances;
        std::vector<FailSafeActions> fail_safe;
        std::vector<OutputAuthority> authority;
        std::vector<std::string> sources;
        ProcessSettings process_settings;
    };
    Fields config_;
    DocumentBuilder builder_;
    std::vector<std::string> file_names_;
    std::size_t file_count_ = 0;
    std::array<std::uint64_t, 4> counts_{};
    LargeVector<std::uint8_t> types_;  // large containers (D-240)
    LargeVector<std::uint32_t> instance_of_;
    Status status_;
    std::string reason_;
    std::size_t offset_ = 0;
    std::size_t input_bytes_ = 0;
};

}  // namespace

ExpandedMeasure measure(const ExpandedConfig& config) {
    const Document& document = config.tree.document;
    return ExpandedMeasure{.nodes = document.size(),
                           .depth = measure_depth(document)};
}

Result<std::string> write_expanded_config(const ExpandedConfig& config,
                                          std::size_t max_bytes) {
    // The containers allocate; no exception leaves the library.
    try {
        return Encoder(config, max_bytes).run();
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    } catch (const std::length_error&) {
        return NO_MEMORY;
    }
}

Result<ExpandedConfig> load_expanded_config(std::string_view text,
                                            std::string_view process,
                                            const ExpandedFileLimits& limits,
                                            ExpandedLoadError* error) {
    try {
        return Decoder(text, process, limits, error).run();
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    } catch (const std::length_error&) {
        return NO_MEMORY;
    }
}

Result<ExpandedConfig> load_expanded_config(std::string_view text,
                                            ProcessPredicate accepts,
                                            const ExpandedFileLimits& limits,
                                            ExpandedLoadError* error) {
    if (accepts == nullptr) {
        return Status(StatusCode::INVALID_ARGUMENT, "no predicate");
    }
    try {
        return Decoder(text, accepts, limits, error).run();
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    } catch (const std::length_error&) {
        return NO_MEMORY;
    }
}

namespace {

// The text of the expanded file on `descriptor`, read whole as
// `read_expanded_file` states, and handed to `load`.
template <class Load>
Result<ExpandedConfig> read_whole(int descriptor,
                                  const ExpandedFileLimits& limits,
                                  const Load& load) {
    struct stat info {};
    if (::fstat(descriptor, &info) != 0) {
        return Status(StatusCode::IO_ERROR, "the expanded file cannot be read");
    }
    if (!S_ISREG(info.st_mode)) {
        return Status(StatusCode::FAILED_PRECONDITION,
                      "the expanded file is not a regular file");
    }
    if (info.st_size < 0 ||
        static_cast<std::uint64_t>(info.st_size) > limits.bytes) {
        return OVER_LIMIT;
    }
    try {
        // A large block (D-240): mapped, returned whole when freed. A copy
        // rather than a mapping of the file, which a truncation under the
        // reader would turn into SIGBUS.
        LargeString text(static_cast<std::size_t>(info.st_size), '\0');
        const std::span<char> whole(text);
        std::size_t done = 0;
        while (done < whole.size()) {
            const std::span<char> rest = whole.subspan(done);
            const ssize_t got = ::pread(descriptor, rest.data(), rest.size(),
                                        static_cast<off_t>(done));
            if (got < 0 && errno == EINTR) {
                continue;
            }
            if (got <= 0) {
                return Status(StatusCode::IO_ERROR,
                              "the expanded file cannot be read in full");
            }
            done += static_cast<std::size_t>(got);
        }
        // A byte past the size that fstat gave: the file grew while it was
        // read, and what was read is not the file.
        char extra = 0;
        ssize_t more = -1;
        while (more < 0) {
            more = ::pread(descriptor, &extra, 1, static_cast<off_t>(done));
            if (more < 0 && errno != EINTR) {
                break;
            }
        }
        if (more != 0) {
            return Status(StatusCode::IO_ERROR,
                          "the expanded file changed while it was read");
        }
        return load(std::string_view(text));
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

}  // namespace

Result<ExpandedConfig> read_expanded_file(
    int descriptor, std::string_view process, const ExpandedFileLimits& limits,
    ExpandedLoadError* error, std::optional<Sha256Digest>* identity) {
    return read_whole(descriptor, limits, [&](std::string_view text) {
        Result<ExpandedConfig> loaded =
            load_expanded_config(text, process, limits, error);
        if (loaded.ok() && identity != nullptr) {
            *identity = expanded_identity(text);
        }
        return loaded;
    });
}

Result<ExpandedConfig> read_expanded_file(int descriptor,
                                          ProcessPredicate accepts,
                                          const ExpandedFileLimits& limits,
                                          ExpandedLoadError* error) {
    if (accepts == nullptr) {
        return Status(StatusCode::INVALID_ARGUMENT, "no predicate");
    }
    return read_whole(descriptor, limits, [&](std::string_view text) {
        return load_expanded_config(text, accepts, limits, error);
    });
}

namespace {

// Appends `text` to `sha` through a block, as a char is not a byte type the
// hash takes (ConfigIdStream does the same).
void hash_text(Sha256& sha, std::string_view text) noexcept {
    constexpr std::size_t BLOCK_BYTES = 4096;
    std::array<std::uint8_t, BLOCK_BYTES> block{};
    std::size_t used = 0;
    for (const char character : text) {
        block.at(used) = static_cast<std::uint8_t>(character);
        if (++used == block.size()) {
            sha.update(block);
            used = 0;
        }
    }
    sha.update(std::span<const std::uint8_t>(block).first(used));
}

// Whether the key `name` at `depth` starts a member that the identity cuts
// out: the outer `config_id`, or `scan_period` in `process_settings`.
bool identity_cuts(std::string_view name, std::size_t depth,
                   bool in_settings) noexcept {
    constexpr std::size_t OUTER = 1;
    constexpr std::size_t SETTINGS = 2;
    return (depth == OUTER && name == "config_id") ||
           (in_settings && depth == SETTINGS && name == "scan_period");
}

}  // namespace

std::optional<Sha256Digest> expanded_identity(std::string_view text) {
    json::ReaderLimits limits;
    limits.bytes = text.size();
    limits.depth = EXPANDED_MAX_DEPTH;
    limits.string_bytes = text.size();
    limits.key_bytes = text.size();
    json::Reader reader(text, limits);
    const auto next = [&reader]() -> std::optional<json::Token> {
        Result<json::Token> token = reader.next();
        return token.ok() ? std::optional(token.value()) : std::nullopt;
    };
    if (next() != json::Token::BEGIN_OBJECT) {
        return std::nullopt;
    }
    // The members cut out: `config_id` of the outer object (depth 1) and
    // `scan_period` of `process_settings` (depth 2), each from its key to
    // the next key of its object or to the object's end. The text is read
    // up to the end of `process_settings`, which comes after `config_id`.
    constexpr std::size_t OUTER = 1;
    struct Cut {
        std::size_t begin = 0;
        std::size_t end = 0;
        std::size_t depth = 0;
    };
    std::array<Cut, 2> cuts{};
    std::size_t made = 0;
    bool open_cut = false;
    bool in_settings = false;
    for (;;) {
        const std::optional<json::Token> token = next();
        if (!token || *token == json::Token::END) {
            return std::nullopt;
        }
        const std::size_t depth = reader.depth();
        const bool key = *token == json::Token::KEY;
        if (open_cut && ((key && depth == cuts.at(made - 1).depth) ||
                         (*token == json::Token::END_OBJECT &&
                          depth == cuts.at(made - 1).depth - 1))) {
            cuts.at(made - 1).end = reader.offset();
            open_cut = false;
        }
        if (key && made < cuts.size() &&
            identity_cuts(reader.text(), depth, in_settings)) {
            cuts.at(made) = Cut{.begin = reader.offset(), .depth = depth};
            ++made;
            open_cut = true;
        }
        if (key && depth == OUTER) {
            in_settings = reader.text() == "process_settings";
        }
        if (in_settings && *token == json::Token::END_OBJECT &&
            depth == OUTER) {
            break;
        }
    }
    Sha256 sha;
    std::size_t from = 0;
    for (std::size_t i = 0; i < made; ++i) {
        hash_text(sha, text.substr(from, cuts.at(i).begin - from));
        from = cuts.at(i).end;
    }
    hash_text(sha, text.substr(from));
    return sha.finish();
}

bool resolve_process_settings(ProcessSettings& settings,
                              std::string_view process) {
    const std::optional<std::int64_t> limit =
        duration_ns_in(settings.generation_change_limit,
                       MIN_GENERATION_CHANGE_MS, MAX_GENERATION_CHANGE_MS);
    const std::optional<std::int64_t> grace =
        duration_ns_in(settings.control_attach_grace, 0, MAX_ATTACH_GRACE_MS);
    if (!limit || !grace || settings.cpus.size() > EXPANDED_MAX_CPUS ||
        settings.io_priority.has_value() != (process == IO_PROCESS) ||
        settings.scan_period.has_value() != (process == IO_PROCESS)) {
        return false;
    }
    std::optional<std::int64_t> priority;
    if (settings.io_priority) {
        priority =
            integer_in(*settings.io_priority, MIN_IO_PRIORITY, MAX_IO_PRIORITY);
        if (!priority) {
            return false;
        }
    }
    std::optional<std::int64_t> period;
    if (settings.scan_period) {
        period = scan_period_ns_of(*settings.scan_period);
        if (!period) {
            return false;
        }
    }
    std::vector<std::uint32_t> numbers;
    numbers.reserve(settings.cpus.size());
    for (const std::string& cpu : settings.cpus) {
        const std::optional<std::int64_t> number = integer_in(cpu, 0, MAX_CPU);
        if (!number) {
            return false;
        }
        numbers.push_back(static_cast<std::uint32_t>(*number));
    }
    settings.generation_change_limit_ns = *limit;
    settings.control_attach_grace_ns = *grace;
    settings.cpu_numbers = std::move(numbers);
    settings.io_priority_value = priority;
    settings.scan_period_ns = period;
    return true;
}

}  // namespace scada::conf
