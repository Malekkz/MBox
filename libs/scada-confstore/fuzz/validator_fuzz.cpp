// Fuzz target for the reader of a version's `validator` record
// (configuration schemas 13.2, D-271). It reads any input; what it accepts
// must be written again, and read back equal.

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
    const scada::Result<scada::confstore::ValidatorIdentity> record =
        scada::confstore::read_validator(input);
    if (!record.ok()) {
        return 0;
    }
    const scada::Result<std::string> written =
        scada::confstore::write_validator(record.value());
    if (!written.ok()) {
        scada::panic("validator: the writer refused what the reader accepted");
    }
    const scada::Result<scada::confstore::ValidatorIdentity> again =
        scada::confstore::read_validator(written.value());
    if (!again.ok() || !(again.value() == record.value())) {
        scada::panic("validator: the round trip changed the record");
    }
    return 0;
}
