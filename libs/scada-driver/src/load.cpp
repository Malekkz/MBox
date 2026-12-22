// Loading the compiled configuration of a generation (see load.h).

#include "scada/driver/load.h"

#include "scada/common/fd.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/sha256.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/expanded_config.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/store.h"
#include "scada/driver/command_check.h"
#include "scada/driver/compile.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/protocol.h"
#include "scada/driver/zone_table.h"
#include "zone_file.h"

#include <fcntl.h>
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace scada::driver {

namespace {

constexpr std::int64_t NS_PER_MS = 1'000'000;
constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::size_t CONFIG_ID_TAG_DIGITS = 16;
constexpr unsigned HEX_DIGIT_BITS = 4;
constexpr unsigned BYTE_BITS = 8;
constexpr std::size_t LENGTH_BYTES = 8;
constexpr std::uint8_t LOW_NIBBLE = 0x0FU;
constexpr std::uint64_t BYTE_MASK = 0xFFU;
constexpr std::uint8_t DECIMAL_DIGITS = 10;
constexpr unsigned char UTF8_CONTINUATION_MASK = 0xC0U;
constexpr unsigned char UTF8_CONTINUATION = 0x80U;

// The start record gives the zone directory as a field whole (S1).
static_assert(std::string_view(SCADA_ZONEINFO_DIR).size() <=
                  LOG_MAX_VALUE_BYTES,
              "SCADA_ZONEINFO_DIR is longer than a log field holds");

// The length of the longest start of `text` of at most `limit` bytes that
// ends on a character boundary.
std::size_t cut_at_character(std::string_view text, std::size_t limit) {
    if (text.size() <= limit) {
        return text.size();
    }
    std::size_t end = limit;
    while (end > 0 && (static_cast<unsigned char>(text[end]) &
                       UTF8_CONTINUATION_MASK) == UTF8_CONTINUATION) {
        --end;
    }
    return end;
}

std::string hex(std::span<const std::uint8_t> bytes) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::uint8_t byte : bytes) {
        out += DIGITS[byte >> HEX_DIGIT_BITS];
        out += DIGITS[byte & LOW_NIBBLE];
    }
    return out;
}

// A duration as the configuration writes it: whole seconds as `10s`,
// anything else in milliseconds.
std::string duration_text(std::int64_t duration_ns) {
    if (duration_ns % NS_PER_S == 0) {
        return std::to_string(duration_ns / NS_PER_S) + "s";
    }
    return std::to_string(duration_ns / NS_PER_MS) + "ms";
}

// `text` and `bytes` as the unsigned bytes SHA-256 takes.
std::vector<std::uint8_t> unsigned_bytes(std::string_view text) {
    return {text.begin(), text.end()};
}

std::vector<std::uint8_t> unsigned_bytes(std::span<const std::byte> bytes) {
    std::vector<std::uint8_t> out;
    out.reserve(bytes.size());
    for (const std::byte byte : bytes) {
        out.push_back(std::to_integer<std::uint8_t>(byte));
    }
    return out;
}

std::string_view action_word(FailSafeAction action) noexcept {
    switch (action) {
        case FailSafeAction::HOLD:
            return "hold";
        case FailSafeAction::SAFE:
            return "safe";
        case FailSafeAction::RELEASE:
            return "release";
        case FailSafeAction::NOT_COMPILED:
            break;
    }
    return "not_compiled";
}

Loaded ending(Loaded out, LoadOutcome outcome, std::string reason) {
    out.outcome = outcome;
    out.reason = std::move(reason);
    out.config.reset();
    return out;
}

// The version's file, opened beneath its directory, never through a link;
// an invalid Fd, `why` and `error` (errno) when it cannot be.
Fd open_file(const confstore::Version& version, std::string_view process,
             int& error) {
    const std::string path = confstore::expanded_file_path(process);
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): openat has no other form
    const int descriptor =
        ::openat(version.dir.get(), path.c_str(),
                 O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    error = descriptor < 0 ? errno : 0;
    return Fd(descriptor);
}

// A status of the store or of the read that passes: an I/O error, the file
// changed while it was read, or no memory.
bool passing(const Status& status) noexcept {
    return status.code() == StatusCode::IO_ERROR ||
           status.code() == StatusCode::RESOURCE_EXHAUSTED;
}

