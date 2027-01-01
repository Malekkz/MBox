#include "scada/io/sim_tool.h"

#include "scada/common/mapped_region.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/io/sim_command.h"
#include "scada/io/sim_state.h"

#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace scada::io::sim {

namespace {

constexpr std::string_view USAGE =
    "usage: scada-io-sim --state PATH create [--ring SLOTS] "
    "NAME=KEY[,KEY]...\n"
    "       scada-io-sim --state PATH COMMAND [WORD]...\n"
    "       scada-io-sim --help\n"
    "\n"
    "The control tool of the scada-io simulator (driver interface contract\n"
    "14). `create` makes the state file at PATH, mode 0660, for the channels\n"
    "given, each NAME with its line KEYs (a line's `line`, or its `channel`\n"
    "as a decimal number), and SLOTS writes per channel's report (1 to\n"
    "65,536; 1024 if not given). A name may not hold `=` nor a key `,`.\n"
    "\n"
    "Commands, each changing the state at PATH:\n"
    "  set CHANNEL LINE VALUE           an input's value, over its profile\n"
    "  clear CHANNEL LINE               back to the profile\n"
    "  open CHANNEL ok|failed|absent|refused\n"
    "                                   how the channel's next opens answer\n"
    "  calls CHANNEL ok|failed          every call FAILED (silence), or not\n"
    "  delay CHANNEL read|write|safe MS a call takes at least MS ms\n"
    "  writes CHANNEL LINE apply|refuse a write of the line applied or "
    "REFUSED\n"
    "and reading it:\n"
    "  report CHANNEL   each write attempt: N write|safe KEY 0|1\n"
    "                   applied|refused scada-io|scada-io-safe TIME_NS, or\n"
    "                   N incomplete; then dropped COUNT (attempts a full\n"
    "                   report did not keep)\n"
    "  levels CHANNEL   each line: KEY 0|1|unset\n"
    "\n"
    "Exit status: 0 done, 1 the state could not be made or opened or has no\n"
    "such channel or line, 2 the arguments are not a command.\n";

constexpr std::string_view PREFIX = "scada-io-sim: ";

int usage_error(std::ostream& err, std::string_view why) {
    err << PREFIX << why << "\n"
        << "(scada-io-sim --help shows the usage)\n";
    return TOOL_USAGE;
}

int failed(std::ostream& err, std::string_view why) {
    err << PREFIX << why << "\n";
    return TOOL_FAILED;
}

// The reason a Result failed: with errno's text where the state says it is
// set, and saying so for a path already taken.
std::string reason(const Status& status) {
    std::string out(status.message());
    if (status.code() == StatusCode::ALREADY_EXISTS) {
        out += ": something is already there";
    } else if (status.code() == StatusCode::IO_ERROR) {
        out += ": ";
        out += std::generic_category().message(errno);
    }
    return out;
}

std::vector<std::string_view> split_on(std::string_view text, char mark) {
    std::vector<std::string_view> out;
    std::size_t pos = 0;
    while (true) {
        const std::size_t end = text.find(mark, pos);
        if (end == std::string_view::npos) {
            out.push_back(text.substr(pos));
            return out;
        }
        out.push_back(text.substr(pos, end - pos));
        pos = end + 1;
    }
}

int create(const std::string& path, std::span<const std::string_view> args,
           std::ostream& err) {
    std::uint32_t slots = DEFAULT_RING_SLOTS;
    std::size_t next = 0;
    if (!args.empty() && args.front() == "--ring") {
        if (args.size() < 2) {
            return usage_error(err, "--ring needs a number of slots");
        }
        const std::string_view digits = args[1];
        const auto [end, error] = std::from_chars(
            digits.data(), digits.data() + digits.size(), slots);
        if (digits.empty() || error != std::errc{} ||
            end != digits.data() + digits.size() || slots == 0 ||
            slots > SIM_MAX_RING_SLOTS) {
            return usage_error(err, "--ring " + std::string(digits) +
                                        ": not a number of slots (1 to "
                                        "65,536)");
        }
        next = 2;
    }
    std::vector<SimChannelSpec> specs;
    for (const std::string_view spec : args.subspan(next)) {
        const std::size_t equals = spec.find('=');
        if (equals == std::string_view::npos || equals == 0 ||
            equals + 1 == spec.size()) {
            return usage_error(err, "not a channel as NAME=KEY[,KEY]...: " +
                                        std::string(spec));
        }
        SimChannelSpec channel;
        channel.name = std::string(spec.substr(0, equals));
        for (const std::string_view key :
             split_on(spec.substr(equals + 1), ',')) {
            channel.lines.emplace_back(key);
        }
        specs.push_back(std::move(channel));
    }
    if (specs.empty()) {
        return usage_error(err, "create needs at least one channel");
    }
    const Result<SimState> made = SimState::create(path, specs, slots);
    if (!made.ok()) {
        return made.status().code() == StatusCode::INVALID_ARGUMENT
                   ? usage_error(err, made.status().message())
                   : failed(err, path + ": " + reason(made.status()));
    }
    return TOOL_OK;
}

// The channel's index in `state`, or a failure written to `err`.
std::optional<std::uint32_t> channel_of(const SimState& state,
                                        const std::string& name,
                                        std::ostream& err) {
    std::optional<std::uint32_t> found = state.find_channel(name);
    if (!found) {
        (void)failed(err, "no channel " + name + " in the state");
    }
    return found;
}

std::optional<std::uint32_t> line_of(const SimState& state,
                                     std::uint32_t channel,
                                     const std::string& key,
                                     std::ostream& err) {
    std::optional<std::uint32_t> found = state.find_line(channel, key);
    if (!found) {
        (void)failed(err, "no line " + key + " in the channel");
    }
    return found;
}

int print_report(const SimState& state, std::uint32_t channel,
                 std::ostream& out) {
    const std::vector<SimLevel> keys = state.levels(channel);
    const SimReportCopy copy = state.report(channel);
    std::size_t number = 0;
    for (const SimWrite& write : copy.writes) {
        out << number;
        ++number;
        if (!write.complete || write.line >= keys.size()) {
            out << " incomplete\n";
            continue;
        }
        out << (write.call == Call::SAFE ? " safe " : " write ")
            << keys.at(write.line).key << (write.value ? " 1 " : " 0 ")
            << (write.applied ? "applied " : "refused ")
            << (write.writer == SimWriter::SAFE ? "scada-io-safe "
                                                : "scada-io ")
            << write.time_ns << "\n";
    }
    out << "dropped " << copy.dropped << "\n";
    return TOOL_OK;
}

int print_levels(const SimState& state, std::uint32_t channel,
                 std::ostream& out) {
    for (const SimLevel& line : state.levels(channel)) {
        out << line.key << " ";
        if (!line.level) {
            out << "unset\n";
        } else {
            out << (*line.level ? "1\n" : "0\n");
        }
    }
    return TOOL_OK;
}

// Carries out a parsed command on the state at `path`.
class Runner {
public:
    Runner(std::string path, std::ostream& out, std::ostream& err)
        : path_(std::move(path)), out_(&out), err_(&err) {}

