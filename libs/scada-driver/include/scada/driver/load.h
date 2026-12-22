#ifndef SCADA_DRIVER_LOAD_H
#define SCADA_DRIVER_LOAD_H

// Loading the compiled configuration of a generation (driver interface
// contract 10; configuration schemas contract 13.3, 13.5; slice 8a-3 of
// #104): the version a generation belongs to, its expanded file read
// through the one read path of the drivers (D-192), checked against the
// version and the generation, and compiled with the zone files of the zone
// directory. Not real-time: it reads files and allocates, on the loader
// thread.

#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/confstore/store.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/zone_table.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::driver {

// The zone directory of a running driver and of its check mode, one and the
// same (D-185, D-130; the review of 8a-3, S2): the build's
// SCADA_ZONEINFO_DIR. TZDIR, a development override of `ZoneTable::build`,
// is not read here.
[[nodiscard]] std::string_view zone_directory() noexcept;

// The zones of a compile, read from one directory through the bounded zone
// file reader (`zone_file.h`; D-130, D-185), and the SHA-256 of what was
// read, for the start log (the review of 8a-3, Q4). One loader thread uses
// it: `zone` records the files it read.
class DirectoryZones final : public ZoneSource {
public:
    explicit DirectoryZones(std::string directory);

    // The table of `name`, from its file in the directory, as
    // `ZoneTable::build` makes it.
    [[nodiscard]] Result<ZoneTable> zone(
        std::string_view name) const noexcept override;
    [[nodiscard]] bool transient_failure() const noexcept override {
        return transient_;
    }

    // The directory read.
    [[nodiscard]] const std::string& directory() const noexcept {
        return directory_;
    }

    // SHA-256, in lower-case hex, of every zone file read, by name in byte
    // order: the name, a NUL byte, the file's length as 8 bytes, its bytes.
    // The digest of nothing when no zone was read.
    [[nodiscard]] std::string digest() const;
    // The names of the zone files read, in byte order. Allocates.
    [[nodiscard]] std::vector<std::string> names() const;

private:
    std::string directory_;
    // The files read, by name. `zone` is const in the interface; the
    // record is the reader's own, on one thread.
    mutable std::map<std::string, std::vector<std::byte>, std::less<>> read_;
    mutable bool transient_ = false;
};

// How a load ended.
enum class LoadOutcome : std::uint8_t {
    // Checked and compiled: the configuration of the generation.
    LOADED,
    // No version up to `active` carries the generation's `config_hash`
    // (CS 13.5, "no matching version").
    NO_MATCH,
    // The version of the generation is damaged: its `meta.json` or its
    // expanded file is missing or refused, or the two disagree, or the file
    // is of another generation. The store fails closed (13.5).
    DAMAGED,
    // The file was read and checked, and the compile refused it: a fault of
    // this build, since `scada-conf` checked it (CS 13.1; DI 12).
    REFUSED,
    // The version or its file could not be read for a reason that passes
    // (the lead's ruling on slice 9, Q6; D-213): EIO, no memory, no
    // descriptor (ENOMEM, EMFILE, ENFILE), a file that changed while it
    // was read, a zone file not readable now. The driver retries it with
    // its back-off, `config_state` 0 meanwhile: not a refusal, at the
    // start and at a reload alike (D-292). EACCES is DAMAGED
    // ("permissions"); ENOENT is retried once inside the load (a version
    // removed by retention under it), then DAMAGED.
    UNREADABLE,
    // Never from a load: at the start, the store is present but cannot be
    // used (a link loop, too long a path, not a directory, no permission;
    // D-320, #442). The driver attaches and refuses with CASE
    // `store_unusable`, `config_id` 0 since no version was read, and opens
    // the store again every 5 s until it can be used.
    STORE_UNUSABLE,
};

// What `load_generation` gives. `config_id` and `version` are what
// `config_state` 2 goes with (the review of 8a-3, Q3): none for NO_MATCH;
// the version's, from its `meta.json`, for DAMAGED when that was read;
// the file's for REFUSED.
struct Loaded {
    LoadOutcome outcome = LoadOutcome::DAMAGED;
    // LOADED only.
    std::unique_ptr<CompiledConfig> config;
    // 0: none.
    confstore::VersionNumber version = 0;
    // Lower-case hex; empty: none.
    std::string config_id;
    std::string config_hash;
    // Why, for the log: NO_MATCH, DAMAGED and UNREADABLE say what was
    // found; REFUSED gives the count of errors.
    std::string reason;
    // REFUSED: every diagnostic of the compile (`compile_file`), each placed
    // as validation places it; the log keeps the first MAX_LOAD_ERRORS
    // (`refused_records`).
    conf::Report report;
    // The expanded file's size in bytes when it was opened; 0: not known.
    std::uint64_t file_bytes = 0;
};