// The read, the checks and the compile of the expanded file open as
// `opened`, of the version `out` names (its `config_id` and `config_hash`
// set); `opened` stays the caller's.
// `Binding`: a FrameProtocol, or a Hal for `scada-io` and its stop step
// (D-274); each has its own `compile_file`.
template <typename Binding>
Loaded load_opened(Loaded out, int opened, std::string_view process,
                   const Binding& protocol, const ZoneSource& zones);

// One try of the load; `missing` set when the version's file was not
// found, which `load` tries once more (D-213).
template <typename Binding>
Loaded load_once(const confstore::Store& store, std::string_view process,
                 std::string_view config_hash, const Binding& protocol,
                 const ZoneSource& zones, bool& missing) {
    Loaded out;
    out.config_hash = std::string(config_hash);
    confstore::ChoiceReport report;
    Result<confstore::Version> chosen =
        store.version_for_generation(config_hash, report);
    if (!chosen.ok()) {
        if (chosen.status().code() == StatusCode::NOT_FOUND &&
            report.failed == 0) {
            return ending(std::move(out), LoadOutcome::NO_MATCH,
                          "no version up to `active` carries this "
                          "config_hash (CS 13.5)");
        }
        out.version = report.failed;
        return ending(std::move(out),
                      passing(chosen.status()) ? LoadOutcome::UNREADABLE
                                               : LoadOutcome::DAMAGED,
                      std::string(chosen.status().message()));
    }
    const confstore::Version& version = chosen.value();
    out.version = version.number;
    out.config_id = version.meta.config_id;
    if (version.meta.config_hash != config_hash) {
        return ending(std::move(out), LoadOutcome::DAMAGED,
                      "meta.json carries another config_hash");
    }
    int error = 0;
    const Fd opened = open_file(version, process, error);
    if (!opened.valid()) {
        OpenFailure failure =
            open_failure(error, confstore::expanded_file_path(process));
        missing = failure.retry_once;
        return ending(std::move(out), failure.outcome,
                      std::move(failure.reason));
    }
    return load_opened(std::move(out), opened.get(), process, protocol, zones);
}

template <typename Binding>
Loaded load_opened(Loaded out, int opened, std::string_view process,
                   const Binding& protocol, const ZoneSource& zones) {
    const std::string_view config_hash = out.config_hash;
    struct stat about {};
    if (::fstat(opened, &about) == 0 && about.st_size > 0) {
        out.file_bytes = static_cast<std::uint64_t>(about.st_size);
    }
    conf::ExpandedLoadError where;
    std::unique_ptr<conf::ExpandedConfig> file;
    std::optional<Sha256Digest> identity;
    {
        // The file's text lives only inside this call (D-192): it is freed
        // before the compile, so that the text, the Document and the
        // compiled configuration are never held together (S3).
        Result<conf::ExpandedConfig> read = conf::read_expanded_file(
            opened, process, {}, &where,
            // Only local I/O reloads live by identity (D-324).
            std::is_same_v<Binding, Hal> ? &identity : nullptr);
        if (!read.ok() && passing(read.status())) {
            return ending(std::move(out), LoadOutcome::UNREADABLE,
                          std::string(read.status().message()));
        }
        if (!read.ok()) {
            return ending(
                std::move(out), LoadOutcome::DAMAGED,
                "the expanded file is refused at byte " +
                    std::to_string(where.offset) + ": " +
                    std::string(read.status().message()) +
                    (where.reason.empty() ? "" : ", " + where.reason));
        }
        file = std::make_unique<conf::ExpandedConfig>(std::move(read.value()));
    }
    if (file->config_id != out.config_id) {
        return ending(std::move(out), LoadOutcome::DAMAGED,
                      "meta.json and the expanded file carry different "
                      "config_id (CS 13.5, R1)");
    }
    if (file->config_hash.value_or(std::string()) != config_hash) {
        return ending(std::move(out), LoadOutcome::DAMAGED,
                      "the expanded file is of another generation");
    }
    const std::int64_t change_limit_ns =
        file->process_settings.generation_change_limit_ns;
    FileCompile compiled = compile_file(std::move(file), protocol, zones);
    if (compiled.status.code() == StatusCode::RESOURCE_EXHAUSTED) {
        return ending(std::move(out), LoadOutcome::UNREADABLE,
                      "out of memory while loading");
    }
    if (!compiled.status.ok() && zones.transient_failure()) {
        // A zone file not readable now: the tree is not refused (D-213).
        return ending(std::move(out), LoadOutcome::UNREADABLE,
                      "a zone file cannot be read now");
    }
    if (!compiled.status.ok()) {
        out.report = std::move(compiled.report);
        std::string reason = out.report.error_count == 0
                                 ? std::string(compiled.status.message())
                                 : "the compile refused the file with " +
                                       std::to_string(out.report.error_count) +
                                       " errors";
        return ending(std::move(out), LoadOutcome::REFUSED, std::move(reason));
    }
    compiled.config->config_id = out.config_id;
    compiled.config->config_hash = out.config_hash;
    compiled.config->expanded_identity = identity;
    if (change_limit_ns > 0) {
        compiled.config->generation_change_limit_ns = change_limit_ns;
    }
    out.config = std::move(compiled.config);
    out.outcome = LoadOutcome::LOADED;
    return out;
}

