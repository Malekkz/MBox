// Test support: the scheduling policy of threads (see scheduling.h).

#include "scada/test/scheduling.h"

#include <pthread.h>
#include <sched.h>
#include <sys/types.h>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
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

UnderPolicy::UnderPolicy(int policy) noexcept {
    const sched_param none{};
    set_ = ::pthread_setschedparam(::pthread_self(), policy, &none) == 0 &&
           ::sched_getscheduler(0) == policy;
}

UnderPolicy::~UnderPolicy() {
    const sched_param none{};
    // Back to SCHED_OTHER: allowed from any policy but SCHED_IDLE, which
    // this is not used for.
    (void)::pthread_setschedparam(::pthread_self(), SCHED_OTHER, &none);
}

std::vector<std::string> threads_off_the_normal_scheduler(
    pid_t pid, std::string_view realtime_name) {
    const std::filesystem::path tasks =
        std::filesystem::path("/proc") / std::to_string(pid) / "task";
    std::vector<std::string> off;
    std::error_code error;
    bool any = false;
    for (const auto& entry :
         std::filesystem::directory_iterator(tasks, error)) {
        const std::string number = entry.path().filename().string();
        pid_t tid = 0;
        const char* const last = std::to_address(number.cend());
        const auto [end, parsed] =
            std::from_chars(std::to_address(number.cbegin()), last, tid);
        if (parsed != std::errc{} || end != last) {
            continue;
        }
        any = true;
        // A thread that ended since the listing has no policy: not counted.
        const int policy = ::sched_getscheduler(tid);
        if (policy < 0 || policy == SCHED_OTHER) {
            continue;
        }
        std::string name;
        std::ifstream comm(entry.path() / "comm");
        std::getline(comm, name);
        if (policy == SCHED_FIFO && !realtime_name.empty() &&
            name == realtime_name) {
            continue;
        }
        std::string line = number;
        line.append(" ").append(name).append(" policy ");
        line.append(std::to_string(policy));
        off.push_back(std::move(line));
    }
    if (error || !any) {
        std::string line = "cannot read ";
        line.append(tasks.string());
        return {std::move(line)};
    }
    return off;
}

}  // namespace scada::test
