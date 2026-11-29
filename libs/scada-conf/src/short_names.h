#ifndef SCADA_CONF_SRC_SHORT_NAMES_H
#define SCADA_CONF_SRC_SHORT_NAMES_H

// The short names of channels and tasks in owner and queue names
// (configuration schemas contract 12.3): S(kind, name, n), C() and T().

#include <cstddef>
#include <string>
#include <string_view>

namespace scada::conf {

// The bytes C() and T() keep (12.3).
inline constexpr std::size_t CHANNEL_SHORT_BYTES = 15;
inline constexpr std::size_t TASK_SHORT_BYTES = 12;

// The bytes of "-" and 8 hexadecimal digits that end a shortened name.
inline constexpr std::size_t SHORT_SUFFIX_BYTES = 9;

// S(kind, name, n): `name` if it has at most `n` bytes, otherwise its first
// n - 9 bytes, "-" and the first 8 hexadecimal digits, in lower case, of
// SHA-256(kind + ":" + name). `n` is more than 9. Depends on `kind` and
// `name` only.
[[nodiscard]] std::string short_name(std::string_view kind,
                                     std::string_view name, std::size_t n);

// C(channel) = S("channel", channel, 15).
[[nodiscard]] std::string channel_short_name(std::string_view channel);

// T(task) = S("task", task, 12).
[[nodiscard]] std::string task_short_name(std::string_view task);

}  // namespace scada::conf

#endif  // SCADA_CONF_SRC_SHORT_NAMES_H
