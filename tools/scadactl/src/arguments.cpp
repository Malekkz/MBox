#include "scada/ctl/arguments.h"

#include "scada/ctl/format.h"
#include "scada/ctl/pattern.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::ctl {

const std::string_view USAGE =
    "Usage: scadactl [options] status\n"
    "       scadactl [options] tag list [<pattern>]\n"
    "       scadactl [options] tag get <name>\n"
    "       scadactl [options] tag watch <pattern> [--count <n>]\n"
    "       scadactl [--json] config stage <dir>\n"
    "       scadactl [--json] config validate\n"
    "       scadactl [--json] config commit [--confirm] [--comment <text>]\n"
    "       scadactl [--json] config rollback [<version>] [--confirm]\n"
    "                [--comment <text>]\n"
    "       scadactl [--json] config history [--limit <n>]\n"
    "       scadactl [--json] config diff [<old> <new>] [--files]\n"
    "       scadactl --help\n"
    "\n"
    "Reads the shared-memory tag database directly. It only reads: it\n"
    "writes nothing to shared memory and needs no entry in the tag set. It\n"
    "must run as a member of the group scada, or as root.\n"
    "\n"
    "Membership of the group scada means unaudited read access to every tag:\n"
    "these reads are not recorded anywhere. It also allows creating files in\n"
    "the generation directory and locking the proc region of a process,\n"
    "which can keep that process from attaching. scadactl does neither, but\n"
    "grant the group only to accounts that are trusted that far.\n"
    "\n"
    "Commands:\n"
    "  status               The generation and its state, whether scada-tagd\n"
    "                       is up, every process with its state and heartbeat\n"
    "                       age, and every owner with its process and whether\n"
    "                       that process is down (owner_down).\n"
    "  tag list [<pattern>] Every tag whose name matches <pattern>, or every\n"
    "                       tag, with its type, owner, value, quality, flags\n"
    "                       and age, in name order.\n"
    "  tag get <name>       The tag <name>, with the same fields and its\n"
    "                       source and update times.\n"
    "  tag watch <pattern>  The current value of every tag that matches\n"
    "                       <pattern>, then each change as its owner writes\n"
    "                       it, until stopped by SIGINT (Ctrl-C) or SIGTERM.\n"
    "                       A line \"gap\" says that changes of an owner were\n"
    "                       lost, and why; its tags are then read again.\n"
    "\n"
    "Patterns: '*' matches any characters, dots included, and '?' exactly\n"
    "one. Every other character matches itself; tag names use a-z, 0-9, '_',\n"
    "'.' and '-'. Quote a pattern so that the shell does not expand it.\n"
    "\n"
    "Options:\n"
    "  --json               Print JSON: one document for status, tag list\n"
    "                       and tag get; one document per line for tag\n"
    "                       watch. Times are in ns, CLOCK_REALTIME, UTC.\n"
    "  --count <n>          tag watch only: exit after <n> changes, 1 or\n"
    "                       more. Lines of the current values and gaps are\n"
    "                       not counted.\n"
    "  --base-dir <dir>     Directory of the tag database.\n"
    "                       Default: /dev/shm/scada\n"
    "  --tagd-uid <uid>     User id that must own the database directory\n"
    "                       and its header. Default: the uid of the user\n"
    "                       scada-tagd.\n"
    "  --confirm            config commit and rollback only: commit without\n"
    "                       asking.\n"
    "  --comment <text>     config commit and rollback only: the comment of\n"
    "                       the commit; without it the command asks for it\n"
    "                       on the terminal.\n"
    "  --limit <n>          config history only: show at most <n> items,\n"
    "                       the newest, 1 or more.\n"
    "  --files              config diff only: the files that differ and\n"
    "                       their counts, without their lines.\n"
    "  --help               Show this text and exit.\n"
    "\n"
    "Marks: in the human-readable form the first column of a tag is '!' for\n"
    "a BAD value (OWNER_DOWN included) or one that could not be read, '~'\n"
    "for an UNCERTAIN one or a GOOD one with a flag other than RESTORED and\n"
    "LOCAL_TIME (STALE, COMM_FAIL, SUBSTITUTED, ...), and blank otherwise.\n"
    "A value of '-' means there is none: the tag was never written, or its\n"
    "owner is missing. In JSON every document has \"schema\": 1, every tag\n"
    "carries \"bad\" ('!'), \"attention\" ('~') and \"stale\" as true or\n"
    "false, \"value\" null when there is none and a time null when there is\n"
    "none; a FLOAT64 that is not finite is the string \"nan\", \"inf\" or\n"
    "\"-inf\". A change line of tag watch has no \"update_time_ns\" and no\n"
    "\"change_count\": a change ring does not hold them. Age is the time\n"
    "since the owner last wrote the tag, on CLOCK_MONOTONIC.\n"
    "\n"
    "When scada-tagd is down, tag list and tag get start with the line\n"
    "\"! scada-tagd down: ...\" and carry \"tagd_down\": true in JSON; tag\n"
    "watch writes such a line, or {\"event\":\"tagd\"}, when it goes down or\n"
    "comes back. Values are still marked right then: every reader judges\n"
    "each process itself. What stops is the down flag scada-tagd keeps\n"
    "(TAGD FLAG in status), and no new generation is made. Nothing read\n"
    "from a generation that was retired meanwhile is shown: it is read again\n"
    "from the new one.\n"
    "\n"
    "Exit codes: 0 success, also when scada-tagd is down or every tag is\n"
    "BAD (the output shows it); 1 error (no database, no such tag, no\n"
    "access, output that cannot be written, a change ring that does not\n"
    "match the database); 2 wrong arguments. The config commands have\n"
    "their own, below.\n";

