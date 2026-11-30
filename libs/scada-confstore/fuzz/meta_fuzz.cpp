// Fuzz target for the meta.json reader (configuration schemas 13.2). It reads
// any input; what it accepts must be written again, and read back equal.

#include "scada/common/panic.h"
#include "scada/common/result.h"
#include "scada/confstore/records.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> bytes(data, size);
    std::string input;
    input.reserve(bytes.size());
    for (const std::uint8_t byte : bytes) {
        input.push_back(static_cast<char>(byte));
    }
    const scada::Result<scada::confstore::Meta> record =
        scada::confstore::read_meta(input);
    if (!record.ok()) {
        return 0;
    }
    const scada::Result<std::string> written =
        scada::confstore::write_meta(record.value());
    if (!written.ok()) {
        scada::panic("meta.json: the writer refused what the reader accepted");
    }
    const scada::Result<scada::confstore::Meta> again =
        scada::confstore::read_meta(written.value());
    if (!again.ok() || !(again.value() == record.value())) {
        scada::panic("meta.json: the round trip changed the record");
    }
    return 0;
}
