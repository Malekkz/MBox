#include "scada/confctl/prompt.h"

#include <poll.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace scada::confctl {

namespace {

// The first byte that is not a control byte, and DEL.
constexpr unsigned char FIRST_PRINTABLE = 0x20U;
constexpr unsigned char DELETE = 0x7FU;

bool write_all(int file, std::string_view text) noexcept {
    while (!text.empty()) {
        const ssize_t wrote = ::write(file, text.data(), text.size());
        if (wrote < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        text.remove_prefix(static_cast<std::size_t>(wrote));
    }
    return true;
}

class TerminalPrompter final : public Prompter {
public:
    bool interactive() override {
        return ::isatty(STDIN_FILENO) == 1 && ::isatty(STDOUT_FILENO) == 1;
    }

    std::optional<std::string> ask(std::string_view question,
                                   std::chrono::milliseconds limit) override {
        if (!write_all(STDOUT_FILENO, question)) {
            return std::nullopt;
        }
        const auto end = std::chrono::steady_clock::now() + limit;
        std::string line;
        while (true) {
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    end - std::chrono::steady_clock::now());
            if (left.count() <= 0) {
                return std::nullopt;
            }
            pollfd wanted{.fd = STDIN_FILENO, .events = POLLIN, .revents = 0};
            // A signal ends the wait (EINTR): the guard's handlers are
            // installed without SA_RESTART.
            const int ready =
                ::poll(&wanted, 1, static_cast<int>(left.count()));
            if (ready <= 0) {
                return std::nullopt;
            }
            char byte = 0;
            const ssize_t got = ::read(STDIN_FILENO, &byte, 1);
            if (got <= 0) {
                return std::nullopt;
            }
            if (byte == '\n') {
                return line;
            }
            const auto value = static_cast<unsigned char>(byte);
            if (line.size() == MAX_ANSWER_BYTES || value < FIRST_PRINTABLE ||
                value == DELETE) {
                return std::nullopt;
            }
            line.push_back(byte);
        }
    }
};

}  // namespace

Prompter& terminal_prompter() noexcept {
    static TerminalPrompter prompter;
    return prompter;
}

bool agrees(std::string_view answer) noexcept {
    return answer == "y" || answer == "yes";
}

}  // namespace scada::confctl
