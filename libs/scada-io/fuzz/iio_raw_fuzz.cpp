// The `iio` backend's parse of a `_raw` attribute over any bytes (driver
// interface contract 13; #107 slice 107-h1, D-403): the kernel's driver
// writes the text, so it is outside input. It never crashes, and a value it
// accepts is an integer of at most 2^53 in magnitude that the text spells.

#include "scada/io/iio_sysfs.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>

namespace {

constexpr double MAX_MAGNITUDE = 9007199254740992.0;  // 2^53
constexpr double DECIMAL = 10.0;

void require(bool condition) {
    if (!condition) {
        std::abort();
    }
}

}  // namespace

// NOLINTNEXTLINE(readability-identifier-naming): the name is set by libFuzzer
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data,
                                      std::size_t size) {
    const std::span<const std::uint8_t> input(data, size);
    std::string text;
    text.reserve(input.size());
    for (const std::uint8_t byte : input) {
        text.push_back(static_cast<char>(byte));
    }
    const std::optional<double> parsed = scada::io::iio::parse_raw(text);
    if (!parsed.has_value()) {
        return 0;
    }
    const double value = parsed.value();
    require(std::isfinite(value) && std::trunc(value) == value);
    require(std::fabs(value) <= MAX_MAGNITUDE);
    require(value != 0.0 || !std::signbit(value));  // `-0` is 0
    // The text spells the value: an optional `-`, digits, an optional
    // newline; a leading zero is the converter's to write.
    std::size_t position = text.starts_with('-') ? 1U : 0U;
    double spelled = 0.0;
    for (; position < text.size() && text[position] != '\n'; ++position) {
        require(text[position] >= '0' && text[position] <= '9');
        spelled = spelled * DECIMAL + static_cast<double>(text[position] - '0');
    }
    require(position + 1 >= text.size());
    require((text.starts_with('-') ? -spelled : spelled) == value);
    return 0;
}
