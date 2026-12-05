#include "scada/confctl/history.h"

#include "output.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <map>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace scada::confctl {

namespace {

using confstore::HistoryEntry;
using confstore::ResultEntry;
using confstore::StartedEntry;
using confstore::SwitchBackEntry;
using confstore::VersionNumber;

constexpr std::int64_t MS_PER_SECOND = 1000;
constexpr int TM_YEAR_BASE = 1900;

// One item of the output, newest first: a version (its `started` entry,
// its result, or both) or a switch back at boot.
struct Item {
    const StartedEntry* started = nullptr;
    const ResultEntry* result = nullptr;
    const SwitchBackEntry* switch_back = nullptr;
};

// The items of `entries`, newest first, at most `limit`.
std::vector<Item> items_of(std::span<const HistoryEntry> entries,
                           std::optional<std::size_t> limit) {
    std::map<VersionNumber, const ResultEntry*> results;
    std::map<VersionNumber, bool> started;
    for (const HistoryEntry& entry : entries) {
        if (const auto* result = std::get_if<ResultEntry>(&entry)) {
            results.emplace(result->version, result);
        } else if (const auto* begun = std::get_if<StartedEntry>(&entry)) {
            started[begun->version] = true;
        }
    }
    std::vector<Item> items;
    for (const HistoryEntry& entry : std::views::reverse(entries)) {
        if (limit.has_value() && items.size() >= *limit) {
            break;
        }
        if (const auto* begun = std::get_if<StartedEntry>(&entry)) {
            const auto found = results.find(begun->version);
            items.push_back(
                {.started = begun,
                 .result = found == results.end() ? nullptr : found->second,
                 .switch_back = nullptr});
        } else if (const auto* result = std::get_if<ResultEntry>(&entry)) {
            // Shown with its `started` entry, unless that has rotated out.
            if (!started.contains(result->version)) {
                items.push_back({.started = nullptr,
                                 .result = result,
                                 .switch_back = nullptr});
            }
        } else if (const auto* back = std::get_if<SwitchBackEntry>(&entry)) {
            items.push_back(
                {.started = nullptr, .result = nullptr, .switch_back = back});
        }
    }
    return items;
}

std::string joined(const std::vector<std::string>& names) {
    std::string text;
    for (const std::string& name : names) {
        if (!text.empty()) {
            text += ", ";
        }
        text += name;
    }
    return text;
}

std::string origin_text(const StartedEntry& started) {
    std::string text(confstore::to_text(started.origin));
    if (started.rollback_of.has_value()) {
        text += " of version " + std::to_string(*started.rollback_of);
    }
    return text;
}

std::string result_line(const ResultEntry& result) {
    std::string line = "  result: ";
    line += confstore::to_text(result.result);
    line += " at " + utc_text(result.time_ms);
    if (result.after_restart) {
        line += ", after restart";
    }
    if (result.switched_back_to.has_value()) {
        line += ", switched back to version " +
                std::to_string(*result.switched_back_to);
    }
    line += '\n';
    std::string took;
    for (const confstore::ProcessReport& report : result.reports) {
        if (!took.empty()) {
            took += ", ";
        }
        took += report.process + " ";
        took += report.elapsed_ms.has_value()
                    ? std::to_string(*report.elapsed_ms) + " ms"
                    : std::string("no report");
    }
    if (!took.empty()) {
        line += "  took: " + took + '\n';
    }
    return line;
}

std::string version_text(const Item& item) {
    std::string text;
    if (item.started != nullptr) {
        const StartedEntry& started = *item.started;
        text += "version " + std::to_string(started.version) + "  " +
                utc_text(started.time_ms) + "  " + started.author.name +
                " (uid " + std::to_string(started.author.uid) + ")  " +
                origin_text(started) + '\n';
        text += "  comment: " + started.comment + '\n';
        text += "  apply: ";
        text += confstore::to_text(started.kind);
        if (started.parent.has_value()) {
            text += ", after version " + std::to_string(*started.parent);
        }
        text += '\n';
        if (!started.not_installed.empty()) {
            text += "  not installed: " + joined(started.not_installed) + '\n';
        }
        const std::uint64_t warnings =
            started.warnings.size() + started.warnings_omitted;
        if (warnings > 0) {
            text += "  warnings: " + std::to_string(warnings) + '\n';
        }
    } else {
        text += "version " + std::to_string(item.result->version) +
                "  (its commit entry has rotated out of the history)\n";
    }
    text += item.result != nullptr ? result_line(*item.result)
                                   : std::string("  result: none yet\n");
    return text;
}

std::string switch_back_text(const SwitchBackEntry& back) {
    return "switch back at boot  " + utc_text(back.time_ms) + "  version " +
           std::to_string(back.refused) + " refused, back to version " +
           std::to_string(back.target) + "  (boot " + back.boot_id + ")\n" +
           "  reason: " + back.reason + '\n';
}

void append_string_list(std::string& out,
                        const std::vector<std::string>& list) {
    out += '[';
    for (std::size_t index = 0; index < list.size(); ++index) {
        if (index > 0) {
            out += ',';
        }
        detail::append_json_string(out, list[index]);
    }
    out += ']';
}

void append_result_json(std::string& out, const ResultEntry& result) {
    out += R"({"result":)";
    detail::append_json_string(out, confstore::to_text(result.result));
    out += R"(,"time":)";
    detail::append_json_string(out, utc_text(result.time_ms));
    out += R"(,"after_restart":)";
    out += result.after_restart ? "true" : "false";
    out += R"(,"switched_back_to":)";
    out += result.switched_back_to.has_value()
               ? std::to_string(*result.switched_back_to)
               : std::string("null");
    out += R"(,"processes":[)";
    for (std::size_t index = 0; index < result.reports.size(); ++index) {
        const confstore::ProcessReport& report = result.reports[index];
        out += index > 0 ? "," : "";
        out += R"({"process":)";
        detail::append_json_string(out, report.process);
        out += R"(,"elapsed_ms":)";
        out += report.elapsed_ms.has_value()
                   ? std::to_string(*report.elapsed_ms)
                   : std::string("null");
        out += '}';
    }
    out += "]}";
}

void append_version_json(std::string& out, const Item& item) {
    const VersionNumber version =
        item.started != nullptr ? item.started->version : item.result->version;
    out += R"({"kind":"version","version":)" + std::to_string(version);
    if (item.started != nullptr) {
        const StartedEntry& started = *item.started;
        out += R"(,"time":)";
        detail::append_json_string(out, utc_text(started.time_ms));
        out += R"(,"author":{"name":)";
        detail::append_json_string(out, started.author.name);
        out += R"(,"uid":)" + std::to_string(started.author.uid) + "}";
        out += R"(,"origin":)";
        detail::append_json_string(out, confstore::to_text(started.origin));
        out += R"(,"rollback_of":)";
        out += started.rollback_of.has_value()
                   ? std::to_string(*started.rollback_of)
                   : std::string("null");
        out += R"(,"comment":)";
        detail::append_json_string(out, started.comment);
        out += R"(,"apply":)";
        detail::append_json_string(out, confstore::to_text(started.kind));
        out += R"(,"parent":)";
        out += started.parent.has_value() ? std::to_string(*started.parent)
                                          : std::string("null");
        out += R"(,"not_installed":)";
        append_string_list(out, started.not_installed);
        out += R"(,"warnings":)" + std::to_string(started.warnings.size() +
                                                  started.warnings_omitted);
    } else {
        out += R"(,"rotated_out":true)";
    }
    out += R"(,"result":)";
    if (item.result != nullptr) {
        append_result_json(out, *item.result);
    } else {
        out += "null";
    }
    out += '}';
}

void append_switch_back_json(std::string& out, const SwitchBackEntry& back) {
    out += R"({"kind":"switch_back","time":)";
    detail::append_json_string(out, utc_text(back.time_ms));
    out += R"(,"refused":)" + std::to_string(back.refused);
    out += R"(,"target":)" + std::to_string(back.target);
    out += R"(,"boot_id":)";
    detail::append_json_string(out, back.boot_id);
    out += R"(,"reason":)";
    detail::append_json_string(out, back.reason);
    out += '}';
}

}  // namespace

