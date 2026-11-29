#ifndef SCADA_CONF_TESTS_TAG_SET_CASES_H
#define SCADA_CONF_TESTS_TAG_SET_CASES_H

// Trees for the tests of stage 6 (#101): a tree validated with a unit's
// users, or offline, and the tag set it gives as lines of text, sorted, so
// that a test compares it with the tables of contract 12.2 to 12.4.
// Invented names, users and uids only.

#include "expand_cases.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/schema.h"
#include "scada/conf/tag_set.h"
#include "scada/conf/validate.h"
#include "scada/tag/tag_set.h"
#include "scada/tag/types.h"
#include "scada/test/temp_directory.h"
#include "tag_set_builder.h"
#include "validate_internal.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {

// The uid of the first service user of the test unit.
inline constexpr std::uint32_t FIRST_UID = 900;

// The service users of a unit: `scada-<process>` with uid 900 and up, in the
// order of contract 12.2.
inline std::map<std::string, std::uint32_t, std::less<>> unit_users() {
    std::map<std::string, std::uint32_t, std::less<>> users;
    std::uint32_t uid = FIRST_UID;
    for (const std::string_view process :
         {"tagd", "control", "cmd", "alarm", "hist", "api", "audit", "io",
          "drv-modbus"}) {
        users.emplace("scada-" + std::string(process), uid++);
    }
    return users;
}

// Validates the tree of `files`, with a system.yaml unless it holds one.
inline Result<Validation> validated_with(const Files& files, const Users& users,
                                         const StageSixHooks& hooks = {}) {
    std::optional<test::TempDirectory> temp =
        test::TempDirectory::create("scada-conf-tag-set-");
    if (!temp) {
        return Status(StatusCode::INTERNAL, "no temporary directory");
    }
    Files all = files;
    all.try_emplace("system.yaml", SYSTEM);
    for (const auto& [path, content] : all) {
        const fs::path full = temp->path() / path;
        fs::create_directories(full.parent_path());
        std::ofstream out(full, std::ios::binary);
        out << content;
    }
    return validate_and_expand_with(temp->path(), users, {}, {},
                                    SchemaSet::builtin(), hooks);
}

// The errors of a validation in the form of contract 1.4.
inline Lines error_lines(const Validation& validation) {
    Lines lines;
    for (const Diagnostic& error : validation.report.errors) {
        lines.push_back(format(error));
    }
    return lines;
}

inline std::string_view type_name(scada::tag::TagType type) {
    switch (type) {
        case scada::tag::TagType::BOOL:
            return "bool";
        case scada::tag::TagType::INT64:
            return "int64";
        case scada::tag::TagType::UINT64:
            return "uint64";
        case scada::tag::TagType::FLOAT64:
            return "float64";
        case scada::tag::TagType::STRING:
            return "string";
    }
    return "?";
}

// One line per process, owner, queue and tag, sorted.
inline Lines tag_set_lines(const scada::tag::TagSet& set) {
    Lines lines;
    lines.push_back("heartbeat_check_ms " +
                    std::to_string(set.heartbeat_check_ms));
    for (const scada::tag::ProcessDefinition& process : set.processes) {
        lines.push_back("process " + process.name + " uid " +
                        std::to_string(process.uid) + " timeout " +
                        std::to_string(process.heartbeat_timeout_ms) +
                        (process.realtime ? " realtime" : ""));
    }
    for (const scada::tag::OwnerDefinition& owner : set.owners) {
        lines.push_back("owner " + owner.name + " of " + owner.process +
                        " ring " + std::to_string(owner.change_ring_capacity));
    }
    for (const scada::tag::QueueDefinition& queue : set.queues) {
        lines.push_back("queue " + queue.name + " " + queue.producer + " -> " +
                        queue.consumer + " " + std::to_string(queue.capacity));
    }
    for (const scada::tag::TagDefinition& tag : set.tags) {
        std::string line = "tag " + tag.name + " " + tag.owner + " " +
                           std::string(type_name(tag.type));
        if (tag.retain) {
            line += " retain";
        }
        if (tag.retain_now) {
            line += " retain_now";
        }
        if (tag.writable_by_command) {
            line += " writable";
        }
        lines.push_back(std::move(line));
    }
    std::ranges::sort(lines);
    return lines;
}

inline std::string_view kind_name(GeneratedKind kind) {
    switch (kind) {
        case GeneratedKind::PROCESS:
            return "process";
        case GeneratedKind::CHANNEL:
            return "channel";
        case GeneratedKind::TASK:
            return "task";
        case GeneratedKind::SCAN:
            return "scan";
    }
    return "?";
}

// The map of generated names (12.3), one line per name in name order:
// `<name> <kind> <of>`, then ` on <protocol>` when it has one.
inline Lines name_map_lines(const BuiltTagSet& built) {
    Lines names;
    for (const auto& [name, source] : built.names) {
        names.push_back(name + " " + std::string(kind_name(source.kind)) + " " +
                        source.of +
                        (source.protocol.empty() ? std::string()
                                                 : " on " + source.protocol));
    }
    return names;
}

// True if the map of generated names lists exactly the owners and queues of
// the tag set (conformance test 14).
inline bool lists_every_generated_name(const BuiltTagSet& built) {
    std::set<std::string> listed;
    for (const auto& [name, source] : built.names) {
        listed.insert(name);
    }
    std::set<std::string> generated;
    for (const scada::tag::OwnerDefinition& owner : built.tag_set.owners) {
        generated.insert(owner.name);
    }
    for (const scada::tag::QueueDefinition& queue : built.tag_set.queues) {
        generated.insert(queue.name);
    }
    return listed == generated;
}

// `hash` in lower-case hexadecimal.
inline std::string hex_of(const scada::tag::ConfigHash& hash) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned NIBBLE_BITS = 4;
    constexpr unsigned NIBBLE_MASK = 0xF;
    std::string text;
    for (const std::uint8_t byte : hash) {
        text.push_back(DIGITS.at(byte >> NIBBLE_BITS));
        text.push_back(DIGITS.at(byte & NIBBLE_MASK));
    }
    return text;
}

// The lines of `lines` that start with `prefix`.
inline Lines starting_with(const Lines& lines, std::string_view prefix) {
    Lines found;
    for (const std::string& line : lines) {
        if (line.starts_with(prefix)) {
            found.push_back(line);
        }
    }
    return found;
}

}  // namespace scada::conf

#endif  // SCADA_CONF_TESTS_TAG_SET_CASES_H
