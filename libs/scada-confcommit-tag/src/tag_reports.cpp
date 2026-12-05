// The reports of an apply as the tag database holds them (configuration
// schemas 12.5, 13.5; tag database 11.4; decision D-210).

#include "scada/confcommit/tag_reports.h"

#include "consistent_reading.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confcommit/observe.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/store.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/tag_set_json.h"

#include <array>
#include <bit>
#include <cstdint>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confcommit {

namespace {

constexpr Status NO_MEMORY{StatusCode::RESOURCE_EXHAUSTED,
                           "no memory to read a tag set"};
constexpr Status BAD_TAG_SET{
    StatusCode::DATA_CORRUPT,
    "the tag set of a version cannot be read; its processes are unknown"};

constexpr std::string_view PROCESS_PREFIX = "sys.proc.";

std::string hex_of(
    const std::array<std::uint8_t, SCADA_CONFIG_HASH_SIZE>& bytes) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned NIBBLE = 4;
    constexpr unsigned LOW = 0x0F;
    std::string text;
    text.reserve(bytes.size() * 2);
    for (const std::uint8_t byte : bytes) {
        text.push_back(DIGITS[byte >> NIBBLE]);
        text.push_back(DIGITS[byte & LOW]);
    }
    return text;
}

}  // namespace

TagReportSource::TagReportSource(TagDatabasePlace place)
    : place_(std::move(place)) {}

TagReportSource::~TagReportSource() {
    detach();
}

void TagReportSource::detach() noexcept {
    scada_tag_detach(ctx_);
    ctx_ = nullptr;
    handles_.clear();
}

bool TagReportSource::ensure_observed() {
    if (ctx_ != nullptr) {
        scada_status status{};
        if (scada_tag_status(ctx_, &status) != SCADA_E_RETIRING) {
            return true;
        }
        detach();
    }
    const scada_attach_opts options{
        .base_dir = place_.base_dir.empty() ? nullptr : place_.base_dir.c_str(),
        .retain_dir = nullptr,
        .tagd_uid = place_.tagd_uid};
    if (scada_tag_observe_opts(&options, &ctx_) != SCADA_OK) {
        ctx_ = nullptr;
        return false;
    }
    return true;
}

Result<std::vector<std::string>> TagReportSource::processes(
    const confstore::Store& store, VersionNumber version) {
    try {
        const Result<confstore::Version> opened = store.open_version(version);
        if (!opened.ok()) {
            return opened.status();
        }
        const Result<std::string> text = confstore::read_file_at(
            opened.value().dir.get(), std::string(confstore::TAG_SET_FILE),
            tag::MAX_TAG_SET_JSON_BYTES);
        if (!text.ok()) {
            return text.status();
        }
        std::string detail;
        const Result<tag::TagSet> set =
            tag::parse_tag_set_json(text.value(), detail);
        if (!set.ok()) {
            return BAD_TAG_SET;
        }
        std::vector<std::string> names;
        names.reserve(set.value().processes.size());
        for (const tag::ProcessDefinition& process : set.value().processes) {
            names.push_back(process.name);
        }
        return names;
    } catch (const std::bad_alloc&) {
        return NO_MEMORY;
    }
}

std::optional<std::string> TagReportSource::generation_hash() {
    if (!ensure_observed()) {
        return std::nullopt;
    }
    std::array<std::uint8_t, SCADA_CONFIG_HASH_SIZE> hash{};
    if (scada_tag_config_hash(ctx_, hash.data()) != SCADA_OK) {
        return std::nullopt;
    }
    return hex_of(hash);
}

std::optional<std::uint32_t> TagReportSource::handle_of(
    const std::string& name) {
    auto found = handles_.find(name);
    if (found == handles_.end()) {
        std::uint32_t resolved_handle = 0;
        std::optional<std::uint32_t> resolved;
        if (scada_tag_resolve(ctx_, name.c_str(), &resolved_handle) ==
            SCADA_OK) {
            resolved = resolved_handle;
        }
        found = handles_.emplace(name, resolved).first;
    }
    return found->second;
}

ProcessReading TagReportSource::read(const std::string& process) {
    try {
        if (!ensure_observed()) {
            return {};
        }
        const std::string prefix = std::string(PROCESS_PREFIX) + process;
        const std::optional<std::uint32_t> id_handle =
            handle_of(prefix + ".config_id");
        const std::optional<std::uint32_t> state_handle =
            handle_of(prefix + ".config_state");
        // Id, state, id, as #289 asks; never reordered (decision D-232).
        const auto read_id = [&]() -> IdRead {
            if (!id_handle.has_value()) {
                return {};
            }
            scada_value value{};
            const int code = scada_tag_read(ctx_, *id_handle, &value);
            return {.value = report_value(code, value, SCADA_TYPE_UINT64),
                    .change_count = value.change_count};
        };
        const auto read_state = [&]() -> std::optional<std::int64_t> {
            if (!state_handle.has_value()) {
                return std::nullopt;
            }
            scada_value value{};
            const int code = scada_tag_read(ctx_, *state_handle, &value);
            const std::optional<std::uint64_t> bits =
                report_value(code, value, SCADA_TYPE_INT64);
            if (!bits.has_value()) {
                return std::nullopt;
            }
            return std::bit_cast<std::int64_t>(*bits);
        };
        return consistent_reading(read_id, read_state);
    } catch (const std::bad_alloc&) {
        // Nothing read is no report: the window decides.
        return {};
    }
}

}  // namespace scada::confcommit
