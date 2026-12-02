#ifndef SCADA_CONFCTL_PROMPT_H
#define SCADA_CONFCTL_PROMPT_H

// Where `scadactl config commit` asks the operator (the review of slice
// 102d, Q3; configuration schemas 12.4 step 4): the confirmation and the
// comment. A prompt is shown only when standard input and standard output
// are both terminals; an answer is one short line, read within a bound.
// Decision D-210.

#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace scada::confctl {

// The longest answer read; a longer line is no answer. A comment is
// bounded by the records (confstore) as well.
inline constexpr std::size_t MAX_ANSWER_BYTES = 1024;
// How long a prompt waits for its answer (Q3: 5 min).
inline constexpr std::chrono::milliseconds PROMPT_WAIT{300'000};

class Prompter {
public:
    Prompter() = default;
    virtual ~Prompter() = default;
    Prompter(const Prompter&) = delete;
    Prompter& operator=(const Prompter&) = delete;
    Prompter(Prompter&&) = delete;
    Prompter& operator=(Prompter&&) = delete;

    // Standard input and standard output are both terminals.
    [[nodiscard]] virtual bool interactive() = 0;
    // Writes `question` and reads one line within `limit`: the line
    // without its line feed. Nothing at the end of the input, past the
    // limit, for a line over MAX_ANSWER_BYTES, for a byte that is not
    // printable text, or when a SIGINT, SIGTERM or SIGHUP comes.
    [[nodiscard]] virtual std::optional<std::string> ask(
        std::string_view question, std::chrono::milliseconds limit) = 0;
};

// The process's terminal: descriptors 0 and 1, read with poll(2) so that
// the bound holds and a signal ends the wait.
[[nodiscard]] Prompter& terminal_prompter() noexcept;

// The confirmation's answer: only `y` and `yes` agree (Q3).
[[nodiscard]] bool agrees(std::string_view answer) noexcept;

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_PROMPT_H