    [[nodiscard]] int operator()(const Read& command) const {
        const Result<SimState> opened =
            SimState::open(path_, MapAccess::READ_ONLY);
        if (!opened.ok()) {
            return failed(*err_, path_ + ": " + reason(opened.status()));
        }
        const SimState& state = opened.value();
        const std::optional<std::uint32_t> channel =
            channel_of(state, command.channel, *err_);
        if (!channel) {
            return TOOL_FAILED;
        }
        return command.levels ? print_levels(state, *channel, *out_)
                              : print_report(state, *channel, *out_);
    }

    [[nodiscard]] int operator()(const SetInput& command) const {
        return on_line(
            command.channel, command.line,
            [&](SimState& state, std::uint32_t channel, std::uint32_t line) {
                state.set_input(channel, line, command.value);
            });
    }

    [[nodiscard]] int operator()(const ClearInput& command) const {
        return on_line(
            command.channel, command.line,
            [&](SimState& state, std::uint32_t channel, std::uint32_t line) {
                state.set_input(channel, line, std::nullopt);
            });
    }

    [[nodiscard]] int operator()(const SetWrites& command) const {
        return on_line(
            command.channel, command.line,
            [&](SimState& state, std::uint32_t channel, std::uint32_t line) {
                state.set_write_mode(channel, line, command.mode);
            });
    }

