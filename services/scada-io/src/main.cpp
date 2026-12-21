// scada-io: the local I/O process (`io`; #107, D-305). The logic is in
// libscada-io (`run_process`) and libscada-driver; main only hands it the
// command line.

#include "scada/io/process.h"

#include <cstddef>
#include <span>

int main(int argc, char** argv) {
    return scada::io::run_process(
        std::span<const char* const>(argv, static_cast<std::size_t>(argc)));
}
