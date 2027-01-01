#ifndef SCADA_CONF_EXPANDED_CONFIG_H
#define SCADA_CONF_EXPANDED_CONFIG_H

// The expanded file `expanded/<process>.json` of a committed version: the
// interface between `scada-conf` and the drivers and `scada-io`
// (configuration schemas contract 13.3; decision D-192). This type writes it
// and reads it, and nothing else does.
//
// What a process gets: the channels of its protocol as stage 4 expanded
// them, and the outputs whose target is a point of those channels, each
// with its fail-safe actions as written or by their defaults. Every node
// keeps the text, style, type, file, line and column it had in the tree, and
// the device instance it belongs to, so that a driver places a diagnostic
// exactly as validation does (`expanded_diagnostic`).

#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/conf/expand.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {

inline constexpr std::string_view EXPANDED_FORMAT = "scada-expanded";
// The format this version writes, and the oldest it reads (13.3: its own and
// the one before; 1 is the first).
inline constexpr std::string_view EXPANDED_FORMAT_VERSION = "1";
// The `writer` of the files this build writes: `scada-conf <version>`.
extern const std::string_view EXPANDED_WRITER;

// The limits of an expanded file (13.3), checked by the loader before the
// work they bound and by `scada-conf` on the file it writes (CF-1016).
//
// A node is a node of the configuration: a map, a sequence, a scalar or a
// key, as in a Document. The JSON that encodes a node, the header and the
// fail-safe table are not nodes; the header's tables have their own bounds
// (`files`, `instances`, `outputs`), and no count of the header reserves
// more than the file's size allows.
// Every node of a file is a node of the expanded tree (at most 4,000,000,
// D-114), or of an outputs file or enums.yaml (at most 4,000,000 with the
// rest of the tree, 1.3), each at most once: the process's tables of
// enums.yaml are in one section, not copied per device (13.3). So a tree
// that 1.3 accepts never passes `nodes`, and the schemas bound a point to
// 12 levels in the file, so neither does it pass `depth` (D-192).
inline constexpr std::size_t EXPANDED_MAX_BYTES = std::size_t{64} << 20U;
inline constexpr std::size_t EXPANDED_MAX_NODES = 8'000'000;
inline constexpr std::size_t EXPANDED_MAX_DEPTH = 32;
inline constexpr std::size_t EXPANDED_MAX_SCALAR_BYTES = std::size_t{64} << 10U;
inline constexpr std::size_t EXPANDED_MAX_KEY_BYTES = 64;
inline constexpr std::size_t EXPANDED_MAX_FILES = 20'000;
inline constexpr std::size_t EXPANDED_MAX_INSTANCES = 10'000;
inline constexpr std::size_t EXPANDED_MAX_OUTPUTS = 250'000;
// The CPUs of `process_settings`: the entries of one sequence (1.3).
inline constexpr std::size_t EXPANDED_MAX_CPUS = 65'536;
// The queue sources of a process: its command queues, at most 126 (tag
// database contract 8.4; CF-1004).
inline constexpr std::size_t EXPANDED_MAX_SOURCES = 126;
// A queue source: `cmd`, or a task's short name T(task) of 12 bytes at most
// (12.3).
inline constexpr std::size_t EXPANDED_MAX_SOURCE_BYTES = 12;

struct ExpandedFileLimits {
    std::size_t bytes = EXPANDED_MAX_BYTES;
    std::size_t nodes = EXPANDED_MAX_NODES;
    // Collections open at once, the root collection counted as 1.
    std::size_t depth = EXPANDED_MAX_DEPTH;
    // A scalar's text and a key, in bytes (1.3).
    std::size_t scalar_bytes = EXPANDED_MAX_SCALAR_BYTES;
    std::size_t key_bytes = EXPANDED_MAX_KEY_BYTES;
    // The names in the file table: the files of a tree (1.3).
    std::size_t files = EXPANDED_MAX_FILES;
    // The device instances: the devices of a unit (`limits.max_devices`,
    // at most 10,000, CF-1002).
    std::size_t instances = EXPANDED_MAX_INSTANCES;
    // The outputs, and with them the fail-safe table: each output has at
    // least four tags (`.mode`, `.status`, `.req_manual`, `.req_auto`;
    // 12.5) within `limits.max_tags`, at most 1,000,000.
    std::size_t outputs = EXPANDED_MAX_OUTPUTS;
};

