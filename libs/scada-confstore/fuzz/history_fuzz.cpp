// Fuzz target for the history reader (configuration schemas 13.2). It reads any
// input; what it accepts must be written again, and read back equal.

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
    const scada::Result<scada::confstore::History> history =
        scada::confstore::read_history(input);
    if (!history.ok()) {
        return 0;
    }
    if (history.value().complete_bytes > input.size() ||
        history.value().torn_tail !=
            (history.value().complete_bytes < input.size())) {
        scada::panic("history: the complete part is misplaced");
    }
    std::string written;
    for (const scada::confstore::HistoryEntry& entry :
         history.value().entries) {
        const scada::Result<std::string> line =
            scada::confstore::write_history_entry(entry);
        if (!line.ok()) {
            scada::panic(
                "history: the writer refused what the reader accepted");
        }
        written += line.value();
    }
    const scada::Result<scada::confstore::History> again =
        scada::confstore::read_history(written);
    if (!again.ok() || again.value().torn_tail ||
        !(again.value().entries == history.value().entries)) {
        scada::panic("history: the round trip changed the entries");
    }
    return 0;
}
