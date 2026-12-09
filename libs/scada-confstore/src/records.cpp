#include "scada/confstore/records.h"

#include "codec.h"
#include "scada/common/json_strings.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/layout.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confstore {

namespace {

using detail::BAD_RECORD;
using detail::CORRUPT;
using detail::Decoder;
using detail::TOO_LARGE;

constexpr std::string_view META_KIND = "scada-conf-meta";
constexpr std::string_view VALIDATOR_KIND = "scada-conf-validator";
constexpr std::string_view APPLY_KIND = "scada-conf-apply";
constexpr std::string_view HISTORY_KIND = "scada-conf-history";
constexpr Status NO_MEMORY{StatusCode::RESOURCE_EXHAUSTED,
                           "no memory for a store record"};
constexpr std::string_view STARTED_ENTRY = "started";
constexpr std::string_view RESULT_ENTRY = "result";
constexpr std::string_view SWITCH_BACK_ENTRY = "switch_back";

constexpr std::uint8_t MAX_CONFIG_STATE = 3;
// The expanded file's `format_version`: decimal, 1 to this.
constexpr std::uint64_t MAX_EXPANDED_FORMAT = 999'999;
// The longest string any record holds: the comment.
constexpr std::size_t LONGEST_STRING = MAX_COMMENT_BYTES;

constexpr std::array<std::pair<ApplyKind, std::string_view>, 2> KIND_TEXTS = {
    {{ApplyKind::RELOAD, "reload"}, {ApplyKind::RESTART, "restart"}}};

constexpr std::array<std::pair<ApplyState, std::string_view>, 9> STATE_TEXTS = {
    {{ApplyState::STARTED, "started"},
     {ApplyState::REVERTING, "reverting"},
     {ApplyState::APPLIED, "applied"},
     {ApplyState::LATE, "late"},
     {ApplyState::FAILED, "failed"},
     {ApplyState::NOT_APPLIED, "not applied"},
     {ApplyState::INCOMPLETE, "incomplete"},
     {ApplyState::REVERTING_AT_BOOT, "reverting_at_boot"},
     {ApplyState::SWITCHED_BACK, "switched_back"}}};

constexpr std::array<std::pair<Origin, std::string_view>, 6> ORIGIN_TEXTS = {
    {{Origin::COMMIT, "commit"},
     {Origin::ROLLBACK, "rollback"},
     {Origin::UID, "uid"},
     {Origin::FORMAT, "format"},
     {Origin::INITIAL, "initial"},
     {Origin::GENERATED, "generated"}}};

template <typename Enum, std::size_t N>
std::string_view text_of(
    const std::array<std::pair<Enum, std::string_view>, N>& texts,
    Enum value) noexcept {
    for (const auto& [entry, text] : texts) {
        if (entry == value) {
            return text;
        }
    }
    return {};
}

template <typename Enum, std::size_t N>
std::optional<Enum> value_of(
    const std::array<std::pair<Enum, std::string_view>, N>& texts,
    std::string_view text) noexcept {
    for (const auto& [entry, name] : texts) {
        if (name == text) {
            return entry;
        }
    }
    return std::nullopt;
}

// --- Checks shared by the writers and the readers -------------------------

bool valid_author(const Author& author) {
    return author.uid <= MAX_UID && detail::is_user_name(author.name);
}

bool valid_time(std::int64_t time_ms) {
    return time_ms >= 0 && time_ms <= MAX_TIME_MS;
}

bool valid_version(VersionNumber version) {
    return version >= 1 && version <= MAX_VERSION;
}

bool valid_optional_version(const std::optional<VersionNumber>& version) {
    return !version.has_value() || valid_version(version.value());
}

bool valid_process_list(const std::vector<std::string>& processes) {
    if (processes.size() > MAX_RECORD_PROCESSES) {
        return false;
    }
    for (std::size_t i = 0; i < processes.size(); ++i) {
        if (!is_process_name(processes[i]) ||
            (i > 0 && !(processes[i - 1] < processes[i]))) {
            return false;
        }
    }
    return true;
}

bool valid_reports(const std::vector<ProcessReport>& reports) {
    if (reports.size() > MAX_RECORD_PROCESSES) {
        return false;
    }
    for (std::size_t i = 0; i < reports.size(); ++i) {
        const ProcessReport& report = reports[i];
        if (!is_process_name(report.process) ||
            (i > 0 && !(reports[i - 1].process < report.process))) {
            return false;
        }
        if (report.elapsed_ms.has_value() &&
            report.elapsed_ms.value() > MAX_ELAPSED_MS) {
            return false;
        }
        if (report.config_state.has_value() &&
            report.config_state.value() > MAX_CONFIG_STATE) {
            return false;
        }
    }
    return true;
}

bool valid_checked(const std::vector<CheckedBuild>& checked) {
    if (checked.size() > MAX_PROTOCOLS) {
        return false;
    }
    for (std::size_t i = 0; i < checked.size(); ++i) {
        if (!is_protocol_name(checked[i].protocol) ||
            !detail::is_token_text(checked[i].build, MAX_BUILD_BYTES) ||
            (i > 0 && !(checked[i - 1].protocol < checked[i].protocol))) {
            return false;
        }
    }
    return true;
}

bool valid_warnings(const std::vector<std::string>& warnings) {
    if (warnings.size() > MAX_WARNINGS) {
        return false;
    }
    return std::ranges::all_of(warnings, [](const std::string& warning) {
        return !warning.empty() &&
               detail::is_free_text(warning, MAX_WARNING_BYTES);
    });
}

bool valid_meta(const Meta& meta) {
    const bool parent_older =
        !meta.parent.has_value() || meta.parent.value() < meta.version;
    return valid_version(meta.version) && valid_optional_version(meta.parent) &&
           parent_older && valid_author(meta.author) &&
           valid_time(meta.time_ms) &&
           detail::is_free_text(meta.comment, MAX_COMMENT_BYTES) &&
           detail::is_digest_text(meta.config_id) &&
           detail::is_digest_text(meta.config_hash) &&
           detail::parse_decimal(meta.expanded_format, MAX_EXPANDED_FORMAT)
                   .value_or(0) != 0 &&
           valid_checked(meta.checked);
}

// The fields of 13.4 and 13.5 that must agree with the state.
bool valid_apply_state(const ApplyRecord& record) {
    if (record.finished_ms.has_value() != is_final(record.state)) {
        return false;
    }
    const bool boot = is_boot_switch(record.state);
    if (record.boot_id.has_value() != boot ||
        (boot && !is_boot_id(record.boot_id.value()))) {
        return false;
    }
    if (record.finished_ms.has_value() &&
        (!valid_time(record.finished_ms.value()) ||
         record.finished_ms.value() < record.started_ms)) {
        return false;
    }
    switch (record.state) {
        case ApplyState::REVERTING:
        case ApplyState::REVERTING_AT_BOOT:
        case ApplyState::SWITCHED_BACK:
            return record.revert_to.has_value();
        case ApplyState::FAILED:
            return true;
        case ApplyState::STARTED:
        case ApplyState::APPLIED:
        case ApplyState::LATE:
        case ApplyState::NOT_APPLIED:
        case ApplyState::INCOMPLETE:
            return !record.revert_to.has_value();
    }
    return false;
}

bool valid_apply_record(const ApplyRecord& record) {
    const bool distinct =
        record.previous != std::optional<VersionNumber>(record.version) &&
        record.revert_to != std::optional<VersionNumber>(record.version);
    // A switch back after a refused G2 goes to the version that was active
    // before (13.5); one at boot goes to the newest `applied` or `late`
    // version, whichever that is.
    const bool back_to_previous = is_boot_switch(record.state) ||
                                  !record.revert_to.has_value() ||
                                  record.revert_to == record.previous;
    return valid_version(record.version) &&
           valid_optional_version(record.previous) &&
           valid_optional_version(record.revert_to) && distinct &&
           back_to_previous && valid_time(record.started_ms) &&
           valid_apply_state(record) &&
           valid_process_list(record.not_installed) &&
           valid_reports(record.reports);
}

bool valid_started(const StartedEntry& entry) {
    const bool rollback = entry.origin == Origin::ROLLBACK;
    const bool parent_older =
        !entry.parent.has_value() || entry.parent.value() < entry.version;
    return valid_version(entry.version) &&
           valid_optional_version(entry.parent) && parent_older &&
           valid_author(entry.author) && valid_time(entry.time_ms) &&
           detail::is_free_text(entry.comment, MAX_COMMENT_BYTES) &&
           valid_process_list(entry.not_installed) &&
           valid_warnings(entry.warnings) &&
           entry.warnings_omitted <= MAX_WARNINGS_OMITTED &&
           entry.rollback_of.has_value() == rollback &&
           valid_optional_version(entry.rollback_of) &&
           (!entry.rollback_of.has_value() ||
            entry.rollback_of.value() < entry.version);
}

bool valid_result(const ResultEntry& entry) {
    const bool switched_back = entry.switched_back_to.has_value();
    return valid_version(entry.version) && valid_time(entry.time_ms) &&
           is_result(entry.result) && valid_reports(entry.reports) &&
           (!switched_back || entry.result == ApplyState::FAILED) &&
           valid_optional_version(entry.switched_back_to) &&
           entry.switched_back_to !=
               std::optional<VersionNumber>(entry.version) &&
           valid_optional_version(entry.last_good) &&
           (!entry.last_good.has_value() ||
            entry.last_good.value() <= entry.version);
}

bool valid_switch_back(const SwitchBackEntry& entry) {
    return valid_version(entry.refused) && valid_version(entry.target) &&
           entry.refused != entry.target && valid_time(entry.time_ms) &&
           is_boot_id(entry.boot_id) &&
           detail::is_free_text(entry.reason, MAX_COMMENT_BYTES);
}

bool valid_history_entry(const HistoryEntry& entry) {
    if (const auto* started = std::get_if<StartedEntry>(&entry)) {
        return valid_started(*started);
    }
    if (const auto* result = std::get_if<ResultEntry>(&entry)) {
        return valid_result(*result);
    }
    if (const auto* back = std::get_if<SwitchBackEntry>(&entry)) {
        return valid_switch_back(*back);
    }
    return false;
}

// --- Writing ----------------------------------------------------------------

std::string decimal(std::uint64_t number) {
    return std::to_string(number);
}

std::optional<std::string> optional_decimal(
    const std::optional<std::uint64_t>& number) {
    if (!number.has_value()) {
        return std::nullopt;
    }
    return decimal(number.value());
}

std::string_view yes_no(bool value) noexcept {
    return value ? "yes" : "no";
}

void write_author(json::Writer& writer, const Author& author) {
    detail::write_field(writer, "author_uid", decimal(author.uid));
    detail::write_field(writer, "author_name", author.name);
}

void write_list(json::Writer& writer, std::string_view name,
                const std::vector<std::string>& items) {
    writer.key(name);
    writer.begin_array();
    for (const std::string& item : items) {
        writer.string(item);
    }
    writer.end_array();
}

void write_reports(json::Writer& writer,
                   const std::vector<ProcessReport>& reports, bool lines) {
    writer.key("reports");
    writer.begin_object(lines);
    for (const ProcessReport& report : reports) {
        writer.key(report.process);
        writer.begin_object();
        detail::write_optional(writer, "elapsed_ms",
                               optional_decimal(report.elapsed_ms));
        std::optional<std::uint64_t> state;
        if (report.config_state.has_value()) {
            state = report.config_state.value();
        }
        detail::write_optional(writer, "config_state", optional_decimal(state));
        writer.end_object();
    }
    writer.end_object();
}

// Runs `work`, turning memory it cannot have into RESOURCE_EXHAUSTED: no
// exception leaves the library.
template <typename Work>
auto guarded(Work work) -> decltype(work()) {
    try {
        return work();
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<std::string> finish(json::Writer& writer) {
    Result<std::string> text = writer.finish();
    if (!text.ok()) {
        return BAD_RECORD;
    }
    return text;
}

void write_started(json::Writer& writer, const StartedEntry& entry) {
    detail::write_field(writer, "entry", STARTED_ENTRY);
    detail::write_field(writer, "version", decimal(entry.version));
    detail::write_optional(writer, "parent", optional_decimal(entry.parent));
    write_author(writer, entry.author);
    detail::write_field(writer, "time_ms",
                        decimal(static_cast<std::uint64_t>(entry.time_ms)));
    detail::write_field(writer, "comment", entry.comment);
    detail::write_field(writer, "kind", to_text(entry.kind));
    write_list(writer, "not_installed", entry.not_installed);
    write_list(writer, "warnings", entry.warnings);
    detail::write_field(writer, "warnings_omitted",
                        decimal(entry.warnings_omitted));
    detail::write_field(writer, "origin", to_text(entry.origin));
    detail::write_optional(writer, "rollback_of",
                           optional_decimal(entry.rollback_of));
}

void write_result(json::Writer& writer, const ResultEntry& entry) {
    detail::write_field(writer, "entry", RESULT_ENTRY);
    detail::write_field(writer, "version", decimal(entry.version));
    detail::write_field(writer, "time_ms",
                        decimal(static_cast<std::uint64_t>(entry.time_ms)));
    detail::write_field(writer, "result", to_text(entry.result));
    detail::write_field(writer, "after_restart", yes_no(entry.after_restart));
    write_reports(writer, entry.reports, false);
    detail::write_optional(writer, "switched_back_to",
                           optional_decimal(entry.switched_back_to));
    detail::write_optional(writer, "last_good",
                           optional_decimal(entry.last_good));
}

void write_switch_back(json::Writer& writer, const SwitchBackEntry& entry) {
    detail::write_field(writer, "entry", SWITCH_BACK_ENTRY);
    detail::write_field(writer, "refused", decimal(entry.refused));
    detail::write_field(writer, "target", decimal(entry.target));
    detail::write_field(writer, "time_ms",
                        decimal(static_cast<std::uint64_t>(entry.time_ms)));
    detail::write_field(writer, "boot_id", entry.boot_id);
    detail::write_field(writer, "reason", entry.reason);
}

// --- Reading ----------------------------------------------------------------

// Each reader fills its record from the decoder and leaves the checks to
// the `valid_*` functions the writers use, so that both agree.

Status read_version(Decoder& decoder, std::string_view name,
                    VersionNumber& out) {
    const Result<std::string> text = decoder.field(name);
    if (!text.ok()) {
        return text.status();
    }
    const std::optional<VersionNumber> number =
        parse_version_number(text.value());
    if (!number.has_value()) {
        return CORRUPT;
    }
    out = number.value();
    return {};
}

Status read_optional_version(Decoder& decoder, std::string_view name,
                             std::optional<VersionNumber>& out) {
    const Result<std::optional<std::string>> text =
        decoder.optional_field(name);
    if (!text.ok()) {
        return text.status();
    }
    out.reset();
    const std::optional<std::string>& found = text.value();
    if (!found.has_value()) {
        return {};
    }
    const std::optional<VersionNumber> number =
        parse_version_number(found.value());
    if (!number.has_value()) {
        return CORRUPT;
    }
    out = number;
    return {};
}

Status read_time(Decoder& decoder, std::string_view name, std::int64_t& out) {
    const Result<std::string> text = decoder.field(name);
    if (!text.ok()) {
        return text.status();
    }
    const std::optional<std::uint64_t> number = detail::parse_decimal(
        text.value(), static_cast<std::uint64_t>(MAX_TIME_MS));
    if (!number.has_value()) {
        return CORRUPT;
    }
    out = static_cast<std::int64_t>(number.value());
    return {};
}

Status read_optional_time(Decoder& decoder, std::string_view name,
                          std::optional<std::int64_t>& out) {
    const Result<std::optional<std::string>> text =
        decoder.optional_field(name);
    if (!text.ok()) {
        return text.status();
    }
    out.reset();
    const std::optional<std::string>& found = text.value();
    if (!found.has_value()) {
        return {};
    }
    const std::optional<std::uint64_t> number = detail::parse_decimal(
        found.value(), static_cast<std::uint64_t>(MAX_TIME_MS));
    if (!number.has_value()) {
        return CORRUPT;
    }
    out = static_cast<std::int64_t>(number.value());
    return {};
}

Status read_text(Decoder& decoder, std::string_view name, std::string& out) {
    Result<std::string> text = decoder.field(name);
    if (!text.ok()) {
        return text.status();
    }
    out = std::move(text).value();
    return {};
}

Status read_author(Decoder& decoder, Author& out) {
    const Result<std::string> uid = decoder.field("author_uid");
    if (!uid.ok()) {
        return uid.status();
    }
    const std::optional<std::uint64_t> number =
        detail::parse_decimal(uid.value(), MAX_UID);
    if (!number.has_value()) {
        return CORRUPT;
    }
    out.uid = static_cast<std::uint32_t>(number.value());
    return read_text(decoder, "author_name", out.name);
}

template <typename Enum, std::size_t N>
Status read_enum(Decoder& decoder, std::string_view name,
                 const std::array<std::pair<Enum, std::string_view>, N>& texts,
                 Enum& out) {
    const Result<std::string> text = decoder.field(name);
    if (!text.ok()) {
        return text.status();
    }
    const std::optional<Enum> value = value_of(texts, text.value());
    if (!value.has_value()) {
        return CORRUPT;
    }
    out = value.value();
    return {};
}

Status read_count(Decoder& decoder, std::string_view name, std::uint64_t max,
                  std::uint64_t& out) {
    const Result<std::string> text = decoder.field(name);
    if (!text.ok()) {
        return text.status();
    }
    const std::optional<std::uint64_t> number =
        detail::parse_decimal(text.value(), max);
    if (!number.has_value()) {
        return CORRUPT;
    }
    out = number.value();
    return {};
}

Status read_yes_no(Decoder& decoder, std::string_view name, bool& out) {
    const Result<std::string> text = decoder.field(name);
    if (!text.ok()) {
        return text.status();
    }
    if (text.value() != "yes" && text.value() != "no") {
        return CORRUPT;
    }
    out = text.value() == "yes";
    return {};
}

Status read_list(Decoder& decoder, std::string_view name, std::size_t max_items,
                 std::vector<std::string>& out) {
    if (const Status status = decoder.key(name); !status.ok()) {
        return status;
    }
    if (const Status status = decoder.begin_array(); !status.ok()) {
        return status;
    }
    out.clear();
    while (true) {
        Result<std::optional<std::string>> item = decoder.next_string();
        if (!item.ok()) {
            return item.status();
        }
        std::optional<std::string>& found = item.value();
        if (!found.has_value()) {
            return {};
        }
        if (out.size() == max_items) {
            return CORRUPT;
        }
        out.push_back(std::move(found.value()));
    }
}

Status read_report(Decoder& decoder, ProcessReport& report) {
    if (const Status status = decoder.begin_object(); !status.ok()) {
        return status;
    }
    const Result<std::optional<std::string>> elapsed =
        decoder.optional_field("elapsed_ms");
    if (!elapsed.ok()) {
        return elapsed.status();
    }
    if (const std::optional<std::string>& found = elapsed.value();
        found.has_value()) {
        report.elapsed_ms =
            detail::parse_decimal(found.value(), MAX_ELAPSED_MS);
        if (!report.elapsed_ms.has_value()) {
            return CORRUPT;
        }
    }
    const Result<std::optional<std::string>> state =
        decoder.optional_field("config_state");
    if (!state.ok()) {
        return state.status();
    }
    if (const std::optional<std::string>& found = state.value();
        found.has_value()) {
        const std::optional<std::uint64_t> number =
            detail::parse_decimal(found.value(), MAX_CONFIG_STATE);
        if (!number.has_value()) {
            return CORRUPT;
        }
        report.config_state = static_cast<std::uint8_t>(number.value());
    }
    return decoder.end_object();
}

Status read_reports(Decoder& decoder, std::vector<ProcessReport>& out) {
    if (const Status status = decoder.key("reports"); !status.ok()) {
        return status;
    }
    if (const Status status = decoder.begin_object(); !status.ok()) {
        return status;
    }
    out.clear();
    while (true) {
        Result<std::optional<std::string>> process = decoder.next_key();
        if (!process.ok()) {
            return process.status();
        }
        std::optional<std::string>& found = process.value();
        if (!found.has_value()) {
            return {};
        }
        if (out.size() == MAX_RECORD_PROCESSES) {
            return CORRUPT;
        }
        ProcessReport report;
        report.process = std::move(found.value());
        if (const Status status = read_report(decoder, report); !status.ok()) {
            return status;
        }
        out.push_back(std::move(report));
    }
}

Status read_checked(Decoder& decoder, std::vector<CheckedBuild>& out) {
    if (const Status status = decoder.key("checked"); !status.ok()) {
        return status;
    }
    if (const Status status = decoder.begin_object(); !status.ok()) {
        return status;
    }
    out.clear();
    while (true) {
        Result<std::optional<std::string>> protocol = decoder.next_key();
        if (!protocol.ok()) {
            return protocol.status();
        }
        std::optional<std::string>& found = protocol.value();
        if (!found.has_value()) {
            return {};
        }
        if (out.size() == MAX_PROTOCOLS) {
            return CORRUPT;
        }
        CheckedBuild entry;
        entry.protocol = std::move(found.value());
        // The build is the value of the key just read.
        Result<std::string> build = decoder.string_value();
        if (!build.ok()) {
            return build.status();
        }
        entry.build = std::move(build).value();
        out.push_back(std::move(entry));
    }
}

// Reads the object of `kind` with `fields`, then checks it with `valid`.
template <typename Record, typename Fields, typename Valid>
Result<Record> read_record(std::string_view text, std::size_t max_bytes,
                           std::string_view kind, Fields fields, Valid valid,
                           bool version_2 = false) {
    if (text.size() > max_bytes) {
        return TOO_LARGE;
    }
    Decoder decoder(text, LONGEST_STRING);
    Record record;
    Status status = decoder.begin_object();
    if (status.ok()) {
        status = decoder.header(kind, version_2);
    }
    if (status.ok()) {
        status = fields(decoder, record);
    }
    if (status.ok()) {
        status = decoder.end_object();
    }
    if (status.ok()) {
        status = decoder.end();
    }
    if (!status.ok()) {
        return status;
    }
    if (!valid(record)) {
        return CORRUPT;
    }
    return record;
}

Status meta_fields(Decoder& decoder, Meta& meta) {
    Status status = read_version(decoder, "version", meta.version);
    if (status.ok()) {
        status = read_optional_version(decoder, "parent", meta.parent);
    }
    if (status.ok()) {
        status = read_author(decoder, meta.author);
    }
    if (status.ok()) {
        status = read_time(decoder, "time_ms", meta.time_ms);
    }
    if (status.ok()) {
        status = read_text(decoder, "comment", meta.comment);
    }
    if (status.ok()) {
        status = read_text(decoder, "config_id", meta.config_id);
    }
    if (status.ok()) {
        status = read_text(decoder, "config_hash", meta.config_hash);
    }
    if (status.ok()) {
        status = read_text(decoder, "expanded_format", meta.expanded_format);
    }
    if (status.ok()) {
        status = read_checked(decoder, meta.checked);
    }
    return status;
}

Status apply_fields(Decoder& decoder, ApplyRecord& record) {
    Status status = read_version(decoder, "version", record.version);
    if (status.ok()) {
        status = read_optional_version(decoder, "previous", record.previous);
    }
    if (status.ok()) {
        status = read_enum(decoder, "kind", KIND_TEXTS, record.kind);
    }
    if (status.ok()) {
        status = read_list(decoder, "not_installed", MAX_RECORD_PROCESSES,
                           record.not_installed);
    }
    if (status.ok()) {
        status = read_enum(decoder, "state", STATE_TEXTS, record.state);
    }
    if (status.ok()) {
        status = read_time(decoder, "started_ms", record.started_ms);
    }
    if (status.ok()) {
        status = read_optional_time(decoder, "finished_ms", record.finished_ms);
    }
    if (status.ok()) {
        status = read_optional_version(decoder, "revert_to", record.revert_to);
    }
    if (status.ok() && decoder.version_2()) {
        std::string boot_id;
        status = read_text(decoder, "boot_id", boot_id);
        record.boot_id = std::move(boot_id);
    }
    if (status.ok()) {
        status = read_yes_no(decoder, "after_restart", record.after_restart);
    }
    if (status.ok()) {
        status = read_reports(decoder, record.reports);
    }
    // Version 2 exactly for the states version 1 lacks (13.2).
    if (status.ok() && decoder.version_2() != is_boot_switch(record.state)) {
        status = CORRUPT;
    }
    return status;
}

Status started_fields(Decoder& decoder, StartedEntry& entry) {
    Status status = read_version(decoder, "version", entry.version);
    if (status.ok()) {
        status = read_optional_version(decoder, "parent", entry.parent);
    }
    if (status.ok()) {
        status = read_author(decoder, entry.author);
    }
    if (status.ok()) {
        status = read_time(decoder, "time_ms", entry.time_ms);
    }
    if (status.ok()) {
        status = read_text(decoder, "comment", entry.comment);
    }
    if (status.ok()) {
        status = read_enum(decoder, "kind", KIND_TEXTS, entry.kind);
    }
    if (status.ok()) {
        status = read_list(decoder, "not_installed", MAX_RECORD_PROCESSES,
                           entry.not_installed);
    }
    if (status.ok()) {
        status = read_list(decoder, "warnings", MAX_WARNINGS, entry.warnings);
    }
    if (status.ok()) {
        status = read_count(decoder, "warnings_omitted", MAX_WARNINGS_OMITTED,
                            entry.warnings_omitted);
    }
    if (status.ok()) {
        status = read_enum(decoder, "origin", ORIGIN_TEXTS, entry.origin);
    }
    if (status.ok()) {
        status =
            read_optional_version(decoder, "rollback_of", entry.rollback_of);
    }
    return status;
}

Status result_fields(Decoder& decoder, ResultEntry& entry) {
    Status status = read_version(decoder, "version", entry.version);
    if (status.ok()) {
        status = read_time(decoder, "time_ms", entry.time_ms);
    }
    if (status.ok()) {
        status = read_enum(decoder, "result", STATE_TEXTS, entry.result);
    }
    if (status.ok()) {
        status = read_yes_no(decoder, "after_restart", entry.after_restart);
    }
    if (status.ok()) {
        status = read_reports(decoder, entry.reports);
    }
    if (status.ok()) {
        status = read_optional_version(decoder, "switched_back_to",
                                       entry.switched_back_to);
    }
    if (status.ok()) {
        status = read_optional_version(decoder, "last_good", entry.last_good);
    }
    return status;
}

Status switch_back_fields(Decoder& decoder, SwitchBackEntry& entry) {
    Status status = read_version(decoder, "refused", entry.refused);
    if (status.ok()) {
        status = read_version(decoder, "target", entry.target);
    }
    if (status.ok()) {
        status = read_time(decoder, "time_ms", entry.time_ms);
    }
    if (status.ok()) {
        status = read_text(decoder, "boot_id", entry.boot_id);
    }
    if (status.ok()) {
        status = read_text(decoder, "reason", entry.reason);
    }
    return status;
}

// The `entry` field names which kind follows; version 2 exactly for the
// kind version 1 lacks (13.2).
Status history_fields(Decoder& decoder, HistoryEntry& entry) {
    const Result<std::string> which = decoder.field("entry");
    if (!which.ok()) {
        return which.status();
    }
    const bool switch_back = which.value() == SWITCH_BACK_ENTRY;
    if (decoder.version_2() != switch_back) {
        return CORRUPT;
    }
    if (which.value() == STARTED_ENTRY) {
        return started_fields(decoder, entry.emplace<StartedEntry>());
    }
    if (which.value() == RESULT_ENTRY) {
        return result_fields(decoder, entry.emplace<ResultEntry>());
    }
    if (switch_back) {
        return switch_back_fields(decoder, entry.emplace<SwitchBackEntry>());
    }
    return CORRUPT;
}

}  // namespace

bool is_result(ApplyState state) noexcept {
    switch (state) {
        case ApplyState::APPLIED:
        case ApplyState::LATE:
        case ApplyState::FAILED:
        case ApplyState::NOT_APPLIED:
        case ApplyState::INCOMPLETE:
            return true;
        case ApplyState::STARTED:
        case ApplyState::REVERTING:
        case ApplyState::REVERTING_AT_BOOT:
        case ApplyState::SWITCHED_BACK:
            return false;
    }
    return false;
}

bool is_boot_switch(ApplyState state) noexcept {
    return state == ApplyState::REVERTING_AT_BOOT ||
           state == ApplyState::SWITCHED_BACK;
}

bool is_final(ApplyState state) noexcept {
    return is_result(state) || state == ApplyState::SWITCHED_BACK;
}

bool is_boot_id(std::string_view text) noexcept {
    // The groups of 8, 4, 4, 4 and 12 digits: a `-` at these places.
    constexpr std::array<std::size_t, 4> DASHES = {8, 13, 18, 23};
    if (text.size() != BOOT_ID_BYTES) {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        const bool dash_place = std::ranges::find(DASHES, i) != DASHES.end();
        const char letter = text[i];
        const bool lower_hex = (letter >= '0' && letter <= '9') ||
                               (letter >= 'a' && letter <= 'f');
        if (dash_place != (letter == '-') || (!dash_place && !lower_hex)) {
            return false;
        }
    }
    return true;
}

std::string_view to_text(ApplyKind kind) noexcept {
    return text_of(KIND_TEXTS, kind);
}

std::string_view to_text(ApplyState state) noexcept {
    return text_of(STATE_TEXTS, state);
}

std::string_view to_text(Origin origin) noexcept {
    return text_of(ORIGIN_TEXTS, origin);
}

namespace {

Status read_u64(Decoder& decoder, std::string_view name, std::uint64_t& out) {
    const Result<std::string> text = decoder.field(name);
    if (!text.ok()) {
        return text.status();
    }
    const std::optional<std::uint64_t> number = detail::parse_decimal(
        text.value(), std::numeric_limits<std::uint64_t>::max());
    if (!number.has_value()) {
        return CORRUPT;
    }
    out = *number;
    return {};
}

Status validator_fields(Decoder& decoder, ValidatorIdentity& identity) {
    Status status = read_u64(decoder, "device", identity.device);
    if (status.ok()) {
        status = read_u64(decoder, "inode", identity.inode);
    }
    if (status.ok()) {
        status = read_u64(decoder, "size", identity.size);
    }
    if (status.ok()) {
        status = read_u64(decoder, "mtime_ns", identity.mtime_ns);
    }
    return status;
}

bool valid_validator(const ValidatorIdentity& /*identity*/) {
    return true;
}

Result<std::string> write_validator_unguarded(
    const ValidatorIdentity& identity) {
    json::Writer writer;
    writer.begin_object(true);
    detail::write_header(writer, VALIDATOR_KIND);
    detail::write_field(writer, "device", decimal(identity.device));
    detail::write_field(writer, "inode", decimal(identity.inode));
    detail::write_field(writer, "size", decimal(identity.size));
    detail::write_field(writer, "mtime_ns", decimal(identity.mtime_ns));
    writer.end_object();
    return finish(writer);
}

Result<std::string> write_meta_unguarded(const Meta& meta) {
    if (!valid_meta(meta)) {
        return BAD_RECORD;
    }
    json::Writer writer;
    writer.begin_object(true);
    detail::write_header(writer, META_KIND);
    detail::write_field(writer, "version", decimal(meta.version));
    detail::write_optional(writer, "parent", optional_decimal(meta.parent));
    write_author(writer, meta.author);
    detail::write_field(writer, "time_ms",
                        decimal(static_cast<std::uint64_t>(meta.time_ms)));
    detail::write_field(writer, "comment", meta.comment);
    detail::write_field(writer, "config_id", meta.config_id);
    detail::write_field(writer, "config_hash", meta.config_hash);
    detail::write_field(writer, "expanded_format", meta.expanded_format);
    writer.key("checked");
    writer.begin_object(true);
    for (const CheckedBuild& entry : meta.checked) {
        detail::write_field(writer, entry.protocol, entry.build);
    }
    writer.end_object();
    writer.end_object();
    return finish(writer);
}

Result<std::string> write_apply_record_unguarded(const ApplyRecord& record) {
    if (!valid_apply_record(record)) {
        return BAD_RECORD;
    }
    json::Writer writer;
    writer.begin_object(true);
    const bool version_2 = is_boot_switch(record.state);
    detail::write_header(writer, APPLY_KIND, version_2);
    detail::write_field(writer, "version", decimal(record.version));
    detail::write_optional(writer, "previous",
                           optional_decimal(record.previous));
    detail::write_field(writer, "kind", to_text(record.kind));
    write_list(writer, "not_installed", record.not_installed);
    detail::write_field(writer, "state", to_text(record.state));
    detail::write_field(writer, "started_ms",
                        decimal(static_cast<std::uint64_t>(record.started_ms)));
    std::optional<std::uint64_t> finished;
    if (record.finished_ms.has_value()) {
        finished = static_cast<std::uint64_t>(record.finished_ms.value());
    }
    detail::write_optional(writer, "finished_ms", optional_decimal(finished));
    detail::write_optional(writer, "revert_to",
                           optional_decimal(record.revert_to));
    if (version_2) {
        detail::write_field(writer, "boot_id", record.boot_id.value_or(""));
    }
    detail::write_field(writer, "after_restart", yes_no(record.after_restart));
    write_reports(writer, record.reports, true);
    writer.end_object();
    return finish(writer);
}

Result<std::string> write_history_entry_unguarded(const HistoryEntry& entry) {
    if (!valid_history_entry(entry)) {
        return BAD_RECORD;
    }
    json::Writer writer;
    writer.begin_object();
    const auto* back = std::get_if<SwitchBackEntry>(&entry);
    detail::write_header(writer, HISTORY_KIND, back != nullptr);
    if (const auto* started = std::get_if<StartedEntry>(&entry)) {
        write_started(writer, *started);
    } else if (const auto* result = std::get_if<ResultEntry>(&entry)) {
        write_result(writer, *result);
    } else if (back != nullptr) {
        write_switch_back(writer, *back);
    }
    writer.end_object();
    // Every entry within the bounds of its fields fits
    // MAX_HISTORY_ENTRY_BYTES (`HistoryFile.TheLargestEntriesFitALine`).
    return finish(writer);
}

Result<Meta> read_meta_unguarded(std::string_view text) {
    return read_record<Meta>(text, MAX_META_BYTES, META_KIND, meta_fields,
                             valid_meta);
}

Result<ApplyRecord> read_apply_record_unguarded(std::string_view text) {
    return read_record<ApplyRecord>(text, MAX_APPLY_BYTES, APPLY_KIND,
                                    apply_fields, valid_apply_record,
                                    /*version_2=*/true);
}

Result<History> read_history_unguarded(std::string_view text,
                                       HistoryError& error) {
    if (text.size() > MAX_HISTORY_BYTES) {
        return TOO_LARGE;
    }
    History history;
    std::size_t start = 0;
    while (start < text.size()) {
        const std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) {
            history.torn_tail = true;
            break;
        }
        // The line with its line break, as the writer wrote it.
        const std::string_view line = text.substr(start, end + 1 - start);
        const bool last = end + 1 == text.size();
        if (last && line.find('\0') != std::string_view::npos) {
            // The zeros a power cut can leave in the last block, ending in
            // a line feed of a later write: the end of a cut append, not an
            // entry. The next append truncates them (13.2).
            history.torn_tail = true;
            break;
        }
        Result<HistoryEntry> entry = read_record<HistoryEntry>(
            line, MAX_HISTORY_ENTRY_BYTES, HISTORY_KIND, history_fields,
            valid_history_entry, /*version_2=*/true);
        if (!entry.ok()) {
            error.offset = start;
            error.line = history.entries.size() + 1;
            // A line of another format version is UNSUPPORTED; any other
            // refusal of a complete line, its size included, is a file
            // outside the format.
            if (entry.status().code() == StatusCode::UNSUPPORTED) {
                return entry.status();
            }
            return CORRUPT;
        }
        history.entries.push_back(std::move(entry).value());
        start = end + 1;
        history.complete_bytes = start;
    }
    return history;
}

// A warning fitted to the bounds of a `started` entry (D-194).
std::string fitted_warning(std::string_view text) {
    constexpr unsigned char FIRST_PRINTABLE = 0x20;
    constexpr unsigned char ASCII_DEL = 0x7F;
    constexpr unsigned char C1_LEAD = 0xC2;
    constexpr unsigned char C1_LOW = 0x80;
    constexpr unsigned char C1_HIGH = 0x9F;
    constexpr unsigned char FIRST_MULTIBYTE = 0x80;
    constexpr unsigned char CONTINUATION_MASK = 0xC0;
    constexpr unsigned char CONTINUATION = 0x80;
    const bool utf8 = json::valid_text(text);
    std::string out;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto byte = static_cast<unsigned char>(text[i]);
        const bool c1_control =
            byte == C1_LEAD && i + 1 < text.size() &&
            static_cast<unsigned char>(text[i + 1]) >= C1_LOW &&
            static_cast<unsigned char>(text[i + 1]) <= C1_HIGH;
        if (byte < FIRST_PRINTABLE || byte == ASCII_DEL ||
            (!utf8 && byte >= FIRST_MULTIBYTE)) {
            out.push_back('?');
        } else if (c1_control) {
            out.push_back('?');
            ++i;
        } else {
            out.push_back(text[i]);
        }
    }
    if (out.size() > MAX_WARNING_BYTES) {
        std::size_t cut = MAX_WARNING_BYTES;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) &
                           CONTINUATION_MASK) == CONTINUATION) {
            --cut;
        }
        out.resize(cut);
    }
    if (out.empty()) {
        out = "(empty)";
    }
    return out;
}

}  // namespace