// What an output's target writer does on an orderly stop, on control lost
// and on a generation change (7.4), and how it repeats a fail-safe write
// (7.2), each as written or by its default (`fail_safe_actions`, ruling
// O-12; one place for every default). `output` is the output's `name`, so
// that an entry cannot be taken for another output's.
// `control_loss_after` is the delay of `on_control_loss`: a duration from
// 0s to 10m, given for `safe` and `release`, empty or given for `hold`.
// `release` is for a setpoint only. `failsafe_retry` is a duration from 1s
// to 60s, `failsafe_max_refusals` a whole number from 1 to 10.
// The fail-safe latch of `on_control_loss` (7.2; D-401): `latch_after` a
// whole number from 0 to 100, 0 for a `hold` action; `latch_window` a
// duration from 1m to 24h; `latch_clear_after` a duration from 0s to 24h.
struct FailSafeActions {
    std::string output;
    std::string on_shutdown;
    std::string on_control_loss;
    std::string control_loss_after;
    std::string on_generation_change;
    std::string failsafe_retry;
    std::string failsafe_max_refusals;
    std::string latch_after;
    std::string latch_window;
    std::string latch_clear_after;

    friend bool operator==(const FailSafeActions&,
                           const FailSafeActions&) = default;
};

// The area authority of one output (7.1), for the driver framework's check
// 6 (driver interface contract 8.2): resolved from the output's area, the
// default of `local_blocks_auto` included, so that a driver defaults none
// of it. `output` and `area` name the output and its area.
struct OutputAuthority {
    std::string output;
    std::string area;
    // "true" or "false": the area's `authority.local_blocks_auto`.
    std::string local_blocks_auto;
    // The area's `authority.local_panel.input`, a tag name, or empty when
    // the area has no local panel; "true" needs one (CF-718).
    std::string panel_input;
    // "true" or "false", the value of `panel_input` that means local;
    // empty exactly when `panel_input` is.
    std::string panel_active;
    // Where the area is named in areas.yaml, so that a driver places a
    // refusal of the authority on the area; its file is in the file table.
    Location at;

    friend bool operator==(const OutputAuthority&,
                           const OutputAuthority&) = default;
};

// The range of `scan_period` (13.3; the owner's cap, D-317), in ms. The low
// end is also the period of a tree without a task, and of the default tasks.
inline constexpr std::uint64_t MIN_SCAN_PERIOD_MS = 10;
inline constexpr std::uint64_t MAX_SCAN_PERIOD_MS = 100;

// The settings of `system.yaml` that a process acts on (13.3), resolved:
// each as written in the tree, or its default (`scada/conf/defaults.h`) when
// the tree does not give it, as text like every other value, so that a
// driver defaults none of them itself.
struct ProcessSettings {
    // `data_plane.generation_change_limit`: a duration from 1s to 60s.
    std::string generation_change_limit;
    // `data_plane.processes.<process>.control_attach_grace`: a duration
    // from 0s to 600s.
    std::string control_attach_grace;
    // `realtime.cpus`: CPU numbers from 0 to 4095, as written, in their
    // order; none when the tree gives none.
    std::vector<std::string> cpus;
    // `realtime.io_priority`, from 2 to 98: for the process `io` only, and
    // always there for it.
    std::optional<std::string> io_priority;
    // The period of `scada-io`'s scan, computed at validation (13.3, D-317):
    // the shortest control task period, capped, in the canonical text
    // `<n>ms`, from MIN_SCAN_PERIOD_MS to MAX_SCAN_PERIOD_MS. For the
    // process `io` only, and always there for it.
    std::optional<std::string> scan_period;