// The load, with one more try when the version's file was not found: the
// version may have been removed by retention between its choice and the
// open (the lead's ruling on slice 9, Q6; D-213). A second miss is DAMAGED.
template <typename Binding>
Loaded load(const confstore::Store& store, std::string_view process,
            std::string_view config_hash, const Binding& protocol,
            const ZoneSource& zones) {
    bool missing = false;
    Loaded first =
        load_once(store, process, config_hash, protocol, zones, missing);
    if (!missing) {
        return first;
    }
    missing = false;
    return load_once(store, process, config_hash, protocol, zones, missing);
}

std::string target_of(const CompiledDevice& device,
                      const CompiledOutput& output) {
    const std::string point = output.point < device.points.size()
                                  ? device.points[output.point].name
                                  : std::to_string(output.point);
    return device.name + "." + point;
}

// The rules that hold `output`: the protocol's, then those of R-22 with
// what each would do.
std::pair<std::string, std::string> held_by(const CompiledOutput& output) {
    const OutputFailSafe& fail_safe = output.fail_safe;
    std::string rules(output.held.empty() ? "" : RULE_PROTOCOL);
    std::string actions;
    const auto add = [&](std::string_view rule, std::string_view action) {
        rules += (rules.empty() ? "" : ",") + std::string(rule);
        actions += (actions.empty() ? "" : ", ") + std::string(rule) + ": " +
                   std::string(action);
    };
    // A local output's actions hold it only when not compiled (R-22;
    // D-274): the scan engine carries out the others.
    const auto holds = [&](FailSafeAction action) {
        return output.local ? action == FailSafeAction::NOT_COMPILED
                            : action != FailSafeAction::HOLD;
    };
    if (holds(fail_safe.on_shutdown)) {
        add(RULE_ON_SHUTDOWN, action_word(fail_safe.on_shutdown));
    }
    if (output.local && holds(fail_safe.on_control_loss)) {
        add(RULE_ON_CONTROL_LOSS, action_word(fail_safe.on_control_loss));
    }
    if (holds(fail_safe.on_generation_change)) {
        add(RULE_ON_GENERATION_CHANGE,
            action_word(fail_safe.on_generation_change));
    }
    if (fail_safe.refresh_ns > 0) {
        add(RULE_REFRESH, duration_text(fail_safe.refresh_ns));
    }
    return {rules, actions};
}

// The records of one kind about single outputs: the first
// MAX_OUTPUT_RECORDS, and a count of the rest.
class OutputRecords {
public:
    template <typename Make>
    void add(Make make) {
        if (records_.size() == MAX_OUTPUT_RECORDS) {
            ++more_;
        } else {
            records_.push_back(make());
        }
    }

    // Appends the records, then the summary `more_id` of the rest.
    void append_to(std::vector<StartRecord>& out, std::string_view more_id,
                   std::string_view more_text) {
        for (StartRecord& record : records_) {
            out.push_back(std::move(record));
        }
        if (more_ > 0) {
            out.push_back(StartRecord{
                .level = LogLevel::WARNING,
                .message =
                    "and " + std::to_string(more_) + std::string(more_text),
                .fields = {{"MESSAGE_ID", std::string(more_id)},
                           {"COUNT", std::to_string(more_)}}});
        }
    }

private:
    std::vector<StartRecord> records_;
    std::size_t more_ = 0;
};

