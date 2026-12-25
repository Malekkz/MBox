// scada-io with its loads in a test's hands (#107, D-355): what a slow load
// and one short of locked memory do to the outputs at a generation change,
// run by scada-driver-scan-integration-test. A test executable: no install
// rule, in no install component.
//
// - SCADA_IO_HOLD_LOADS=PATH: a load that ended is not handed over while
//   the file PATH exists.
// - SCADA_IO_STARVE_LOADS=PATH: while the file PATH exists, every load but
//   the first after it appeared runs with no locked memory left: each new
//   mapping of the process is refused, as in a unit whose LimitMEMLOCK is
//   too small (D-312). The first one is the read at the generation change
//   itself; the second is the load for the new generation.

#include "scada/io/process.h"

#include <linux/capability.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

bool there(const std::string& path) {
    std::error_code error;
    return !path.empty() && std::filesystem::exists(path, error);
}

std::string from_environment(const char* name) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): read before any thread starts
    const char* const value = std::getenv(name);
    return value == nullptr ? std::string() : std::string(value);
}

// Drops CAP_IPC_LOCK from the effective set, so that the limit of locked
// memory holds even as root. Every thread made later inherits it.
bool drop_ipc_lock() {
    __user_cap_header_struct header{.version = _LINUX_CAPABILITY_VERSION_3,
                                    .pid = 0};
    std::array<__user_cap_data_struct, 2> data{};
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): syscall has no other form
    if (::syscall(SYS_capget, &header, data.data()) != 0) {
        return false;
    }
    constexpr unsigned BITS = 32;
    data.at(CAP_IPC_LOCK / BITS).effective &= ~(1U << (CAP_IPC_LOCK % BITS));
    return ::syscall(SYS_capset, &header, data.data()) == 0;
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
}

// No locked memory left, on the loader thread alone.
class Starve {
public:
    explicit Starve(std::string path) : path_(std::move(path)) {}

    // Before each load.
    void before_load() {
        if (!there(path_)) {
            end();
            return;
        }
        if (++loads_ > 1 && !starved_) {
            begin();
        }
    }

private:
    // Every later mapping is to be locked, and none more may be: a limit of
    // 0 refuses it. What is mapped stays as it is. The heap's free blocks
    // that a configuration's file would fit in are taken too, so that the
    // load needs a mapping.
    void begin() {
        if (::getrlimit(RLIMIT_MEMLOCK, &saved_) != 0 ||
            ::mlockall(MCL_FUTURE | MCL_ONFAULT) != 0) {
            std::cerr << "scada-io-held: cannot lock memory\n";
            return;
        }
        rlimit none = saved_;
        none.rlim_cur = 0;
        if (::setrlimit(RLIMIT_MEMLOCK, &none) != 0) {
            std::cerr << "scada-io-held: cannot lower the limit\n";
            return;
        }
        starved_ = true;
        for (std::size_t size = LARGEST; size >= SMALLEST; size /= 2) {
            for (;;) {
                std::unique_ptr<std::byte[]>
                    block(  // NOLINT(cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays): a block that may fail
                        new (std::nothrow) std::byte[size]);
                if (block == nullptr) {
                    break;
                }
                taken_.push_back(std::move(block));
            }
        }
        std::cerr << "scada-io-held: starved\n";
    }

    void end() {
        loads_ = 0;
        if (!starved_) {
            return;
        }
        starved_ = false;
        taken_.clear();
        if (::munlockall() != 0 || ::setrlimit(RLIMIT_MEMLOCK, &saved_) != 0) {
            std::cerr << "scada-io-held: cannot restore the limit\n";
        }
    }

    static constexpr std::size_t LARGEST = std::size_t{16} << 20U;
    static constexpr std::size_t SMALLEST = std::size_t{16} << 10U;

    std::string path_;
    int loads_ = 0;
    bool starved_ = false;
    rlimit saved_{};
    std::vector<std::unique_ptr<std::byte[]>>
        taken_;  // NOLINT(cppcoreguidelines-avoid-c-arrays,hicpp-avoid-c-arrays,modernize-avoid-c-arrays): as above
};

}  // namespace

int main(int argc, char** argv) {
    const std::string hold = from_environment("SCADA_IO_HOLD_LOADS");
    const std::string starve = from_environment("SCADA_IO_STARVE_LOADS");
    if (!starve.empty() && !drop_ipc_lock()) {
        std::cerr << "scada-io-held: cannot drop CAP_IPC_LOCK\n";
        return EXIT_FAILURE;
    }
    scada::io::TestHooks hooks;
    hooks.load_hold = [hold] {
        while (there(hold)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    const auto starver = std::make_shared<Starve>(starve);
    hooks.load_open_hold = [starver] { starver->before_load(); };
    return scada::io::run_process(
        std::span<const char* const>(argv, static_cast<std::size_t>(argc)),
        hooks);
}
