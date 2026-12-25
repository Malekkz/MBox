// Fuzz target for the file that names the configuration scada-io last
// served (D-354), which its stop step reads as untrusted input. Whatever is
// accepted must be exactly what the writer writes for it: one text for one
// configuration.

#include "running_config.h"

#include "scada/common/result.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <variant>

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    std::string input;
    input.reserve(size);
    for (const std::byte byte : std::as_bytes(std::span(data, size))) {
        input.push_back(static_cast<char>(byte));
    }
    const scada::driver::detail::RunningRead read =
        scada::driver::detail::parse_running(input);
    const auto* const config =
        std::get_if<scada::driver::detail::RunningConfig>(&read);
    if (config == nullptr) {
        return 0;
    }
    const scada::Result<std::string> text =
        scada::driver::detail::running_text(*config);
    if (!text.ok() || text.value() != input) {
        std::abort();
    }
    return 0;
}
