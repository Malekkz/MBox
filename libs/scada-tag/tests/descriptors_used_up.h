#ifndef SCADA_TAG_TESTS_DESCRIPTORS_USED_UP_H
#define SCADA_TAG_TESTS_DESCRIPTORS_USED_UP_H

// Makes `open` fail with EMFILE in this process for a while, so that a
// region of another process is refused (tag database 3.3; D-271).

#include "scada/common/fd.h"

#include <sys/resource.h>
#include <unistd.h>

#include <cerrno>
#include <utility>
#include <vector>

namespace scada::tag::testing {

// The lowered limit of descriptors: above what a test binary holds open
// at start, far below the usual limit.
inline constexpr rlim_t LOWERED_LIMIT = 64;

// While it lives, no descriptor can be opened: the soft limit is lowered
// and every descriptor below it taken (a duplicate of standard input).
class DescriptorsUsedUp {
public:
    DescriptorsUsedUp() {
        if (::getrlimit(RLIMIT_NOFILE, &previous_) != 0 ||
            previous_.rlim_cur <= LOWERED_LIMIT) {
            return;
        }
        rlimit lowered = previous_;
        lowered.rlim_cur = LOWERED_LIMIT;
        if (::setrlimit(RLIMIT_NOFILE, &lowered) != 0) {
            return;
        }
        lowered_ = true;
        for (;;) {
            scada::Fd taken(::dup(STDIN_FILENO));
            if (!taken.valid()) {
                used_up_ = errno == EMFILE;
                break;
            }
            taken_.push_back(std::move(taken));
        }
    }
    ~DescriptorsUsedUp() {
        taken_.clear();
        if (lowered_) {
            static_cast<void>(::setrlimit(RLIMIT_NOFILE, &previous_));
        }
    }
    DescriptorsUsedUp(const DescriptorsUsedUp&) = delete;
    DescriptorsUsedUp& operator=(const DescriptorsUsedUp&) = delete;
    DescriptorsUsedUp(DescriptorsUsedUp&&) = delete;
    DescriptorsUsedUp& operator=(DescriptorsUsedUp&&) = delete;

    // True if no descriptor can be opened now.
    [[nodiscard]] bool used_up() const noexcept { return used_up_; }

private:
    rlimit previous_{};
    bool lowered_ = false;
    bool used_up_ = false;
    std::vector<scada::Fd> taken_;
};

}  // namespace scada::tag::testing

#endif  // SCADA_TAG_TESTS_DESCRIPTORS_USED_UP_H
