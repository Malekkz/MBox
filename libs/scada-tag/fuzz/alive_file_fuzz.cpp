// Fuzz target for the alive file parser (contract 1.2, section 12; decision
// D-171). The alive file is outside input to every process that restores
// retained values. A file that parses must encode back to the same bytes,
// so that what the parser accepts is exactly what the format allows; every
// entry must be found by its name, and the table scada-tagd loads it into
// must give the same entries back.

#include "alive_file.h"
#include "retain_file.h"

#include "scada/common/panic.h"
#include "scada/common/result.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> input(data, size);
    std::vector<std::byte> bytes(input.size());
    std::ranges::transform(input, bytes.begin(),
                           [](std::uint8_t byte) { return std::byte{byte}; });
    std::string detail;
    const scada::Result<scada::tag::AliveFile> file =
        scada::tag::decode_alive_file(bytes, detail);
    if (!file.ok()) {
        return 0;
    }
    const scada::Result<std::vector<std::byte>> again =
        scada::tag::encode_alive_file(file.value(), detail);
    if (!again.ok() || again.value() != bytes) {
        scada::panic("an alive file that parses does not encode to its bytes");
    }
    for (const scada::tag::AliveEntry& entry : file.value().entries) {
        const scada::tag::AliveEntry* found =
            scada::tag::find_alive(file.value(), entry.process);
        if (found == nullptr || !(*found == entry)) {
            scada::panic("an entry of an alive file is not found by its name");
        }
    }
    scada::tag::AliveTable table;
    table.load(file.value());
    if (table.file(scada::tag::RetainClockSample{}).entries !=
        file.value().entries) {
        scada::panic("the alive table does not keep the entries it loaded");
    }
    return 0;
}