std::optional<VersionNumber> active_before(
    std::span<const HistoryEntry> entries, VersionNumber active) {
    // Each change of `active`, in the order written: from, to.
    std::vector<std::pair<std::optional<VersionNumber>, VersionNumber>> moves;
    std::optional<VersionNumber> current;
    for (const HistoryEntry& entry : entries) {
        if (const auto* begun = std::get_if<StartedEntry>(&entry)) {
            // The parent its commit recorded: the history's own record, even
            // when the entries before it have rotated out (the C++ review of
            // PR 279).
            moves.emplace_back(begun->parent, begun->version);
            current = begun->version;
        } else if (const auto* result = std::get_if<ResultEntry>(&entry)) {
            if (result->result == confstore::ApplyState::NOT_APPLIED &&
                !moves.empty() && moves.back().second == result->version) {
                // Commit step 3 never moved `active`.
                current = moves.back().first;
                moves.pop_back();
            } else if (result->switched_back_to.has_value() &&
                       current == result->version) {
                moves.emplace_back(current, *result->switched_back_to);
                current = result->switched_back_to;
            }
        } else if (const auto* back = std::get_if<SwitchBackEntry>(&entry)) {
            moves.emplace_back(back->refused, back->target);
            current = back->target;
        }
    }
    for (const auto& [from, to] : std::views::reverse(moves)) {
        if (to == active) {
            return from;
        }
    }
    return std::nullopt;
}