namespace {

// Parses an unsigned decimal number with no sign, no spaces and no other
// characters, at most `maximum`.
template <typename T>
std::optional<T> parse_unsigned(std::string_view text, T maximum) {
    if (text.empty()) {
        return std::nullopt;
    }
    T value = 0;
    const char* const end = text.data() + text.size();
    const auto [ptr, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || ptr != end || value > maximum) {
        return std::nullopt;
    }
    return value;
}

// What the options say, before the command words are looked at.
struct Scan {
    std::vector<std::string_view> words;
    bool help = false;
    bool base_dir_given = false;
};

// Stores the value `value` of the option `option` in `result`. False, with
// `detail`, if it is given twice or is not valid.
bool take_option_value(std::string_view option, std::string_view value,
                       Arguments& result, Scan& scan, std::string& detail) {
    if (option == "--base-dir") {
        if (scan.base_dir_given) {
            detail = "--base-dir is given twice";
            return false;
        }
        scan.base_dir_given = true;
        result.base_dir = value;
        return true;
    }
    if (option == "--comment") {
        if (result.comment) {
            detail = "--comment is given twice";
            return false;
        }
        result.comment = std::string(value);
        return true;
    }
    if (option == "--tagd-uid") {
        if (result.tagd_uid) {
            detail = "--tagd-uid is given twice";
            return false;
        }
        // 4,294,967,295 is (uid_t)-1, which is no user.
        constexpr std::uint32_t LAST_UID = 0xFFFF'FFFEU;
        result.tagd_uid = parse_unsigned<std::uint32_t>(value, LAST_UID);
        if (!result.tagd_uid) {
            detail = "--tagd-uid needs a user id from 0 to 4294967294";
            return false;
        }
        return true;
    }
    if (option == "--limit") {
        if (result.limit) {
            detail = "--limit is given twice";
            return false;
        }
        const std::optional<std::uint64_t> limit =
            parse_unsigned<std::uint64_t>(value, UINT32_MAX);
        if (!limit || *limit == 0) {
            detail = "--limit needs a whole number of 1 or more";
            return false;
        }
        result.limit = static_cast<std::size_t>(*limit);
        return true;
    }
    // --count
    if (result.count) {
        detail = "--count is given twice";
        return false;
    }
    result.count = parse_unsigned<std::uint64_t>(value, UINT64_MAX);
    if (!result.count || *result.count == 0) {
        detail = "--count needs a whole number of 1 or more";
        return false;
    }
    return true;
}

// The field of an option without a value, or none.
bool* flag_of(std::string_view arg, Arguments& result) {
    if (arg == "--json") {
        return &result.json;
    }
    if (arg == "--confirm") {
        return &result.confirm;
    }
    if (arg == "--files") {
        return &result.files_only;
    }
    return nullptr;
}

// Sorts `args` into options, stored in `result` and `scan`, and the
// remaining words, in `scan.words`.
bool scan_arguments(std::span<const std::string_view> args, Arguments& result,
                    Scan& scan, std::string& detail) {
    bool options_ended = false;
    for (std::size_t index = 0; index < args.size(); ++index) {
        const std::string_view arg = args[index];
        if (options_ended || !arg.starts_with("--")) {
            scan.words.push_back(arg);
        } else if (arg == "--") {
            options_ended = true;
        } else if (arg == "--help") {
            scan.help = true;
        } else if (bool* const flag = flag_of(arg, result); flag != nullptr) {
            if (*flag) {
                detail.assign(arg);
                detail.append(" is given twice");
                return false;
            }
            *flag = true;
        } else if (arg == "--base-dir" || arg == "--tagd-uid" ||
                   arg == "--count" || arg == "--comment" || arg == "--limit") {
            if (index + 1 >= args.size() || args[index + 1].empty()) {
                detail.assign(arg);
                detail.append(" needs a value");
                return false;
            }
            ++index;
            if (!take_option_value(arg, args[index], result, scan, detail)) {
                return false;
            }
        } else {
            detail = "unknown option ";
            append_terminal_safe(detail, arg);
            return false;
        }
    }
    return true;
}

// The pattern `text` into `result.pattern`.
bool take_pattern(std::string_view text, Arguments& result,
                  std::string& detail) {
    auto pattern = TagPattern::parse(text, detail);
    if (!pattern) {
        return false;
    }
    result.pattern = std::move(*pattern);
    return true;
}

// The words after `tag`.
bool parse_tag_command(std::span<const std::string_view> rest,
                       Arguments& result, std::string& detail) {
    if (rest.empty()) {
        detail = "tag needs a command: list, get or watch";
        return false;
    }
    const std::string_view sub = rest.front();
    const std::span<const std::string_view> operands = rest.subspan(1);
    if (sub == "list") {
        if (operands.size() > 1) {
            detail = "tag list takes at most one pattern";
            return false;
        }
        result.command = Command::TAG_LIST;
        return operands.empty() ||
               take_pattern(operands.front(), result, detail);
    }
    if (sub == "get") {
        if (operands.size() != 1) {
            detail = "tag get takes exactly one tag name";
            return false;
        }
        if (!scada::tag::is_valid_name(operands.front(), SCADA_TAG_NAME_MAX)) {
            detail =
                "a tag name is 1 to 127 characters of a-z, 0-9, '_', '.' and "
                "'-'";
            return false;
        }
        result.command = Command::TAG_GET;
        result.name = operands.front();
        return true;
    }
    if (sub == "watch") {
        if (operands.size() != 1) {
            detail = "tag watch takes exactly one pattern";
            return false;
        }
        result.command = Command::TAG_WATCH;
        return take_pattern(operands.front(), result, detail);
    }
    detail = "unknown tag command ";
    append_terminal_safe(detail, sub);
    return false;
}

// `config diff [<old> <new>]` (D-299).
bool parse_config_diff(std::span<const std::string_view> operands,
                       Arguments& result, std::string& detail) {
    // No one-argument form (D-299): `diff <v>` would read either way.
    if (!operands.empty() && operands.size() != 2) {
        detail =
            "config diff takes no version (staging/ against the active "
            "one) or two: <old> <new>";
        return false;
    }
    result.command = Command::CONFIG_DIFF;
    if (operands.empty()) {
        return true;
    }
    result.old_version = parse_unsigned<std::uint64_t>(operands[0], UINT64_MAX);
    result.new_version = parse_unsigned<std::uint64_t>(operands[1], UINT64_MAX);
    if (!result.old_version || *result.old_version == 0 ||
        !result.new_version || *result.new_version == 0) {
        detail = "config diff needs version numbers of 1 or more";
        return false;
    }
    return true;
}

// The words after `config` (configuration schemas 13; D-208).
bool parse_config_command(std::span<const std::string_view> rest,
                          Arguments& result, std::string& detail) {
    if (rest.empty()) {
        detail =
            "config needs a command: stage, validate, commit, rollback, "
            "history or diff";
        return false;
    }
    const std::string_view sub = rest.front();
    const std::span<const std::string_view> operands = rest.subspan(1);
    if (sub == "stage") {
        if (operands.size() != 1 || operands.front().empty()) {
            detail = "config stage takes exactly one directory";
            return false;
        }
        result.command = Command::CONFIG_STAGE;
        result.config_source = operands.front();
        return true;
    }
    if (sub == "validate") {
        if (!operands.empty()) {
            detail = "config validate takes no arguments";
            return false;
        }
        result.command = Command::CONFIG_VALIDATE;
        return true;
    }
    if (sub == "commit") {
        if (!operands.empty()) {
            detail = "config commit takes no arguments but its options";
            return false;
        }
        result.command = Command::CONFIG_COMMIT;
        return true;
    }
    if (sub == "rollback") {
        if (operands.size() > 1) {
            detail = "config rollback takes at most one version";
            return false;
        }
        result.command = Command::CONFIG_ROLLBACK;
        if (operands.empty()) {
            return true;
        }
        result.version =
            parse_unsigned<std::uint64_t>(operands.front(), UINT64_MAX);
        if (!result.version || *result.version == 0) {
            detail = "config rollback needs a version number of 1 or more";
            return false;
        }
        return true;
    }
    if (sub == "history") {
        if (!operands.empty()) {
            detail = "config history takes no arguments but --limit";
            return false;
        }
        result.command = Command::CONFIG_HISTORY;
        return true;
    }
    if (sub == "diff") {
        return parse_config_diff(operands, result, detail);
    }
    detail = "unknown config command ";
    append_terminal_safe(detail, sub);
    return false;
}

// The command words.
bool parse_command(std::span<const std::string_view> words, Arguments& result,
                   std::string& detail) {
    if (words.empty()) {
        detail = "no command given";
        return false;
    }
    const std::string_view command = words.front();
    const std::span<const std::string_view> rest = words.subspan(1);
    if (command == "status") {
        if (!rest.empty()) {
            detail = "status takes no arguments";
            return false;
        }
        result.command = Command::STATUS;
        return true;
    }
    if (command == "tag") {
        return parse_tag_command(rest, result, detail);
    }
    if (command == "config") {
        return parse_config_command(rest, result, detail);
    }
    detail = "unknown command ";
    append_terminal_safe(detail, command);
    return false;
}

}  // namespace