// `driver-output-held` for an output whose commands check 3 refuses: the
// driver refuses them, not the device (the review of 8a-3, Q3). An output
// its protocol holds names the protocol's reason, and a fail-safe action or
// refresh of it cannot be carried out at all (DI 0.15; D-258).
StartRecord held_record(const CompiledDevice& device,
                        const CompiledOutput& output) {
    auto [rules, actions] = held_by(output);
    const std::string target = target_of(device, output);
    std::string message = "the driver refuses commands to output " +
                          output.name + " (target " + target + ")";
    if (output.held.empty()) {
        message += output.local
                       ? " under the interim rule R-22 until refresh exists"
                       : " under the interim rule R-22 until fail-safe "
                         "actions exist";
    } else {
        message += ": " + std::string(output.held.text());
        if (!actions.empty()) {
            message += "; its " + actions + " cannot be carried out";
        }
    }
    message += "; the device is not asked";
    StartRecord record{.level = LogLevel::WARNING,
                       .message = std::move(message),
                       .fields = {{"MESSAGE_ID", "driver-output-held"},
                                  {"OUTPUT", output.name},
                                  {"TARGET", target},
                                  {"RULE", std::move(rules)},
                                  {"ACTION", std::move(actions)}}};
    if (!output.held.empty()) {
        record.fields.emplace_back("REASON", std::string(output.held.text()));
    }
    return record;
}

// `driver-control-loss-not-acted` (DI 8.13 interim); for an output its
// protocol holds, the action cannot be carried out at all (D-258).
StartRecord loss_record(const CompiledOutput& output) {
    const std::string action(action_word(output.fail_safe.on_control_loss));
    const std::string after =
        duration_text(output.fail_safe.control_loss_after_ns);
    return StartRecord{
        .level = LogLevel::WARNING,
        .message =
            "output " + output.name + ": on_control_loss " + action +
            " after " + after +
            (output.held.empty() ? std::string(" is not acted on until phase 6")
                                 : " cannot be carried out: " +
                                       std::string(output.held.text())),
        .fields = {{"MESSAGE_ID", "driver-control-loss-not-acted"},
                   {"OUTPUT", output.name},
                   {"ACTION", action},
                   {"AFTER", after}}};
}

// `driver-late-change-not-acted` for a `hold` output with a safe write:
// G6 would send it safe at a generation change slower than its limit
// (CS 13.5, DI 9.2 step 9), which phase 2 does not do (the lead's ruling on
// slice 9, Q2; D-213), and which an output its protocol holds cannot have
// (D-258).
StartRecord late_record(const CompiledOutput& output) {
    return StartRecord{
        .level = LogLevel::WARNING,
        .message = "output " + output.name +
                   (output.held.empty()
                        ? std::string(": not acted on at a late generation "
                                      "change until phase 5")
                        : ": its safe write at a late generation change "
                          "cannot be carried out: " +
                              std::string(output.held.text())),
        .fields = {{"MESSAGE_ID", "driver-late-change-not-acted"},
                   {"OUTPUT", output.name}}};
}

// Whether G6 would act on `output` at a late generation change.
bool safe_at_late_change(const CompiledOutput& output) noexcept {
    return output.fail_safe.on_generation_change == FailSafeAction::HOLD &&
           output.fail_safe.safe.has_value();
}

}  // namespace

OpenFailure open_failure(int error, std::string_view path) {
    const std::string name(path);
    if (error == ENOENT) {
        return {.outcome = LoadOutcome::DAMAGED,
                .reason = "the version has no " + name,
                .retry_once = true};
    }
    if (error == EACCES) {
        return {.outcome = LoadOutcome::DAMAGED,
                .reason = "permissions: " + name + " cannot be opened (errno " +
                          std::to_string(error) + ")",
                .retry_once = false};
    }
    // EIO, no memory, no descriptor: they pass (Q6).
    const bool passes =
        error == EIO || error == ENOMEM || error == EMFILE || error == ENFILE;
    return {.outcome = passes ? LoadOutcome::UNREADABLE : LoadOutcome::DAMAGED,
            .reason = name + " cannot be opened (errno " +
                      std::to_string(error) + ")",
            .retry_once = false};
}

