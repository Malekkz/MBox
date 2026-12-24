// Test support: the scheduling policy of threads (see scheduling.h).

#include "scada/test/scheduling.h"

#include <pthread.h>
#include <sched.h>
#include <sys/types.h>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace scada::test {

bool run_under(int policy, const std::function<void()>& work) {
    bool set = false;
    std::thread creator([&] {
        const sched_param none{};
        set = ::pthread_setschedparam(::pthread_self(), policy, &none) == 0 &&
              ::sched_getscheduler(0) == policy;
        if (set) {
            work();
        }
    });
    creator.join();
    return set;
}

bool fifo_allowed(int priority) {
    bool allowed = false;
    std::thread probe([&] {
        sched_param param{};
        param.sched_priority = priority;
        allowed =
            ::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &param) == 0;
    });
    probe.join();
    return allowed;
}

std::vector<pid_t> thread_ids() {
    std::vector<pid_t> ids;
    std::error_code error;
    for (const auto& entry :
         std::filesystem::directory_iterator("/proc/self/task", error)) {
        const std::string name = entry.path().filename().string();
        pid_t tid = 0;
        const char* const last = std::to_address(name.cend());
        const auto [end, parsed] =
            std::from_chars(std::to_address(name.cbegin()), last, tid);
        if (parsed == std::errc{} && end == last) {
            ids.push_back(tid);
        }
    }
    if (error) {
        return {};
    }
    std::ranges::sort(ids);
    return ids;
}

pid_t new_thread_id(const std::vector<pid_t>& before,
                    const std::vector<pid_t>& after) {
    std::vector<pid_t> added;
    std::ranges::set_difference(after, before, std::back_inserter(added));
    return added.size() == 1 ? added.front() : -1;
}

}  // namespace scada::test
