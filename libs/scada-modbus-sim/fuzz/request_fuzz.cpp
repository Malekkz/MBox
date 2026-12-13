// Fuzz target of the Modbus simulator's parsers (D-243): the first byte
// chooses one. Even: the rest is what a connection received, parsed as
// requests one after another, each answered by a device with every fault
// off; odd: the rest is control text, parsed line by line. Aborts when a
// parse claims more bytes than it was given, or a read it accepts gets an
// answer that is not a whole frame.

#include "scada/modbus_sim/command.h"
#include "scada/modbus_sim/device.h"
#include "scada/modbus_sim/frame.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using scada::modbus_sim::Device;
using scada::modbus_sim::Parsed;

void require(bool condition) {
    if (!condition) {
        std::abort();
    }
}

void requests(std::span<const std::byte> bytes) {
    Device device;
    device.set_gap(scada::modbus_sim::Gap::ZERO, 0);
    while (!bytes.empty()) {
        const Parsed parsed = scada::modbus_sim::parse_request(bytes);
        if (parsed.kind == Parsed::Kind::NEED_MORE ||
            parsed.kind == Parsed::Kind::BROKEN) {
            return;
        }
        require(parsed.length >= scada::modbus_sim::MBAP_BYTES + 1);
        require(parsed.length <= bytes.size());
        require(parsed.length <= scada::modbus_sim::MAX_FRAME_BYTES);
        if (parsed.kind == Parsed::Kind::WRITE) {
            (void)scada::modbus_sim::write_values(parsed.request);
        }
        const scada::modbus_sim::Reply reply =
            parsed.kind == Parsed::Kind::READ ||
                    parsed.kind == Parsed::Kind::WRITE
                ? device.reply(parsed.request, 1, 0)
                : device.unsupported(parsed.request, 0);
        require(reply.frame.size() >= scada::modbus_sim::MBAP_BYTES + 2);
        require(reply.frame.size() <= scada::modbus_sim::MAX_FRAME_BYTES);
        const Parsed answer = scada::modbus_sim::parse_request(reply.frame);
        require(answer.kind != Parsed::Kind::BROKEN &&
                answer.kind != Parsed::Kind::NEED_MORE);
        require(answer.length == reply.frame.size());
        bytes = bytes.subspan(parsed.length);
    }
}

void commands(std::string_view text) {
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        (void)scada::modbus_sim::parse_command(text.substr(0, end));
        if (end == std::string_view::npos) {
            return;
        }
        text.remove_prefix(end + 1);
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::byte> bytes =
        std::as_bytes(std::span(data, size));
    if (bytes.empty()) {
        return 0;
    }
    if ((std::to_integer<unsigned>(bytes[0]) & 1U) == 0) {
        requests(bytes.subspan(1));
        return 0;
    }
    std::string text;
    text.reserve(bytes.size() - 1);
    for (const std::byte byte : bytes.subspan(1)) {
        text.push_back(static_cast<char>(byte));
    }
    commands(text);
    return 0;
}
