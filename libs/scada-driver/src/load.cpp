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
#include <span>
#include <string>
#include <string_view>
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
// an invalid Fd and `why` when it cannot be.
Fd open_file(const confstore::Version& version, std::string_view process,
             std::string& why) {
    const std::string path = confstore::expanded_file_path(process);
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): openat has no other form
    const int descriptor =
        ::openat(version.dir.get(), path.c_str(),
                 O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
    if (descriptor < 0) {
        const int error = errno;
        why = error == ENOENT ? "the version has no " + path
                              : path + " cannot be opened (errno " +
                                    std::to_string(error) + ")";
    }
    return Fd(descriptor);
}


Loaded load(const confstore::Store& store, std::string_view process,
            std::string_view config_hash, const FrameProtocol& protocol,
            const ZoneSource& zones) {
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
        return ending(std::move(out), LoadOutcome::DAMAGED,
                      std::string(chosen.status().message()));
    }
    const confstore::Version& version = chosen.value();
    out.version = version.number;
    out.config_id = version.meta.config_id;
    if (version.meta.config_hash != config_hash) {
        return ending(std::move(out), LoadOutcome::DAMAGED,
                      "meta.json carries another config_hash");
    }
    std::string why;
    Fd opened = open_file(version, process, why);
    if (!opened.valid()) {
        return ending(std::move(out), LoadOutcome::DAMAGED, std::move(why));
    }
    conf::ExpandedLoadError where;
    std::unique_ptr<conf::ExpandedConfig> file;
    {
        // The file's text lives only inside this call (D-192): it is freed
        // before the compile, so that the text, the Document and the
        // compiled configuration are never held together (S3).
        Result<conf::ExpandedConfig> read =
            conf::read_expanded_file(opened.get(), process, {}, &where);
        opened.reset();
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
    if (file->config_id != version.meta.config_id) {
        return ending(std::move(out), LoadOutcome::DAMAGED,
                      "meta.json and the expanded file carry different "
                      "config_id (CS 13.5, R1)");
    }
    if (file->config_hash.value_or(std::string()) != config_hash) {
        return ending(std::move(out), LoadOutcome::DAMAGED,
                      "the expanded file is of another generation");
    }
    FileCompile compiled = compile_file(std::move(file), protocol, zones);
    if (compiled.status.code() == StatusCode::RESOURCE_EXHAUSTED) {
        return ending(std::move(out), LoadOutcome::DAMAGED,
                      "out of memory while loading");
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
    out.config = std::move(compiled.config);
    out.outcome = LoadOutcome::LOADED;
    return out;
}

std::string target_of(const CompiledDevice& device,
                      const CompiledOutput& output) {
    const std::string point = output.point < device.points.size()
                                  ? device.points[output.point].name
                                  : std::to_string(output.point);
    return device.name + "." + point;
}

// The rules of R-22 that hold `output`, and what each would do.
std::pair<std::string, std::string> held_by(const OutputFailSafe& fail_safe) {
    std::string rules;
    std::string actions;
    const auto add = [&](std::string_view rule, std::string_view action) {
        rules += (rules.empty() ? "" : ",") + std::string(rule);
        actions += (actions.empty() ? "" : ", ") + std::string(rule) + ": " +
                   std::string(action);
    };
    if (fail_safe.on_shutdown != FailSafeAction::HOLD) {
        add(RULE_ON_SHUTDOWN, action_word(fail_safe.on_shutdown));
    }
    if (fail_safe.on_generation_change != FailSafeAction::HOLD) {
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

// `driver-output-held` for an output whose commands R-22 refuses: the
// driver refuses them, not the device (the review of 8a-3, Q3).
StartRecord held_record(const CompiledDevice& device,
                        const CompiledOutput& output) {
    auto [rules, actions] = held_by(output.fail_safe);
    const std::string target = target_of(device, output);
    return StartRecord{
        .level = LogLevel::WARNING,
        .message = "the driver refuses commands to output " + output.name +
                   " (target " + target +
                   ") under the interim rule R-22 until fail-safe actions "
                   "exist; the device is not asked",
        .fields = {{"MESSAGE_ID", "driver-output-held"},
                   {"OUTPUT", output.name},
                   {"TARGET", target},
                   {"RULE", std::move(rules)},
                   {"ACTION", std::move(actions)}}};
}

// `driver-control-loss-not-acted` (DI 8.13 interim).
StartRecord loss_record(const CompiledOutput& output) {
    const std::string action(action_word(output.fail_safe.on_control_loss));
    const std::string after =
        duration_text(output.fail_safe.control_loss_after_ns);
    return StartRecord{
        .level = LogLevel::WARNING,
        .message = "output " + output.name + ": on_control_loss " + action +
                   " after " + after + " is not acted on until phase 6",
        .fields = {{"MESSAGE_ID", "driver-control-loss-not-acted"},
                   {"OUTPUT", output.name},
                   {"ACTION", action},
                   {"AFTER", after}}};
}

}  // namespace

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
            return bytes.status();
        }
        Result<ZoneTable> table = ZoneTable::from_tzif(bytes.value());
        read_.insert_or_assign(std::string(name), std::move(bytes.value()));
        return table;
    } catch (const std::bad_alloc&) {
        return Status(StatusCode::RESOURCE_EXHAUSTED, "out of memory");
    }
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

FileCompile compile_file(std::unique_ptr<conf::ExpandedConfig> file,
                         const FrameProtocol& protocol,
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

Loaded load_generation(const confstore::Store& store, std::string_view process,
                       std::string_view config_hash,
                       const FrameProtocol& protocol,
                       const ZoneSource& zones) noexcept {
    try {
        return load(store, process, config_hash, protocol, zones);
    } catch (const std::bad_alloc&) {
        Loaded out;
        out.outcome = LoadOutcome::DAMAGED;
        out.reason = "out of memory while loading";
        return out;
    }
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
    for (const CompiledChannel& channel : config.channels) {
        for (const CompiledDevice& device : channel.devices) {
            for (const CompiledOutput& output : device.outputs) {
                ++outputs;
                if (commands_held_by_r22(output)) {
                    held.add([&] { return held_record(device, output); });
                }
                if (output.fail_safe.on_control_loss != FailSafeAction::HOLD) {
                    loss.add([&] { return loss_record(output); });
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
                   " more outputs whose commands R-22 refuses");
    loss.append_to(records, "driver-control-loss-more",
                   " more outputs whose on_control_loss is not acted on");
    return records;
}

std::vector<StartRecord> refused_records(const Loaded& loaded) {
    std::string_view which = "damaged_version";
    if (loaded.outcome == LoadOutcome::NO_MATCH) {
        which = "no_matching_version";
    } else if (loaded.outcome == LoadOutcome::REFUSED) {
        which = "compile_refused";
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