std::optional<Arguments> parse_arguments(std::span<const std::string_view> args,
                                         std::string& detail) {
    Arguments result;
    Scan scan;
    if (!scan_arguments(args, result, scan, detail)) {
        return std::nullopt;
    }
    if (scan.help) {
        result.command = Command::HELP;
        return result;
    }
    if (!parse_command(scan.words, result, detail)) {
        return std::nullopt;
    }
    if (result.count && result.command != Command::TAG_WATCH) {
        detail = "--count is an option of tag watch only";
        return std::nullopt;
    }
    if ((result.confirm || result.comment) &&
        result.command != Command::CONFIG_COMMIT &&
        result.command != Command::CONFIG_ROLLBACK) {
        detail =
            "--confirm and --comment are options of config commit and "
            "rollback only";
        return std::nullopt;
    }
    if (result.limit && result.command != Command::CONFIG_HISTORY) {
        detail = "--limit is an option of config history only";
        return std::nullopt;
    }
    if (result.files_only && result.command != Command::CONFIG_DIFF) {
        detail = "--files is an option of config diff only";
        return std::nullopt;
    }
    const bool config = result.command == Command::CONFIG_STAGE ||
                        result.command == Command::CONFIG_VALIDATE ||
                        result.command == Command::CONFIG_COMMIT ||
                        result.command == Command::CONFIG_ROLLBACK ||
                        result.command == Command::CONFIG_HISTORY ||
                        result.command == Command::CONFIG_DIFF;
    if (config && (scan.base_dir_given || result.tagd_uid)) {
        detail =
            "--base-dir and --tagd-uid are options of the tag database "
            "commands only";
        return std::nullopt;
    }
    return result;
}

}  // namespace scada::ctl
