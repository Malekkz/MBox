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
        pid_t id = 0;
        const auto [end, parsed] =
            std::from_chars(name.data(), name.data() + name.size(), id);
        if (parsed == std::errc{} && end == name.data() + name.size()) {
            ids.push_back(id);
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
