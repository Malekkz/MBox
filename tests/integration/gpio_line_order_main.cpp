// scada-gpio-line-order CHIP OFFSET ORDER: takes and gives up one line of a
// gpio-sim chip, in the order the product keeps or in one that it must never
// make. The negative control of the order assertions (#107 slice 107-g3d-2,
// D-411): gpio_sim_order_test.cpp runs it under the tracer and the checker of
// the product's tests, which must report each wrong order. A test executable:
// never installed, and for a simulated chip only.
//
// CHIP is the character device. ORDER:
//   right          requests the line as an output that is off, writes its safe
//                  value, on, and gives it up; then does so again
//   no-safe-write  gives the line up as it is, off
//   request-first  requests the line again before it gives it up; then goes on
//                  as `right`
//   killed         kills itself by SIGKILL while it holds the line
// Exits 0 if the kernel answered as that order expects, else 1.

#include "scada/test/child_process.h"

#include <fcntl.h>
#include <linux/gpio.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): kill is POSIX's, declared here
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <span>
#include <string_view>
#include <system_error>

namespace {

using scada::test::UniqueFd;

constexpr std::uint64_t ONLY_LINE = 1;

// Requests line `offset` as an output that is off: the request, or an
// invalid descriptor with errno set.
UniqueFd request(const UniqueFd& chip, std::uint32_t offset) {
    gpio_v2_line_request wanted{};
    wanted.offsets[0] = offset;
    wanted.num_lines = 1;
    wanted.config.flags = GPIO_V2_LINE_FLAG_OUTPUT;
    constexpr std::string_view CONSUMER = "scada-line-order";
    std::copy(CONSUMER.begin(), CONSUMER.end(), std::begin(wanted.consumer));
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): ioctl is variadic
    if (::ioctl(chip.get(), GPIO_V2_GET_LINE_IOCTL, &wanted) != 0) {
        return UniqueFd{};
    }
    return UniqueFd(wanted.fd);
}

// Writes the line's safe value, on.
bool write_safe(const UniqueFd& line) {
    gpio_v2_line_values values{};
    values.mask = ONLY_LINE;
    values.bits = ONLY_LINE;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): ioctl is variadic
    return ::ioctl(line.get(), GPIO_V2_LINE_SET_VALUES_IOCTL, &values) == 0;
}

bool right_once(const UniqueFd& chip, std::uint32_t offset) {
    const UniqueFd line = request(chip, offset);
    return line.valid() && write_safe(line);
}

bool right(const UniqueFd& chip, std::uint32_t offset) {
    constexpr int TIMES = 2;
    for (int count = 0; count < TIMES; ++count) {
        if (!right_once(chip, offset)) {
            return false;
        }
    }
    return true;
}

bool request_first(const UniqueFd& chip, std::uint32_t offset) {
    {
        const UniqueFd line = request(chip, offset);
        if (!line.valid()) {
            return false;
        }
        const UniqueFd second = request(chip, offset);
        if (second.valid() || errno != EBUSY || !write_safe(line)) {
            return false;
        }
    }
    return right_once(chip, offset);
}

bool run(const UniqueFd& chip, std::uint32_t offset, std::string_view order) {
    if (order == "right") {
        return right(chip, offset);
    }
    if (order == "no-safe-write") {
        return request(chip, offset).valid();
    }
    if (order == "request-first") {
        return request_first(chip, offset);
    }
    if (order == "killed") {
        const UniqueFd line = request(chip, offset);
        return line.valid() && ::kill(::getpid(), SIGKILL) == 0;
    }
    std::cerr << "scada-gpio-line-order: no such order\n";
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    constexpr std::size_t WORDS = 4;
    const std::span<char*> words(argv, static_cast<std::size_t>(argc));
    if (words.size() != WORDS) {
        std::cerr << "usage: scada-gpio-line-order CHIP OFFSET ORDER\n";
        return 1;
    }
    const std::string_view text(words[2]);
    std::uint32_t offset = 0;
    const auto read =
        std::from_chars(text.data(), text.data() + text.size(), offset);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): open is variadic
    const UniqueFd chip(::open(words[1], O_RDONLY | O_CLOEXEC));
    if (read.ec != std::errc{} || read.ptr != text.data() + text.size() ||
        !chip.valid()) {
        std::cerr << "scada-gpio-line-order: no such chip or line\n";
        return 1;
    }
    return run(chip, offset, words[3]) ? 0 : 1;
}
