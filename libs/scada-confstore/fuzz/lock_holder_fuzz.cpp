// Fuzz target for the reader of the lock holder's record (decision D-195).
// What it accepts must hold a positive pid and a command of free text.

#include "scada/common/panic.h"
#include "scada/common/result.h"
#include "scada/confstore/lock.h"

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
    const scada::Result<scada::confstore::LockHolder> holder =
        scada::confstore::parse_lock_holder(input);
    if (holder.ok() &&
        (holder.value().pid <= 0 || holder.value().command.empty() ||
         holder.value().command.size() >
             scada::confstore::MAX_LOCK_COMMAND_BYTES)) {
        scada::panic("lock holder: accepted a record outside its format");
    }
    return 0;
}
