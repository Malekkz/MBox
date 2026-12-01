#ifndef SCADA_DRIVER_LOAD_H
#define SCADA_DRIVER_LOAD_H

// Loading the compiled configuration of a generation (driver interface
// contract 10; configuration schemas contract 13.3, 13.5; slice 8a-3 of
// #104): the version a generation belongs to, its expanded file read
// through the one read path of the drivers (D-192), checked against the
// version and the generation, and compiled with the zone files of the zone
// directory. Not real-time: it reads files and allocates, on the loader
// thread.

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/store.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/protocol.h"
#include "scada/driver/zone_table.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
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

    // The directory read.
    [[nodiscard]] const std::string& directory() const noexcept {
        return directory_;
    }

    // SHA-256, in lower-case hex, of every zone file read, by name in byte
    // order: the name, a NUL byte, the file's length as 8 bytes, its bytes.
    // The digest of nothing when no zone was read.
    [[nodiscard]] std::string digest() const;

private:
    std::string directory_;
    // The files read, by name. `zone` is const in the interface; the
    // record is the reader's own, on one thread.
    mutable std::map<std::string, std::vector<std::byte>, std::less<>> read_;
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
    // Why, for the log: NO_MATCH and DAMAGED say what was found; REFUSED
    // gives the first error.
    std::string reason;
    // REFUSED: the compile's errors, at most MAX_LOAD_ERRORS, each placed
    // as validation places it.
    std::vector<std::string> errors;
};

// The most compile errors a refused load keeps for the log.
inline constexpr std::size_t MAX_LOAD_ERRORS = 20;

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

// Whether the version `active` names holds `expanded/<process>.json`: a
// process without one has no channel and is in no generation's process
// table (CS 13.3, 13.7; the review of 8a-3, B1). NOT_FOUND when there is no
// `active`; the store's errors otherwise.
[[nodiscard]] Result<bool> active_has_file(const confstore::Store& store,
                                           std::string_view process);

// The `config_id` system tag (DI 11.1): the first 64 bits of the
// configuration's `config_id`, from its first 16 hex digits; nothing if it
// has fewer or another character.
[[nodiscard]] std::optional<std::uint64_t> config_id_tag(
    std::string_view config_id) noexcept;

// One record of the start log: its message and its fields, MESSAGE_ID
// first.
struct StartRecord {
    std::string message;
    std::vector<std::pair<std::string, std::string>> fields;
};

// What the start log says beside the configuration.
struct LoadContext {
    confstore::VersionNumber version = 0;
    std::string zone_directory;
    std::string zone_digest;
};

// The most records of each kind about single outputs in the start log;
// past it one summary line counts the rest (the review of 8a-3, Q3).
inline constexpr std::size_t MAX_OUTPUT_RECORDS = 64;

// The start log of a loaded configuration (DI 8.13 interim, 10, 11.3;
// D-185; the review of 8a-3, Q3, Q4):
//   driver-config-loaded           CONFIG_ID, CONFIG_HASH, VERSION,
//                                  CHANNELS, OUTPUTS, ZONE_DIR, ZONE_SHA256;
//   driver-output-held             one per output whose commands R-22
//                                  refuses: OUTPUT, TARGET, RULE, ACTION;
//   driver-control-loss-not-acted  one per output whose `on_control_loss`
//                                  is not `hold`: OUTPUT, ACTION, AFTER;
// each kind of output record capped at MAX_OUTPUT_RECORDS, with a summary
// (`driver-output-held-more`, `driver-control-loss-more`: COUNT) for the
// rest.
[[nodiscard]] std::vector<StartRecord> start_log(const CompiledConfig& config,
                                                 const LoadContext& context);

// The record of a load that ended without a configuration
// (`driver-config-refused`): CASE (`no_matching_version`,
// `damaged_version`, `compile_refused`), CONFIG_ID, VERSION, CONFIG_HASH,
// REASON, and ERROR for each kept compile error.
[[nodiscard]] StartRecord refused_record(const Loaded& loaded);

// The words of RULE in `driver-output-held`, in this order: the rules of
// R-22 (DI 8.13 interim).
inline constexpr std::string_view RULE_ON_SHUTDOWN = "on_shutdown";
inline constexpr std::string_view RULE_ON_GENERATION_CHANGE =
    "on_generation_change";
inline constexpr std::string_view RULE_REFRESH = "refresh";

}  // namespace scada::driver

#endif  // SCADA_DRIVER_LOAD_H
