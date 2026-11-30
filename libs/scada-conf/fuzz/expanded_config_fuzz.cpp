// Fuzz target of the loader of the expanded file (configuration schemas
// contract 13.3; decision D-192): any input is read as a whole or refused
// as a whole, within the limits; a file it accepts is written again to the
// same configuration and, as the writer writes it, read back equal. The
// seeds are expanded files of the conformance corpus and cut or changed
// copies of them.

#include "expanded_compare.h"
#include "scada/common/panic.h"
#include "scada/common/result.h"
#include "scada/conf/expanded_config.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace {

// Small limits, so that the fuzzer reaches each of them.
constexpr std::size_t MAX_BYTES = std::size_t{256} << 10U;
constexpr std::size_t MAX_NODES = 4096;
constexpr std::size_t MAX_DEPTH = 12;
constexpr std::size_t MAX_SCALAR = 512;
constexpr std::size_t MAX_KEY = 16;
constexpr std::size_t MAX_FILES = 16;
constexpr std::size_t MAX_INSTANCES = 8;
constexpr std::size_t MAX_OUTPUTS = 8;

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    // libFuzzer hands over bytes; the loader takes the same bytes as text.
    const std::span<const std::uint8_t> bytes(data, size);
    std::string text;
    text.reserve(bytes.size());
    for (const std::uint8_t byte : bytes) {
        text.push_back(static_cast<char>(byte));
    }
    scada::conf::ExpandedFileLimits limits;
    limits.bytes = MAX_BYTES;
    limits.nodes = MAX_NODES;
    limits.depth = MAX_DEPTH;
    limits.scalar_bytes = MAX_SCALAR;
    limits.key_bytes = MAX_KEY;
    limits.files = MAX_FILES;
    limits.instances = MAX_INSTANCES;
    limits.outputs = MAX_OUTPUTS;
    // The file names its process; the loader takes only the one it is
    // asked for, so both of the seeds' processes are tried.
    scada::Result<scada::conf::ExpandedConfig> loaded =
        scada::conf::load_expanded_config(text, "io", limits);
    if (!loaded.ok()) {
        loaded = scada::conf::load_expanded_config(text, "drv-modbus", limits);
    }
    if (!loaded.ok()) {
        return 0;
    }
    const scada::Result<std::string> written =
        scada::conf::write_expanded_config(loaded.value());
    if (!written.ok()) {
        scada::panic("the writer refused a configuration the loader read");
    }
    const scada::Result<scada::conf::ExpandedConfig> again =
        scada::conf::load_expanded_config(written.value(),
                                          loaded.value().process);
    if (!again.ok()) {
        scada::panic("the loader refused what the writer wrote");
    }
    if (!scada::conf::config_difference(again.value(), loaded.value())
             .empty()) {
        scada::panic("the expanded file changed in a round trip");
    }
    return 0;
}
