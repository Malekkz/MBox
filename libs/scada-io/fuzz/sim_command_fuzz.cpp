// The control tool's command parser over any bytes (driver interface
// contract 14; #107, D-307): it never crashes, and every command it
// accepts names a channel and a line within their limits.

#include "scada/io/sim_command.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <variant>

namespace {

void require(bool condition) {
    if (!condition) {
        std::abort();
    }
}

bool is_name(const std::string& name) {
    return !name.empty() && name.size() <= scada::io::sim::MAX_NAME_BYTES &&
           name.find(' ') == std::string::npos;
}

struct Check {
    void operator()(const scada::io::sim::SetInput& set) const {
        require(is_name(set.channel) && is_name(set.line));
        require(std::isfinite(set.value));
    }
    void operator()(const scada::io::sim::ClearInput& clear) const {
        require(is_name(clear.channel) && is_name(clear.line));
    }
    void operator()(const scada::io::sim::SetOpen& open) const {
        require(is_name(open.channel));
    }
    void operator()(const scada::io::sim::SetCalls& calls) const {
        require(is_name(calls.channel));
    }
    void operator()(const scada::io::sim::SetDelay& delay) const {
        require(is_name(delay.channel));
        require(delay.ms <= scada::io::sim::MAX_DELAY_MS);
    }
    void operator()(const scada::io::sim::SetWrites& writes) const {
        require(is_name(writes.channel) && is_name(writes.line));
    }
    void operator()(const scada::io::sim::Read& read) const {
        require(is_name(read.channel));
    }
    void operator()(const scada::io::sim::CommandError& refused) const {
        require(!refused.message.empty());
    }
};

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> input(data, size);
    std::string line;
    line.reserve(input.size());
    for (const std::uint8_t byte : input) {
        line.push_back(static_cast<char>(byte));
    }
    std::visit(Check{}, scada::io::sim::parse_command(line));
    return 0;
}