    // The same values read and checked from the text by
    // `resolve_process_settings`, which the writer's caller and the loader
    // run, so that a driver parses none of the text itself (a hex CPU read
    // wrongly would pin a real-time thread to another CPU): durations in
    // nanoseconds, the CPU numbers in their order, the priority, the scan
    // period in nanoseconds.
    std::int64_t generation_change_limit_ns = 0;
    std::int64_t control_attach_grace_ns = 0;
    std::vector<std::uint32_t> cpu_numbers;
    std::optional<std::int64_t> io_priority_value;
    std::optional<std::int64_t> scan_period_ns;

    friend bool operator==(const ProcessSettings&,
                           const ProcessSettings&) = default;
};

// Checks the text of `settings` for the process `process` (each value in
// its key's range, section 3; `io_priority` and `scan_period` for `io` and no
// other, the period only as `[1-9][0-9]*ms`, 13.3) and sets the parsed values
// from it. False, with `settings` unchanged, for a text
// outside its form.
[[nodiscard]] bool resolve_process_settings(ProcessSettings& settings,
                                            std::string_view process);

// One expanded file in memory.
struct ExpandedConfig {
    std::string process;
    // The build of `scada-conf` that wrote it.
    std::string writer;
    // `config_id` (12.8) and `config_hash` (12.7) in lower-case hex;
    // `config_hash` is nothing for an offline validation (13.1).
    std::string config_id;
    std::optional<std::string> config_hash;
    // The secrets the process may read (2.6). Always empty in this version:
    // a secret reference is CF-214.
    std::vector<std::string> secrets;
    // The configuration, one Document:
    //
    //   channels: [ <each channel of the process's protocol, as in
    //               ExpandedTree> ]
    //   outputs:  [ <each output whose target is a point of those
    //               channels, as written> ]        (only if there is one)
    //
    // Positions index `tree.document.files()`, the paths of the tree's
    // files that the nodes came from. `instance_of` and `instances` are as
    // in ExpandedTree, for the nodes of a device; an output belongs to no
    // instance. `computed` and `from_defaults` are empty: they serve the
    // checks of validation only.
    ExpandedTree tree;
    // The fail-safe actions of each item of `outputs`, in its order.
    std::vector<FailSafeActions> fail_safe;
    // The area authority of each item of `outputs`, in its order.
    std::vector<OutputAuthority> authority;
    // The sources of the process's command queues (12.3): `cmd` first when
    // `cmd.<protocol>.cmd` exists, then T(task) of each control task that
    // drives one of its outputs, sorted by their bytes, each once. Empty: no
    // command queue, so no command thread.
    std::vector<std::string> sources;
    // Required in format 1, as `authority` and `sources` are: a file
    // without them is refused (13.3).
    ProcessSettings process_settings;
};

// The number of nodes and the depth of `config`, the measures of `nodes`
// and `depth` in ExpandedFileLimits.
struct ExpandedMeasure {
    std::size_t nodes = 0;
    std::size_t depth = 0;
};
[[nodiscard]] ExpandedMeasure measure(const ExpandedConfig& config);

// The text of the expanded file of `config` (D-192 gives the encoding).
// Fails with INVALID_ARGUMENT when `config` is not one this type can read
// back: a text that is not UTF-8 or holds U+0000, a position outside the
// file table, an instance outside its table, a fail-safe table that does
// not pair with `outputs` by name or holds an action the loader refuses,
// process settings outside their ranges or with `io_priority` or `scan_period`
// given for a process other than `io` or missing for `io`, an authority table
// that does not pair with `outputs` by name and area or holds a value outside
// its form, sources outside their form or order, a field of the wrong form;
// with OUT_OF_RANGE as soon as the text would pass `max_bytes`, so that no more
// than that is ever held; with RESOURCE_EXHAUSTED when memory runs out. The
// node and depth limits are not checked here: `scada-conf` compares `measure`
// with them first.
[[nodiscard]] Result<std::string> write_expanded_config(
    const ExpandedConfig& config, std::size_t max_bytes = EXPANDED_MAX_BYTES);