// The most compile errors the start's log record of a refused load carries.
inline constexpr std::size_t MAX_LOAD_ERRORS = 20;

// What `compile_file` gives: `config` when `status` is OK, and every
// diagnostic, errors and warnings, as validation places them.
struct FileCompile {
    Status status;
    std::unique_ptr<CompiledConfig> config;
    conf::Report report;
};

// The one compile of the start and of the check mode (the review of 8a-4):
// `compile_config` with the file's own sources and `zones`, the file freed
// before the devices are planned (D-185); every refusal, the shape of each
// output's target included, is a diagnostic (CF-641 to CF-699). OK with
// `config`; INVALID_ARGUMENT for a refusal, with at least one error in
// `report` unless the compile failed some other way; RESOURCE_EXHAUSTED for
// memory. Never throws.
[[nodiscard]] FileCompile compile_file(
    std::unique_ptr<conf::ExpandedConfig> file, const FrameProtocol& protocol,
    const ZoneSource& zones) noexcept;
// As above, with a HAL's binding keys (`scada-io` and its stop step;
// D-251, D-274).
[[nodiscard]] FileCompile compile_file(
    std::unique_ptr<conf::ExpandedConfig> file, const Hal& hal,
    const ZoneSource& zones) noexcept;

// Loads the configuration of `process` for the generation whose header
// carries `config_hash`: the version of that generation (13.5, through
// `Store::version_for_generation`), opened once; its `expanded/<process>.json`
// read whole through `conf::read_expanded_file` and its text freed before
// the compile (D-192; the review of 8a-3, S3); `meta.json` and the file
// with the same `config_id`, the file with `config_hash`; then the compile
// that frees the file before it plans (D-185), with the file's own sources
// and `zones`. Never throws; memory that cannot be had is DAMAGED with a
// reason that says so.
[[nodiscard]] Loaded load_generation(const confstore::Store& store,
                                     std::string_view process,
                                     std::string_view config_hash,
                                     const FrameProtocol& protocol,
                                     const ZoneSource& zones) noexcept;
// As above, compiled with a HAL (D-274).
[[nodiscard]] Loaded load_generation(const confstore::Store& store,
                                     std::string_view process,
                                     std::string_view config_hash,
                                     const Hal& hal,
                                     const ZoneSource& zones) noexcept;

// A version's expanded file, held open so that it can be loaded again
// after retention removed its version (D-223): an open file stays readable
// after its name is gone.
struct HeldFile {
    Fd file;
    confstore::VersionNumber version = 0;
    // From the version's `meta.json`; lower-case hex.
    std::string config_id;
    std::string config_hash;
    std::uint64_t bytes = 0;  // its size when opened
};

// Opens `expanded/<process>.json` of version `number`, beneath its
// directory and never through a link, to be held (D-223). The store's
// errors; an open or fstat that fails as `hold_open_status` says; DATA_CORRUPT
// when it is no regular file. May throw std::bad_alloc.
[[nodiscard]] Result<HeldFile> hold_version_file(
    const confstore::Store& store, confstore::VersionNumber number,
    std::string_view process);

// Opens the version `active` names once and, from that one open, holds
// its `expanded/<process>.json` as `hold_version_file` does: nothing when
// that version has no file of the process (no channel), so that `active`
// moving between the look and the hold cannot mix two versions (the
// systems review of PR 361). The store's errors; DATA_CORRUPT when
// something other than a regular file is at the file's path. May throw
// std::bad_alloc.
[[nodiscard]] Result<std::optional<HeldFile>> hold_active_file(
    const confstore::Store& store, std::string_view process);

// Loads the configuration from `held` as `load_generation` loads the file
// it opens: read whole from offset 0, its `config_id` and `config_hash`
// checked against the version's, compiled. The descriptor stays open, so
// the same file can be loaded again. Never throws.
[[nodiscard]] Loaded load_held(const HeldFile& held, std::string_view process,
                               const FrameProtocol& protocol,
                               const ZoneSource& zones) noexcept;