    [[nodiscard]] int operator()(const SetOpen& command) const {
        return on_channel(command.channel,
                          [&](SimState& state, std::uint32_t channel) {
                              state.set_open_fault(channel, command.fault);
                          });
    }

    [[nodiscard]] int operator()(const SetCalls& command) const {
        return on_channel(command.channel,
                          [&](SimState& state, std::uint32_t channel) {
                              state.set_calls_failed(channel, command.failed);
                          });
    }

    [[nodiscard]] int operator()(const SetDelay& command) const {
        return on_channel(
            command.channel, [&](SimState& state, std::uint32_t channel) {
                state.set_delay(channel, command.call, command.ms);
            });
    }

    [[nodiscard]] int operator()(const CommandError& command) const {
        return usage_error(*err_, command.message);
    }

private:
    template <typename Apply>
    [[nodiscard]] int on_channel(const std::string& name, Apply apply) const {
        Result<SimState> opened = SimState::open(path_, MapAccess::READ_WRITE);
        if (!opened.ok()) {
            return failed(*err_, path_ + ": " + reason(opened.status()));
        }
        SimState& state = opened.value();
        const std::optional<std::uint32_t> channel =
            channel_of(state, name, *err_);
        if (!channel) {
            return TOOL_FAILED;
        }
        apply(state, *channel);
        return TOOL_OK;
    }

    template <typename Apply>
    [[nodiscard]] int on_line(const std::string& name, const std::string& key,
                              Apply apply) const {
        int status = TOOL_OK;
        const int opened =
            on_channel(name, [&](SimState& state, std::uint32_t channel) {
                const std::optional<std::uint32_t> line =
                    line_of(state, channel, key, *err_);
                if (!line) {
                    status = TOOL_FAILED;
                    return;
                }
                apply(state, channel, *line);
            });
        return opened != TOOL_OK ? opened : status;
    }

    std::string path_;
    std::ostream* out_;
    std::ostream* err_;
};

int command(const std::string& path, std::span<const std::string_view> words,
            std::ostream& out, std::ostream& err) {
    std::string line;
    for (const std::string_view word : words) {
        if (word.empty() ||
            word.find_first_of(" \t\n") != std::string_view::npos) {
            return usage_error(err,
                               "a word of a command is empty or holds "
                               "a space");
        }
        if (!line.empty()) {
            line += ' ';
        }
        line += word;
    }
    if (line.size() > MAX_COMMAND_BYTES) {
        return usage_error(err, "the command is longer than 1024 bytes");
    }
    const Command parsed = parse_command(line);
    return std::visit(Runner(path, out, err), parsed);
}

}  // namespace

int run_tool(std::span<const std::string_view> args, std::ostream& out,
             std::ostream& err) {
    if (args.size() == 1 && args.front() == "--help") {
        out << USAGE;
        return TOOL_OK;
    }
    if (args.size() < 3 || args.front() != "--state") {
        return usage_error(err, "expected --state PATH and a command");
    }
    const std::string path(args[1]);
    if (path.empty()) {
        return usage_error(err, "--state needs a path");
    }
    const std::span<const std::string_view> rest = args.subspan(2);
    if (rest.front() == "create") {
        return create(path, rest.subspan(1), err);
    }
    return command(path, rest, out, err);
}

}  // namespace scada::io::sim
