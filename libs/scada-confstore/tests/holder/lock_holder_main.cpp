// Test helper: takes the store lock of the store given as its argument,
// says "held" on standard output, and waits to be killed. The lock test
// kills it with SIGKILL to show that a dead holder's lock is free at once
// (decision D-195). Not installed.

#include "scada/common/result.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/store.h"

#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <span>
#include <string>

int main(int argc, char** argv) {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    if (args.size() != 2) {
        return 2;
    }
    const scada::Result<scada::confstore::Store> store =
        scada::confstore::Store::open(std::string(args[1]));
    if (!store.ok()) {
        return 1;
    }
    const scada::Result<scada::confstore::StoreLock> lock =
        scada::confstore::StoreLock::acquire(store.value(),
                                             "lock holder of the test",
                                             std::chrono::milliseconds(0));
    if (!lock.ok()) {
        return 1;
    }
    if (std::fputs("held\n", stdout) < 0 || std::fflush(stdout) != 0) {
        return 1;
    }
    while (true) {
        static_cast<void>(::pause());
    }
}
