// scada-tagd-test-failing-wait: scada-tagd with a short period for the
// WARNING of a start's wait that keeps failing (decision D-321), for its
// integration tests. Everything else is the real service: the same
// arguments, the same log and the same stop. Test code; not installed.
//
// The first argument is the period in milliseconds, above 0; the rest are
// those of scada-tagd.

#include "scada/tagd/tagd.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

constexpr std::int64_t NANOSECONDS_PER_MILLISECOND = 1'000'000;
// Within what a test waits for.
constexpr std::int64_t MOST_MS = 60'000;

}  // namespace

int main(int argc, char* argv[]) {
    const std::span<char*> raw_args(
        argv, argc > 0 ? static_cast<std::size_t>(argc) : 0);
    if (raw_args.size() < 2) {
        std::cerr << "usage: scada-tagd-test-failing-wait <period ms> "
                     "<scada-tagd arguments>\n";
        return 2;
    }
    const std::string_view text = raw_args[1];
    std::int64_t period_ms = 0;
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), period_ms);
    if (error != std::errc() || end != text.data() + text.size() ||
        period_ms <= 0 || period_ms > MOST_MS) {
        std::cerr << "the period must be 1 to " << MOST_MS << " ms\n";
        return 2;
    }
    const std::span<char*> options = raw_args.subspan(2);
    const std::vector<std::string_view> args(options.begin(), options.end());
    scada::tagd::RunHooks hooks;
    hooks.failing_warning_period_ns = period_ms * NANOSECONDS_PER_MILLISECOND;
    // As in the real main (coding standard, section 7).
    hooks.exit_now = [](int status) { std::_Exit(status); };
    return scada::tagd::run(args, std::cout, std::cerr, hooks);
}