// As above, compiled with a HAL (D-274).
[[nodiscard]] Loaded load_held(const HeldFile& held, std::string_view process,
                               const Hal& hal,
                               const ZoneSource& zones) noexcept;

// Whether the version `active` names holds `expanded/<process>.json`: a
// process without one has no channel and is in no generation's process
// table (CS 13.3, 13.7; the review of 8a-3, B1). NOT_FOUND when there is no
// `active`; DATA_CORRUPT when something other than a regular file is at the
// file's path (a link, a directory): a damaged version, which the start
// reports as `driver-config-refused`, CASE `damaged_version`, at ERROR, and
// never takes for "no file" (the review of PR 252, S2); the store's errors
// otherwise.
[[nodiscard]] Result<bool> active_has_file(const confstore::Store& store,
                                           std::string_view process);

// The `config_id` system tag (DI 11.1): the first 64 bits of the
// configuration's `config_id`, from its first 16 hex digits; nothing if it
// has fewer or another character.
[[nodiscard]] std::optional<std::uint64_t> config_id_tag(
    std::string_view config_id) noexcept;

// One record of the start log: its severity, its message and its fields,
// MESSAGE_ID first. Every record fits the Logger (`fits_logger`).
struct StartRecord {
    LogLevel level = LogLevel::NOTICE;
    std::string message;
    std::vector<std::pair<std::string, std::string>> fields;
};

// What the start log says beside the configuration.
struct LoadContext {
    confstore::VersionNumber version = 0;
    std::string zone_directory;
    std::string zone_digest;
    // The zones read, by name in byte order: what a reuse reads again to
    // compare the digest (D-213).
    // NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it where a designated initializer leaves the member out
    std::vector<std::string> zone_names{};
};

// The most records of each kind about single outputs in the start log;
// past it one summary line counts the rest (the review of 8a-3, Q3).
inline constexpr std::size_t MAX_OUTPUT_RECORDS = 64;

// The start log of a loaded configuration (DI 8.13 interim, 10, 11.3;
// D-185, D-258; the review of 8a-3, Q3, Q4):
//   driver-config-loaded           NOTICE: CONFIG_ID, CONFIG_HASH, VERSION,
//                                  CHANNELS, OUTPUTS, ZONE_DIR, ZONE_SHA256;
//   driver-output-held             WARNING, one per output whose commands
//                                  check 3 refuses, R-22 or its protocol's
//                                  hold (0.15): OUTPUT, TARGET, RULE,
//                                  ACTION, and REASON for the protocol's;
//   driver-control-loss-not-acted  WARNING, one per output whose
//                                  `on_control_loss` is not `hold`: OUTPUT,
//                                  ACTION, AFTER;
//   driver-late-change-not-acted   WARNING, one per `hold` output with a
//                                  safe write, which G6 would send safe at
//                                  a late generation change (phase 5;
//                                  D-213): OUTPUT;
// each kind of output record capped at MAX_OUTPUT_RECORDS, with a summary
// (`driver-output-held-more`, `driver-control-loss-more`,
// `driver-late-change-more`: COUNT, WARNING) for the rest. OUTPUT and TARGET
// can be longer than a field holds; the message names them whole.
[[nodiscard]] std::vector<StartRecord> start_log(const CompiledConfig& config,
                                                 const LoadContext& context);

// How a load ends when the version's expanded file at `path` cannot be
// opened with errno `error` (the lead's ruling on slice 9, Q6; D-213):
// ENOENT is DAMAGED, tried once more first (`retry_once`: the version may
// have been removed by retention since it was chosen); EACCES is DAMAGED
// with a reason that starts "permissions"; EIO, ENOMEM, EMFILE and ENFILE
// are UNREADABLE, retried by the driver; anything else is DAMAGED.
struct OpenFailure {
    LoadOutcome outcome = LoadOutcome::DAMAGED;
    std::string reason;
    bool retry_once = false;
};
[[nodiscard]] OpenFailure open_failure(int error, std::string_view path);