Status hold_open_status(int error) noexcept {
    switch (error) {
        case ENOENT:
            return Status{StatusCode::NOT_FOUND,
                          "the version has no expanded file of the process"};
        case ELOOP:
            // O_NOFOLLOW met a link: no regular file (active_has_file's case).
            return Status{StatusCode::DATA_CORRUPT,
                          "the version's expanded file is not a regular file"};
        case EACCES:
            return Status{StatusCode::PERMISSION_DENIED,
                          "permissions: the version's expanded file cannot be "
                          "opened"};
        case EIO:
            return Status{StatusCode::IO_ERROR,
                          "the version's expanded file cannot be read now"};
        case ENOMEM:
            return Status{StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
        case EMFILE:
        case ENFILE:
            return Status{StatusCode::RESOURCE_EXHAUSTED,
                          "no file descriptor is free"};
        default:
            return Status{StatusCode::DATA_CORRUPT,
                          "the version's expanded file cannot be opened"};
    }
}

std::vector<OutputShutdown> output_shutdowns(const CompiledConfig& config) {
    std::vector<OutputShutdown> out;
    for (const CompiledChannel& channel : config.channels) {
        for (const CompiledDevice& device : channel.devices) {
            for (const CompiledOutput& output : device.outputs) {
                out.push_back(
                    OutputShutdown{.name = output.name,
                                   .on_shutdown = output.fail_safe.on_shutdown,
                                   .late_safe = safe_at_late_change(output),
                                   .held = output.held,
                                   .local = output.local});
            }
        }
    }
    return out;
}

std::vector<StartRecord> removed_output_records(
    std::span<const OutputShutdown> old, const CompiledConfig& now) {
    std::set<std::string_view> kept;
    for (const CompiledChannel& channel : now.channels) {
        for (const CompiledDevice& device : channel.devices) {
            for (const CompiledOutput& output : device.outputs) {
                kept.insert(output.name);
            }
        }
    }
    OutputRecords removed;
    for (const OutputShutdown& output : old) {
        if (kept.contains(output.name)) {
            continue;
        }
        removed.add([&] {
            const std::string action(action_word(output.on_shutdown));
            const bool holds = output.on_shutdown == FailSafeAction::HOLD;
            std::string why;
            if (!holds) {
                if (!output.held.empty()) {
                    why = " cannot be carried out: " +
                          std::string(output.held.text());
                } else if (output.local) {
                    // The scan engine writes it when a reload ends the
                    // channel; that step of `scada-io` is #107's (D-254).
                    why =
                        " is not acted on until scada-io ends the "
                        "channel at a reload";
                } else {
                    why = " is not acted on until phase 5";
                }
            }
            std::string message = "output " + output.name;
            message += " was removed: on_shutdown ";
            message += action;
            message += why;
            return StartRecord{
                .level = holds ? LogLevel::NOTICE : LogLevel::WARNING,
                .message = std::move(message),
                .fields = {{"MESSAGE_ID", "driver-output-removed"},
                           {"OUTPUT", output.name},
                           {"ON_SHUTDOWN", action}}};
        });
    }
    std::vector<StartRecord> records;
    removed.append_to(records, "driver-output-removed-more",
                      " more outputs removed by the generation change");
    return records;
}

std::vector<StartRecord> late_change_records(
    std::span<const OutputShutdown> old, std::int64_t limit_ns) {
    OutputRecords held;
    std::size_t count = 0;
    for (const OutputShutdown& output : old) {
        if (!output.late_safe) {
            continue;
        }
        ++count;
        held.add([&] {
            return StartRecord{
                .level = LogLevel::WARNING,
                .message = "output " + output.name +
                           " stays held past the generation change limit" +
                           (output.held.empty()
                                ? std::string()
                                : "; its safe write cannot be carried out: " +
                                      std::string(output.held.text())),
                .fields = {
                    {"MESSAGE_ID", "driver-generation-change-late-output"},
                    {"OUTPUT", output.name}}};
        });
    }
    std::vector<StartRecord> records;
    records.push_back(StartRecord{
        .level = LogLevel::WARNING,
        .message = "the generation change passed its limit of " +
                   duration_text(limit_ns) + "; " + std::to_string(count) +
                   " hold outputs stay held, not sent safe until phase 5",
        .fields = {{"MESSAGE_ID", "driver-generation-change-late"},
                   {"LIMIT_MS", std::to_string(limit_ns / NS_PER_MS)},
                   {"OUTPUTS", std::to_string(count)}}});
    held.append_to(records, "driver-generation-change-late-more",
                   " more hold outputs stay held");
    return records;
}

std::string_view zone_directory() noexcept {
    return SCADA_ZONEINFO_DIR;
}

DirectoryZones::DirectoryZones(std::string directory)
    : directory_(std::move(directory)) {}

Result<ZoneTable> DirectoryZones::zone(std::string_view name) const noexcept {
    if (!is_zone_name(name)) {
        return Status(StatusCode::INVALID_ARGUMENT, "not a time zone name");
    }
    try {
        Result<std::vector<std::byte>> bytes = detail::read_zone_file_beneath(
            directory_, name, detail::BeneathMethod::AUTOMATIC);
        if (!bytes.ok()) {
            transient_ =
                transient_ || bytes.status().code() == StatusCode::UNAVAILABLE;
            return bytes.status();
        }
        Result<ZoneTable> table = ZoneTable::from_tzif(bytes.value());
        read_.insert_or_assign(std::string(name), std::move(bytes.value()));
        return table;
    } catch (const std::bad_alloc&) {
        transient_ = true;
        return Status(StatusCode::RESOURCE_EXHAUSTED, "out of memory");
    }
}

std::vector<std::string> DirectoryZones::names() const {
    std::vector<std::string> out;
    out.reserve(read_.size());
    for (const auto& [name, bytes] : read_) {
        out.push_back(name);
    }
    return out;
}

std::string DirectoryZones::digest() const {
    Sha256 digest;
    for (const auto& [name, bytes] : read_) {
        digest.update(unsigned_bytes(name));
        constexpr std::array<std::uint8_t, 1> NUL{0};
        digest.update(NUL);
        std::array<std::uint8_t, LENGTH_BYTES> length{};
        std::uint64_t size = bytes.size();
        for (std::size_t place = LENGTH_BYTES; place-- > 0;) {
            length.at(place) = static_cast<std::uint8_t>(size & BYTE_MASK);
            size >>= BYTE_BITS;
        }
        digest.update(length);
        digest.update(unsigned_bytes(bytes));
    }
    return hex(digest.finish());
}

namespace {

template <typename Binding>
FileCompile compile_file_with(std::unique_ptr<conf::ExpandedConfig> file,
                              const Binding& protocol,
                              const ZoneSource& zones) noexcept {
    FileCompile out;
    try {
        if (file == nullptr) {
            out.status = {StatusCode::INVALID_ARGUMENT, "no file"};
            return out;
        }
        const CompileSource settings{
            .file = nullptr, .sources = file->sources, .zones = &zones};
        out.config = std::make_unique<CompiledConfig>();
        conf::Diagnostics diagnostics;
        out.status = compile_config(std::move(file), settings, protocol,
                                    *out.config, diagnostics);
        diagnostics.move_into(out.report);
        if (!out.status.ok()) {
            out.config.reset();
        }
    } catch (const std::bad_alloc&) {
        out.config.reset();
        out.status = {StatusCode::RESOURCE_EXHAUSTED, "out of memory"};
    }
    return out;
}

template <typename Binding>
Loaded load_generation_with(const confstore::Store& store,
                            std::string_view process,
                            std::string_view config_hash,
                            const Binding& binding,
                            const ZoneSource& zones) noexcept {
    try {
        return load(store, process, config_hash, binding, zones);
    } catch (const std::bad_alloc&) {
        // No memory passes: retried (D-213).
        Loaded out;
        out.outcome = LoadOutcome::UNREADABLE;
        out.reason = "out of memory while loading";
        return out;
    }
}

template <typename Binding>
Loaded load_held_with(const HeldFile& held, std::string_view process,
                      const Binding& binding,
                      const ZoneSource& zones) noexcept {
    try {
        Loaded out;
        out.version = held.version;
        out.config_id = held.config_id;
        out.config_hash = held.config_hash;
        if (!held.file.valid()) {
            return ending(std::move(out), LoadOutcome::DAMAGED,
                          "no file is held");
        }
        return load_opened(std::move(out), held.file.get(), process, binding,
                           zones);
    } catch (const std::bad_alloc&) {
        Loaded out;
        out.outcome = LoadOutcome::UNREADABLE;
        out.reason = "out of memory while loading";
        return out;
    }
}

}  // namespace

FileCompile compile_file(std::unique_ptr<conf::ExpandedConfig> file,
                         const FrameProtocol& protocol,
                         const ZoneSource& zones) noexcept {
    return compile_file_with(std::move(file), protocol, zones);
}

FileCompile compile_file(std::unique_ptr<conf::ExpandedConfig> file,
                         const Hal& hal, const ZoneSource& zones) noexcept {
    return compile_file_with(std::move(file), hal, zones);
}

Loaded load_generation(const confstore::Store& store, std::string_view process,
                       std::string_view config_hash,
                       const FrameProtocol& protocol,
                       const ZoneSource& zones) noexcept {
    return load_generation_with(store, process, config_hash, protocol, zones);
}

Loaded load_generation(const confstore::Store& store, std::string_view process,
                       std::string_view config_hash, const Hal& hal,
                       const ZoneSource& zones) noexcept {
    return load_generation_with(store, process, config_hash, hal, zones);
}

namespace {

// The hold of `process`'s file in the version open as `version`; `error`
// gets the open's errno when the file cannot be opened.
Result<HeldFile> hold_in(const confstore::Version& version,
                         std::string_view process, int& error) {
    Fd opened = open_file(version, process, error);
    if (!opened.valid()) {
        return hold_open_status(error);
    }
    struct stat about {};
    if (::fstat(opened.get(), &about) != 0) {
        error = errno;
        return hold_open_status(error);
    }
    if (!S_ISREG(about.st_mode)) {
        return Status{StatusCode::DATA_CORRUPT,
                      "the version's expanded file is not a regular file"};
    }
    HeldFile held;
    held.file = std::move(opened);
    held.version = version.number;
    held.config_id = version.meta.config_id;
    held.config_hash = version.meta.config_hash;
    held.bytes = static_cast<std::uint64_t>(about.st_size);
    return held;
}

}  // namespace

Result<std::optional<HeldFile>> hold_active_file(const confstore::Store& store,
                                                 std::string_view process) {
    Result<confstore::Version> active = store.open_active();
    if (!active.ok()) {
        return active.status();
    }
    int error = 0;
    Result<HeldFile> held = hold_in(active.value(), process, error);
    if (held.ok()) {
        return std::optional<HeldFile>(std::move(held).value());
    }
    if (held.status().code() == StatusCode::NOT_FOUND && error == ENOENT) {
        return std::optional<HeldFile>();  // no file of the process
    }
    return held.status();
}

Result<HeldFile> hold_version_file(const confstore::Store& store,
                                   confstore::VersionNumber number,
                                   std::string_view process) {
    Result<confstore::Version> version = store.open_version(number);
    if (!version.ok()) {
        return version.status();
    }
    int error = 0;
    return hold_in(version.value(), process, error);
}

Loaded load_held(const HeldFile& held, std::string_view process,
                 const FrameProtocol& protocol,
                 const ZoneSource& zones) noexcept {
    return load_held_with(held, process, protocol, zones);
}

Loaded load_held(const HeldFile& held, std::string_view process, const Hal& hal,
                 const ZoneSource& zones) noexcept {
    return load_held_with(held, process, hal, zones);
}

Result<bool> active_has_file(const confstore::Store& store,
                             std::string_view process) {
    Result<confstore::Version> active = store.open_active();
    if (!active.ok()) {
        return active.status();
    }
    const std::string path = confstore::expanded_file_path(process);
    struct stat info {};
    if (::fstatat(active.value().dir.get(), path.c_str(), &info,
                  AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) {
            return false;
        }
        return Status(StatusCode::IO_ERROR,
                      "the expanded file cannot be examined");
    }
    if (!S_ISREG(info.st_mode)) {
        return Status(StatusCode::DATA_CORRUPT,
                      "the expanded file of the active version is not a "
                      "regular file");
    }
    return true;
}

std::optional<std::uint64_t> config_id_tag(
    std::string_view config_id) noexcept {
    if (config_id.size() < CONFIG_ID_TAG_DIGITS) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (const char digit : config_id.substr(0, CONFIG_ID_TAG_DIGITS)) {
        std::uint8_t nibble = 0;
        if (digit >= '0' && digit <= '9') {
            nibble = static_cast<std::uint8_t>(digit - '0');
        } else if (digit >= 'a' && digit <= 'f') {
            nibble = static_cast<std::uint8_t>(digit - 'a' + DECIMAL_DIGITS);
        } else {
            return std::nullopt;
        }
        value = (value << HEX_DIGIT_BITS) | nibble;
    }
    return value;
}

std::vector<StartRecord> start_log(const CompiledConfig& config,
                                   const LoadContext& context) {
    std::size_t outputs = 0;
    OutputRecords held;
    OutputRecords loss;
    OutputRecords late;
    for (const CompiledChannel& channel : config.channels) {
        for (const CompiledDevice& device : channel.devices) {
            for (const CompiledOutput& output : device.outputs) {
                ++outputs;
                if (commands_held(output)) {
                    held.add([&] { return held_record(device, output); });
                }
                // A local output's control lost and late generation change
                // are carried out by the scan engine (D-272): nothing to
                // warn of, unless its backend holds it.
                const bool carried = output.local && output.held.empty();
                if (output.fail_safe.on_control_loss != FailSafeAction::HOLD &&
                    !carried) {
                    loss.add([&] { return loss_record(output); });
                }
                if (safe_at_late_change(output) && !carried) {
                    late.add([&] { return late_record(output); });
                }
            }
        }
    }
    std::vector<StartRecord> records;
    records.push_back(StartRecord{
        .level = LogLevel::NOTICE,
        .message = "configuration loaded",
        .fields = {{"MESSAGE_ID", "driver-config-loaded"},
                   {"CONFIG_ID", config.config_id},
                   {"CONFIG_HASH", config.config_hash},
                   {"VERSION", std::to_string(context.version)},
                   {"CHANNELS", std::to_string(config.channels.size())},
                   {"OUTPUTS", std::to_string(outputs)},
                   {"ZONE_DIR", context.zone_directory},
                   {"ZONE_SHA256", context.zone_digest}}});
    held.append_to(records, "driver-output-held-more",
                   " more outputs whose commands the driver refuses");
    loss.append_to(records, "driver-control-loss-more",
                   " more outputs whose on_control_loss is not acted on");
    late.append_to(records, "driver-late-change-more",
                   " more outputs not acted on at a late generation change");
    return records;
}

std::vector<StartRecord> refused_records(const Loaded& loaded) {
    std::string_view which = "damaged_version";
    if (loaded.outcome == LoadOutcome::NO_MATCH) {
        which = "no_matching_version";
    } else if (loaded.outcome == LoadOutcome::REFUSED) {
        which = "compile_refused";
    } else if (loaded.outcome == LoadOutcome::UNREADABLE) {
        // Not a refusal: the driver retries it with `config_state` 0 and
        // logs `driver-load-retrying`, not these records (D-292).
        which = "unreadable";
    } else if (loaded.outcome == LoadOutcome::STORE_UNUSABLE) {
        which = "store_unusable";  // D-320 (#442)
    }
    constexpr std::string_view PREFIX = "configuration refused: ";
    const std::string_view reason(
        loaded.reason.data(),
        cut_at_character(loaded.reason, LOG_MAX_MESSAGE_BYTES - PREFIX.size()));
    std::vector<StartRecord> records;
    records.push_back(StartRecord{
        .level = LogLevel::ERROR,
        .message = std::string(PREFIX) + std::string(reason),
        .fields = {{"MESSAGE_ID", "driver-config-refused"},
                   {"CASE", std::string(which)},
                   {"CONFIG_ID", loaded.config_id},
                   {"VERSION", std::to_string(loaded.version)},
                   {"CONFIG_HASH", loaded.config_hash},
                   {"REASON", std::string(reason)},
                   {"ERRORS", std::to_string(loaded.report.error_count)}}});
    std::size_t index = 0;
    for (const conf::Diagnostic& diagnostic : loaded.report.errors) {
        if (index == MAX_LOAD_ERRORS) {
            break;
        }
        ++index;
        const std::string error = conf::format(diagnostic);
        std::vector<std::string_view> parts;
        std::string_view rest = error;
        while (!rest.empty() && parts.size() < MAX_ERROR_PARTS) {
            const std::size_t length =
                cut_at_character(rest, LOG_MAX_MESSAGE_BYTES);
            parts.push_back(rest.substr(0, length));
            rest.remove_prefix(length);
        }
        if (parts.empty()) {
            parts.emplace_back();
        }
        for (std::size_t part = 0; part < parts.size(); ++part) {
            StartRecord record{
                .level = LogLevel::ERROR,
                .message = std::string(parts[part]),
                .fields = {{"MESSAGE_ID", "driver-config-refused-error"},
                           {"CONFIG_ID", loaded.config_id},
                           {"INDEX", std::to_string(index)}}};
            if (parts.size() > 1) {
                record.fields.emplace_back("PART",
                                           std::to_string(part + 1) + "/" +
                                               std::to_string(parts.size()));
            }
            records.push_back(std::move(record));
        }
    }
    return records;
}

bool fits_logger(const StartRecord& record) noexcept {
    if (record.message.size() > LOG_MAX_MESSAGE_BYTES ||
        record.fields.size() > LOG_MAX_FIELDS) {
        return false;
    }
    return std::ranges::all_of(record.fields, [&](const auto& field) {
        const auto& [key, value] = field;
        return is_valid_log_key(key) &&
               (value.size() <= LOG_MAX_VALUE_BYTES ||
                record.message.find(value) != std::string::npos);
    });
}

}  // namespace scada::driver