// Why `load_expanded_config` refused a file: the byte offset and a reason
// for the log. The returned Status says which kind (DATA_CORRUPT for a file
// outside the format, OUT_OF_RANGE for a limit, UNSUPPORTED for another
// format version).
struct ExpandedLoadError {
    std::size_t offset = 0;
    std::string reason;
};

// Reads the expanded file of `process` as a whole, or refuses it as a
// whole (13.3): nothing of a file that breaks a limit, is cut short, is of
// another format or format version (UNSUPPORTED), or of another process
// (DATA_CORRUPT), is returned. `text` is untrusted. No exception leaves:
// memory that cannot be had is RESOURCE_EXHAUSTED.
[[nodiscard]] Result<ExpandedConfig> load_expanded_config(
    std::string_view text, std::string_view process,
    const ExpandedFileLimits& limits = {}, ExpandedLoadError* error = nullptr);

// Reads the expanded file open on `descriptor` (13.1 passes it as descriptor 3)
// and loads it as `load_expanded_config` does: the descriptor must be a regular
// file (`fstat`), of at most `limits.bytes`, which is checked before any
// byte is read; it is read in full from offset 0, and a file that changes
// size while it is read is refused. The one read path of the drivers'
// check mode and run time (D-192). IO_ERROR for a read that fails,
// FAILED_PRECONDITION for a descriptor that is no regular file. With
// `identity`, a file loaded also gives its `expanded_identity` there, taken
// from the text before it is freed (D-324).
[[nodiscard]] Result<ExpandedConfig> read_expanded_file(
    int descriptor, std::string_view process,
    const ExpandedFileLimits& limits = {}, ExpandedLoadError* error = nullptr,
    std::optional<Sha256Digest>* identity = nullptr);

// The identity of an expanded file's text for a live reload (D-324): the
// SHA-256 of the text with two members cut out, the outer `config_id`,
// which every version's file carries as its own, and
// `process_settings.scan_period`; each from its key up to the token that
// follows its value. Two files of the same process whose texts differ only
// in those members have the same identity; any other difference, even of
// one byte, gives another. The text is read as JSON only up to the end of
// `process_settings`, and the rest is hashed as it is. None for a text that
// is not a JSON object with an object `process_settings`. Called on the
// loader thread with the text that `read_expanded_file` read.
[[nodiscard]] std::optional<Sha256Digest> expanded_identity(
    std::string_view text);

// Whether a reader takes the expanded file of `process`, a name the loader
// has already found to be a process name (`is_loading_process`).
using ProcessPredicate = bool (*)(std::string_view process) noexcept;

// As `load_expanded_config` and `read_expanded_file`, for a reader that does
// not know the process in advance: a driver's check mode, which takes the
// process from the file and accepts any of its own protocol (configuration
// schemas 13.1; the review of 8a-4, Q2). A file whose process `accepts`
// refuses is DATA_CORRUPT, as a file of another process is above.
[[nodiscard]] Result<ExpandedConfig> load_expanded_config(
    std::string_view text, ProcessPredicate accepts,
    const ExpandedFileLimits& limits = {}, ExpandedLoadError* error = nullptr);
[[nodiscard]] Result<ExpandedConfig> read_expanded_file(
    int descriptor, ProcessPredicate accepts,
    const ExpandedFileLimits& limits = {}, ExpandedLoadError* error = nullptr);

}  // namespace scada::conf

#endif  // SCADA_CONF_EXPANDED_CONFIG_H