// The status of a hold (`hold_version_file`, `hold_active_file`) whose open
// or fstat failed with errno `error`, classified as `open_failure` classifies
// a load's (the review of PR 429; D-292, 12A): EIO is IO_ERROR and ENOMEM,
// EMFILE and ENFILE are RESOURCE_EXHAUSTED, which pass; ENOENT is
// NOT_FOUND, ELOOP DATA_CORRUPT, EACCES PERMISSION_DENIED and anything else
// DATA_CORRUPT, which do not. The message is a literal.
[[nodiscard]] Status hold_open_status(int error) noexcept;

// What a generation change keeps of an output of the configuration it
// leaves, which is freed before the new one loads (D-213).
struct OutputShutdown {
    std::string name;
    FailSafeAction on_shutdown = FailSafeAction::NOT_COMPILED;
    // `hold` at a generation change with a safe write: G6 would send it
    // safe past the limit (CS 13.5).
    bool late_safe = false;
    // CompiledOutput::held: the protocol cannot write the output, so no
    // fail-safe write of it can be carried out (D-258).
    HeldReason held;
    // CompiledOutput::local.
    bool local = false;
};

// Every output of `config`, in the order of its channels and devices.
[[nodiscard]] std::vector<OutputShutdown> output_shutdowns(
    const CompiledConfig& config);

// The records of the outputs of `old` that `now` no longer has (DI
// 8.13.1: their old `on_shutdown` at G3, which phase 2 does not carry out;
// D-213): `driver-output-removed` (OUTPUT, ON_SHUTDOWN), NOTICE for `hold`
// and WARNING otherwise, capped at MAX_OUTPUT_RECORDS with the summary
// `driver-output-removed-more` (COUNT).
[[nodiscard]] std::vector<StartRecord> removed_output_records(
    std::span<const OutputShutdown> old, const CompiledConfig& now);

// The records of a generation change past `limit_ns` (reference 5.5, G6;
// the lead's ruling on slice 9, Q2; D-213), all WARNING: first
// `driver-generation-change-late` (LIMIT_MS, OUTPUTS), then one
// `driver-generation-change-late-output` (OUTPUT) per output of `old`
// with `late_safe`, left held, capped at MAX_OUTPUT_RECORDS with the
// summary `driver-generation-change-late-more` (COUNT).
[[nodiscard]] std::vector<StartRecord> late_change_records(
    std::span<const OutputShutdown> old, std::int64_t limit_ns);

// The most records one compile error is split into when its text is
// longer than a message holds; the rest of a longer one is cut.
inline constexpr std::size_t MAX_ERROR_PARTS = 8;

// The records of a load that ended without a configuration, all at ERROR
// (the review of PR 252, S1): first `driver-config-refused` with CASE
// (`no_matching_version`, `damaged_version`, `compile_refused`,
// `unreadable` for a load retried, D-213, `store_unusable`, D-320),
// CONFIG_ID,
// VERSION, CONFIG_HASH, REASON (whole in the message) and ERRORS (how many
// the compile gave); then one `driver-config-refused-error` per kept error,
// CONFIG_ID and INDEX (from 1), its full text the message. A text longer
// than a message is split at character boundaries into at most
// MAX_ERROR_PARTS records, each with PART (`2/3`).
[[nodiscard]] std::vector<StartRecord> refused_records(const Loaded& loaded);

// Whether the Logger takes `record` without omitting or cutting anything
// that is not also in the message: at most LOG_MAX_FIELDS fields, each key
// valid (`is_valid_log_key`), the message at most LOG_MAX_MESSAGE_BYTES, and
// each value at most LOG_MAX_VALUE_BYTES or found whole in the message.
[[nodiscard]] bool fits_logger(const StartRecord& record) noexcept;

// The words of RULE in `driver-output-held`, in this order: the
// protocol's hold (DI 8.2 check 3, 0.15; its reason in REASON), then the
// rules of R-22 (DI 8.13 interim).
inline constexpr std::string_view RULE_PROTOCOL = "protocol";
inline constexpr std::string_view RULE_ON_SHUTDOWN = "on_shutdown";
// A local output's only: an action its HAL compile left not compiled
// (D-274).
inline constexpr std::string_view RULE_ON_CONTROL_LOSS = "on_control_loss";
inline constexpr std::string_view RULE_ON_GENERATION_CHANGE =
    "on_generation_change";
inline constexpr std::string_view RULE_REFRESH = "refresh";

}  // namespace scada::driver

#endif  // SCADA_DRIVER_LOAD_H
