// scada-tag-control-stand-in: a process `control` that a test starts and
// kills in the place of scada-control (driver interface contract 8.13.2,
// conformance test 37; #107). Test code; not installed.
//
// Usage: scada-tag-control-stand-in <base dir> <tagd uid>
//
// It attaches as `control`, writes its heartbeat every 50 ms and prints
// "up" once it has. It writes no tag and never ends by itself.
// Exit code 1: it cannot attach; 2: wrong arguments.

#include "scada/tag/scada_tag.h"

#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string_view>
#include <system_error>
#include <thread>

int main(int argc, char** argv) {
    const std::span<char* const> args(argv, static_cast<std::size_t>(argc));
    if (args.size() != 3) {
        std::cerr << "usage: scada-tag-control-stand-in <base dir> <uid>\n";
        return 2;
    }
    const std::string_view text(args[2]);
    std::int64_t uid = -1;
    if (std::from_chars(text.begin(), text.end(), uid).ec != std::errc()) {
        std::cerr << "scada-tag-control-stand-in: not a user id\n";
        return 2;
    }
    const scada_attach_opts options{
        .base_dir = args[1], .retain_dir = nullptr, .tagd_uid = uid};
    scada_ctx* context = nullptr;
    if (scada_tag_attach_opts("control", &options, &context) != SCADA_OK ||
        scada_tag_heartbeat(context) != SCADA_OK) {
        std::cerr << "scada-tag-control-stand-in: cannot attach\n";
        return EXIT_FAILURE;
    }
    std::cout
        << "up"
        << std::endl;  // NOLINT(performance-avoid-endl): the test waits for it
    constexpr std::chrono::milliseconds BEAT{50};
    for (;;) {
        std::this_thread::sleep_for(BEAT);
        (void)scada_tag_heartbeat(context);
    }
}