std::string utc_text(std::int64_t time_ms) {
    const std::int64_t seconds_part = time_ms / MS_PER_SECOND;
    const std::int64_t millis =
        std::max<std::int64_t>(time_ms % MS_PER_SECOND, 0);
    const auto seconds = static_cast<std::time_t>(seconds_part);
    std::tm parts{};
    // On failure `parts` stays zero and a recognisably wrong date shows.
    static_cast<void>(::gmtime_r(&seconds, &parts));
    // `value` in decimal, padded with zeros to `width` digits.
    const auto padded = [](std::int64_t value, std::size_t width) {
        std::string digits = std::to_string(std::max<std::int64_t>(value, 0));
        if (digits.size() < width) {
            digits.insert(0, width - digits.size(), '0');
        }
        return digits;
    };
    constexpr std::size_t YEAR = 4;
    constexpr std::size_t FIELD = 2;
    constexpr std::size_t MILLIS = 3;
    return padded(std::int64_t{parts.tm_year} + TM_YEAR_BASE, YEAR) + '-' +
           padded(std::int64_t{parts.tm_mon} + 1, FIELD) + '-' +
           padded(parts.tm_mday, FIELD) + 'T' + padded(parts.tm_hour, FIELD) +
           ':' + padded(parts.tm_min, FIELD) + ':' +
           padded(parts.tm_sec, FIELD) + '.' + padded(millis, MILLIS) + 'Z';
}

std::string history_text(std::span<const HistoryEntry> entries,
                         std::optional<std::size_t> limit) {
    const std::vector<Item> items = items_of(entries, limit);
    if (items.empty()) {
        return "The history is empty: nothing was committed yet.\n";
    }
    std::string text;
    for (const Item& item : items) {
        if (!text.empty()) {
            text += '\n';
        }
        text += item.switch_back != nullptr
                    ? switch_back_text(*item.switch_back)
                    : version_text(item);
    }
    return text;
}

std::string history_json(std::span<const HistoryEntry> entries,
                         std::optional<std::size_t> limit) {
    std::string out = R"({"command":"history","entries":[)";
    bool first = true;
    for (const Item& item : items_of(entries, limit)) {
        out += first ? "" : ",";
        first = false;
        if (item.switch_back != nullptr) {
            append_switch_back_json(out, *item.switch_back);
        } else {
            append_version_json(out, item);
        }
    }
    out += "]}\n";
    return out;
}

}  // namespace scada::confctl
