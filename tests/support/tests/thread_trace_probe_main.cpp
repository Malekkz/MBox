// The probe of the tracer's own test (thread_trace_test.cpp): threads that
// make system calls at the same time, each told by the descriptor it seeks
// on, which no process has. Two threads take the name `traced`, one after
// the other; the main thread and a thread named `other` do not. With
// `--killed` it ends itself by SIGKILL while they run. Exits 7. With `--waits`
// it only says `waiting` and waits to be killed.

#include <pthread.h>
#include <signal.h>  // NOLINT(modernize-deprecated-headers): SIGKILL is POSIX's, declared here
#include <unistd.h>

#include <barrier>
#include <cstddef>
#include <cstdio>
#include <iostream>
#include <span>
#include <string_view>
#include <thread>

namespace {

constexpr int SEEKS = 200;
constexpr int EXIT_PROBE = 7;
constexpr int BEFORE_THE_NAME_FD = -5000;
constexpr int FIRST_TRACED_FD = -5001;
constexpr int SECOND_TRACED_FD = -5002;
constexpr int OTHER_FD = -5003;
constexpr int MAIN_FD = -5004;
constexpr int AFTER_THE_NAME_FD = -5005;

void seek(int descriptor, int times) {
    for (int count = 0; count < times; ++count) {
        static_cast<void>(::lseek(descriptor, 0, SEEK_CUR));
    }
}

bool name_self(const char* name) {
    return ::pthread_setname_np(::pthread_self(), name) == 0;
}

}  // namespace

int main(int argc, char** argv) {
    const std::span<char*> words(argv, static_cast<std::size_t>(argc));
    const std::string_view mode = words.size() > 1 ? words[1] : "";
    if (mode == "--waits") {
        std::cout << "waiting\n" << std::flush;
        for (;;) {
            static_cast<void>(::pause());
        }
    }
    constexpr int TOGETHER = 3;
    std::barrier together(TOGETHER);
    std::thread first([&together] {
        seek(BEFORE_THE_NAME_FD, 1);
        static_cast<void>(name_self("traced"));
        together.arrive_and_wait();
        seek(FIRST_TRACED_FD, SEEKS);
        static_cast<void>(name_self("renamed"));
        seek(AFTER_THE_NAME_FD, 1);
    });
    std::thread other([&together] {
        static_cast<void>(name_self("other"));
        together.arrive_and_wait();
        seek(OTHER_FD, SEEKS);
    });
    together.arrive_and_wait();
    seek(MAIN_FD, SEEKS);
    if (mode == "--killed") {
        static_cast<void>(::kill(::getpid(), SIGKILL));
    }
    first.join();
    other.join();
    std::thread second([] {
        static_cast<void>(name_self("traced"));
        seek(SECOND_TRACED_FD, SEEKS);
    });
    second.join();
    return EXIT_PROBE;
}
