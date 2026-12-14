// Fuzz target of the Modbus simulator's RTU request parse (D-288): the
// input is what a line received, parsed as RTU requests one after another,
// each answered by a device with every fault off. Aborts when:
//   - a parse claims more bytes than it was given, or a frame of fewer than
//     4 or more than 256 bytes;
//   - a frame it takes has a CRC that does not match;
//   - the frame is split at any offset and a prefix is anything but
//     NEED_MORE (a driver's frame arrives in pieces);
//   - an answer on the RTU wire is longer than 256 bytes or its CRC does
//     not match.

#include "scada/modbus_sim/device.h"
#include "scada/modbus_sim/frame.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <vector>

namespace {

using scada::modbus_sim::Device;
using scada::modbus_sim::Framing;
using scada::modbus_sim::MAX_RTU_FRAME_BYTES;
using scada::modbus_sim::Parsed;
using scada::modbus_sim::RTU_CRC_BYTES;

constexpr std::size_t SHORTEST = 4;
constexpr unsigned BYTE_BITS = 8;
constexpr unsigned LOW_BYTE = 0xFFU;

void require(bool condition) {
    if (!condition) {
        std::abort();
    }
}

bool crc_right(std::span<const std::byte> frame) {
    if (frame.size() < RTU_CRC_BYTES) {
        return false;
    }
    const std::size_t body = frame.size() - RTU_CRC_BYTES;
    const std::uint16_t crc = scada::modbus_sim::rtu_crc(frame.first(body));
    return std::to_integer<unsigned>(frame[body]) == (crc & LOW_BYTE) &&
           std::to_integer<unsigned>(frame[body + 1]) == (crc >> BYTE_BITS);
}

void requests(std::span<const std::byte> bytes) {
    Device device;
    device.set_gap(scada::modbus_sim::Gap::ZERO, 0);
    while (!bytes.empty()) {
        const Parsed parsed = scada::modbus_sim::parse_rtu_request(bytes);
        if (parsed.kind == Parsed::Kind::NEED_MORE ||
            parsed.kind == Parsed::Kind::BROKEN) {
            return;
        }
        require(parsed.length >= SHORTEST);
        require(parsed.length <= bytes.size());
        require(parsed.length <= MAX_RTU_FRAME_BYTES);
        const std::span<const std::byte> frame = bytes.first(parsed.length);
        require(crc_right(frame));
        for (std::size_t split = 0; split < frame.size(); ++split) {
            require(
                scada::modbus_sim::parse_rtu_request(frame.first(split)).kind ==
                Parsed::Kind::NEED_MORE);
        }
        if (parsed.kind == Parsed::Kind::WRITE) {
            (void)scada::modbus_sim::write_values(parsed.request);
        }
        const scada::modbus_sim::Reply reply =
            parsed.kind == Parsed::Kind::READ ||
                    parsed.kind == Parsed::Kind::WRITE
                ? device.reply(parsed.request, 1, 0)
                : device.unsupported(parsed.request, 0);
        const std::vector<std::byte> wire =
            scada::modbus_sim::wire_bytes(reply, parsed.request, Framing::RTU);
        require(wire.size() <= MAX_RTU_FRAME_BYTES);
        require(crc_right(wire));
        bytes = bytes.subspan(parsed.length);
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    requests(std::as_bytes(std::span(data, size)));
    return 0;
}