Status set_warnings(StartedEntry& entry,
                    std::span<const std::string> warnings) {
    try {
        std::vector<std::string> kept;
        const std::size_t count = std::min(warnings.size(), MAX_WARNINGS);
        kept.reserve(count);
        for (const std::string& warning : warnings.first(count)) {
            kept.push_back(fitted_warning(warning));
        }
        entry.warnings = std::move(kept);
        entry.warnings_omitted = std::min<std::uint64_t>(
            warnings.size() - count, MAX_WARNINGS_OMITTED);
        return {};
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

Result<std::string> write_meta(const Meta& meta) {
    return guarded([&] { return write_meta_unguarded(meta); });
}

Result<std::string> write_validator(const ValidatorIdentity& identity) {
    return guarded([&] { return write_validator_unguarded(identity); });
}

Result<ValidatorIdentity> read_validator(std::string_view text) {
    return guarded([&] {
        return read_record<ValidatorIdentity>(text, MAX_VALIDATOR_BYTES,
                                              VALIDATOR_KIND, validator_fields,
                                              valid_validator);
    });
}

Result<std::string> write_apply_record(const ApplyRecord& record) {
    return guarded([&] { return write_apply_record_unguarded(record); });
}

Result<std::string> write_history_entry(const HistoryEntry& entry) {
    return guarded([&] { return write_history_entry_unguarded(entry); });
}

Result<Meta> read_meta(std::string_view text) {
    return guarded([&] { return read_meta_unguarded(text); });
}

Result<ApplyRecord> read_apply_record(std::string_view text) {
    return guarded([&] { return read_apply_record_unguarded(text); });
}

Result<History> read_history(std::string_view text, HistoryError* error) {
    HistoryError ignored;
    HistoryError& where = error != nullptr ? *error : ignored;
    where = HistoryError{};
    return guarded([&] { return read_history_unguarded(text, where); });
}

}  // namespace scada::confstore
