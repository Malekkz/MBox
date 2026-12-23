// Who may post a request to a driver (107-c2a, D-335; tag database contract
// 3.1, 9.3; driver interface contract 2.4), with real users. "No audit, no
// action" is the requester's part: it posts the event record before the
// request, and a driver cannot check that it did. So a driver may act only
// on what a requester posted, and the queue file's owner and mode see to
// it. Every service has a user of its own in group `scada`
// (deploy/sysusers.d/scada-processes.conf); here:
// - `cmd` attaches and makes `cmd.io.cmd`, owned by its user, mode 0640;
// - `io`, the consumer, and `hist`, another service of the group, can read
//   the file, and cannot open it for writing, remove it or replace it;
// - `hist` can neither attach as `cmd` nor post to the queue as itself;
// - a queue file that `hist` makes before `cmd` attaches is no queue to
//   `io`: it takes no request from it.
// It must run as root to become other users (`sudo ctest --preset root`).

#include "run_as.h"

#include "scada/common/result.h"
#include "scada/tag/generation_host.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/tag_set.h"

#include <gtest/gtest.h>

#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace {

using scada::test::become;
using scada::test::CHILD_NO_USER;
using scada::test::run_as;

// The users of the test. None needs to exist in the user database.
constexpr uid_t TAGD_UID = 65534;
constexpr gid_t DB_GID = 65534;
constexpr uid_t CMD_UID = 65531;
constexpr uid_t IO_UID = 65530;
constexpr uid_t HIST_UID = 65529;

constexpr mode_t BASE_DIR_MODE = 02750;
constexpr mode_t TRAVERSABLE = 0755;
constexpr mode_t QUEUE_MODE = 0640;
constexpr mode_t PERMISSION_BITS = 07777;
constexpr int PERIOD_MS = 100;
constexpr int WAIT_MS = 30'000;
constexpr std::int64_t NS_PER_S = 1'000'000'000;
constexpr std::int64_t NS_PER_MS = 1'000'000;

// Exit codes of the children; the others are SCADA_E_* or errno values.
constexpr int CHILD_OK = 0;
constexpr int CHILD_FAILED = 101;
constexpr int CHILD_TOOK_A_REQUEST = 102;
constexpr int CHILD_TOOK_NONE = 103;

std::int64_t now_ns() {
    timespec now{};
    (void)::clock_gettime(CLOCK_MONOTONIC, &now);
    return (std::int64_t{now.tv_sec} * NS_PER_S) + now.tv_nsec;
}

scada_attach_opts options_for(const std::string& base) {
    return {.base_dir = base.c_str(),
            .retain_dir = nullptr,
            .tagd_uid = std::int64_t{TAGD_UID}};
}

scada::tag::TagSet tag_set() {
    scada::tag::TagSet set;
    set.processes = {{.name = "tagd", .uid = TAGD_UID},
                     {.name = "cmd", .uid = CMD_UID},
                     {.name = "io", .uid = IO_UID},
                     {.name = "hist", .uid = HIST_UID}};
    set.queues = {
        {.name = "cmd.io.cmd", .producer = "cmd", .consumer = "io"},
        {.name = "result.io.cmd", .producer = "io", .consumer = "cmd"}};
    return set;
}

// A child process with a user of its own: `body` runs there after its
// `ready` call told the test so, and ends once `stopped` says so.
class Child {
public:
    using Ready = std::function<void()>;
    using Stopped = std::function<bool()>;
    using Body = std::function<int(const Ready&, const Stopped&)>;

    Child(uid_t uid, const Body& body) {
        if (::pipe(ready_.data()) != 0 || ::pipe(stop_.data()) != 0) {
            return;
        }
        pid_ = ::fork();
        if (pid_ == 0) {
            const Ready ready = [this] {
                if (::write(ready_[1], "r", 1) != 1) {
                    ::_exit(CHILD_FAILED);
                }
            };
            // Waits one period at most.
            const Stopped stopped = [this] {
                pollfd wait{.fd = stop_[0], .events = POLLIN, .revents = 0};
                return ::poll(&wait, 1, PERIOD_MS) != 0;
            };
            ::_exit(become(uid, DB_GID, {DB_GID}) ? body(ready, stopped)
                                                  : CHILD_NO_USER);
        }
        // Closed here, so that a child that ends early is seen: the read
        // gives 0, not a byte. `stop_` keeps both ends, so that telling a
        // child that ended already raises no SIGPIPE.
        close_end(ready_[1]);
    }
    ~Child() {
        if (pid_ > 0) {
            EXPECT_EQ(finish(), CHILD_OK);
        }
        for (std::array<int, 2>* const ends : {&ready_, &stop_}) {
            for (int& descriptor : *ends) {
                close_end(descriptor);
            }
        }
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    Child(Child&&) = delete;
    Child& operator=(Child&&) = delete;

    [[nodiscard]] bool is_ready() const {
        pollfd wait{.fd = ready_[0], .events = POLLIN, .revents = 0};
        char byte = 0;
        return pid_ > 0 && ::poll(&wait, 1, WAIT_MS) == 1 &&
               ::read(ready_[0], &byte, 1) == 1;
    }

    // Tells the child to stop; its exit code, or -1.
    int finish() {
        int status = 0;
        const pid_t child = std::exchange(pid_, -1);
        if (::write(stop_[1], "s", 1) != 1 ||
            ::waitpid(child, &status, 0) != child || !WIFEXITED(status)) {
            return -1;
        }
        return WEXITSTATUS(status);
    }

private:
    static void close_end(int& descriptor) {
        if (descriptor >= 0) {
            (void)::close(descriptor);
            descriptor = -1;
        }
    }
    pid_t pid_ = -1;
    std::array<int, 2> ready_{-1, -1};
    std::array<int, 2> stop_{-1, -1};
};

// scada-tagd's part: makes the generation and keeps it alive.
int host(const std::string& base, const Child::Ready& ready,
         const Child::Stopped& stopped) {
    std::string detail;
    scada::Result<scada::tag::GenerationHost> made =
        scada::tag::GenerationHost::start(
            tag_set(),
            {.base_dir = base,
             .tagd_uid = TAGD_UID,
             .retain_dir = {},
             .retain_interval_ms = scada::tag::DEFAULT_RETAIN_INTERVAL_MS},
            detail);
    if (!made.ok()) {
        return CHILD_FAILED;
    }
    ready();
    while (!stopped()) {
        made.value().heartbeat(now_ns());
    }
    return CHILD_OK;
}

// Posts one request to `io`, once it is seen attached; false within the
// limit.
bool posts_one(scada_ctx* ctx) {
    scada_queue* requests = nullptr;
    if (scada_queue_open(ctx, "cmd.io.cmd", &requests) != SCADA_OK) {
        return false;
    }
    scada_write_request request{};
    request.operation = SCADA_OP_DIRECT;
    request.source = SCADA_SOURCE_OPERATOR;
    request.value_type = SCADA_TYPE_BOOL;
    request.user_id = 1;
    const std::int64_t until = now_ns() + (std::int64_t{WAIT_MS} * NS_PER_MS);
    request.expiry_mono_ns = until;
    int code = SCADA_E_PEER_DOWN;
    while (code == SCADA_E_PEER_DOWN && now_ns() < until) {
        (void)scada_tag_heartbeat(ctx);
        (void)scada_tag_notify(ctx);  // looks for `io`'s region again
        code = scada_queue_post(requests, &request, sizeof(request));
    }
    return code == SCADA_OK;
}

// `cmd`, the requester: attached, which makes its queue files; with
// `posting`, one request posted too.
int attached_as_cmd(const std::string& base, bool posting,
                    const Child::Ready& ready, const Child::Stopped& stopped) {
    const scada_attach_opts options = options_for(base);
    scada_ctx* ctx = nullptr;
    if (scada_tag_attach_opts("cmd", &options, &ctx) != SCADA_OK ||
        (posting && !posts_one(ctx))) {
        return CHILD_FAILED;
    }
    ready();
    while (!stopped()) {
        (void)scada_tag_heartbeat(ctx);
    }
    scada_tag_detach(ctx);
    return CHILD_OK;
}

// `io`, the driver: attached; once stopped, it looks for a request, and its
// exit code says whether it took one.
int takes_as_io(const std::string& base, const Child::Ready& ready,
                const Child::Stopped& stopped) {
    const scada_attach_opts options = options_for(base);
    scada_ctx* ctx = nullptr;
    if (scada_tag_attach_opts("io", &options, &ctx) != SCADA_OK) {
        return CHILD_FAILED;
    }
    ready();
    while (!stopped()) {
        (void)scada_tag_heartbeat(ctx);
    }
    scada_queue* requests = nullptr;
    if (scada_queue_open(ctx, "cmd.io.cmd", &requests) != SCADA_OK) {
        return CHILD_FAILED;
    }
    scada_write_request request{};
    const int code = scada_queue_next(requests, &request, sizeof(request), 0);
    return code == SCADA_OK ? CHILD_TOOK_A_REQUEST : CHILD_TOOK_NONE;
}

// `open` of `path` with `flags`: 0, or its errno. A file it creates is its
// user's alone.
int opens(const std::string& path, int flags) {
    constexpr mode_t MODE = S_IRUSR | S_IWUSR;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const int descriptor = ::open(path.c_str(), flags | O_CLOEXEC, MODE);
    if (descriptor < 0) {
        return errno;
    }
    (void)::close(descriptor);
    return CHILD_OK;
}

class RequestQueueUsers : public ::testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(::geteuid(), 0U)
            << "this test becomes other users and must run as root: "
               "sudo ctest --preset root";
        make_directories();
        ASSERT_FALSE(HasFatalFailure());
        tagd_ = std::make_unique<Child>(
            TAGD_UID,
            [this](const Child::Ready& ready, const Child::Stopped& stopped) {
                return host(base_, ready, stopped);
            });
        ASSERT_TRUE(tagd_->is_ready()) << "the database did not start";
    }

    // The database's base directory, as scada-tagd's (3.1).
    void make_directories() {
        std::string pattern = (std::filesystem::temp_directory_path() /
                               "scada-queue-users-XXXXXX")
                                  .string();
        ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
        root_ = pattern;
        ASSERT_EQ(::chmod(root_.c_str(), TRAVERSABLE), 0);
        base_ = (root_ / "base").string();
        ASSERT_EQ(::mkdir(base_.c_str(), TRAVERSABLE), 0);
        ASSERT_EQ(::chown(base_.c_str(), TAGD_UID, DB_GID), 0);
        ASSERT_EQ(::chmod(base_.c_str(), BASE_DIR_MODE), 0);
    }

    void TearDown() override {
        cmd_.reset();
        tagd_.reset();
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }

    void attach_cmd(bool posting = false) {
        cmd_ = std::make_unique<Child>(
            CMD_UID, [this, posting](const Child::Ready& ready,
                                     const Child::Stopped& stopped) {
                return attached_as_cmd(base_, posting, ready, stopped);
            });
        ASSERT_TRUE(cmd_->is_ready()) << "cmd did not attach";
    }

    // The exit code of `body` run as `uid` in the group.
    template <typename Body>
    static std::optional<int> as(uid_t uid, Body body) {
        return run_as(uid, DB_GID, {DB_GID}, std::move(body));
    }

    // What `open` of the queue file with `flags` as `uid` gives.
    [[nodiscard]] std::optional<int> opens_as(uid_t uid, int flags) const {
        return as(uid, [path = queue(), flags] { return opens(path, flags); });
    }

    // `uid` can open the queue file for reading, and in no way for writing.
    [[nodiscard]] ::testing::AssertionResult only_reads(uid_t uid) const {
        const std::optional<int> read = opens_as(uid, O_RDONLY);
        const std::optional<int> write = opens_as(uid, O_WRONLY);
        const std::optional<int> both = opens_as(uid, O_RDWR);
        if (read == CHILD_OK && write == EACCES && both == EACCES) {
            return ::testing::AssertionSuccess();
        }
        return ::testing::AssertionFailure()
               << "user " << uid << ": O_RDONLY " << read.value_or(-1)
               << ", O_WRONLY " << write.value_or(-1) << ", O_RDWR "
               << both.value_or(-1);
    }

    [[nodiscard]] const std::string& base() const { return base_; }
    [[nodiscard]] std::string queue() const {
        return base_ + "/current/cmd.io.cmd";
    }

private:
    std::filesystem::path root_;
    std::string base_;
    std::unique_ptr<Child> tagd_;
    std::unique_ptr<Child> cmd_;
};

TEST_F(RequestQueueUsers, TheQueueFileIsItsProducers) {
    attach_cmd();
    ASSERT_FALSE(HasFatalFailure());
    struct stat found {};
    ASSERT_EQ(::stat(queue().c_str(), &found), 0);
    EXPECT_EQ(found.st_uid, CMD_UID);
    EXPECT_EQ(found.st_gid, DB_GID);
    EXPECT_EQ(found.st_mode & PERMISSION_BITS, QUEUE_MODE);
}

TEST_F(RequestQueueUsers, OnlyTheProducersUserCanWriteTheQueueFile) {
    attach_cmd();
    ASSERT_FALSE(HasFatalFailure());
    for (const uid_t other : {IO_UID, HIST_UID, TAGD_UID}) {
        EXPECT_TRUE(only_reads(other));
    }
    // The producer itself can: what refuses the others is the user.
    EXPECT_EQ(opens_as(CMD_UID, O_RDWR), CHILD_OK);
}

TEST_F(RequestQueueUsers, AnotherServiceCannotReplaceTheQueueFile) {
    attach_cmd();
    ASSERT_FALSE(HasFatalFailure());
    // Sticky directory (3.1): only the file's owner and scada-tagd.
    EXPECT_EQ(as(HIST_UID,
                 [path = queue()] {
                     return ::unlink(path.c_str()) == 0 ? CHILD_OK : errno;
                 }),
              EPERM);
    EXPECT_EQ(as(HIST_UID,
                 [path = queue()] {
                     const std::string own = path + ".own";
                     if (opens(own, O_CREAT | O_EXCL | O_RDWR) != CHILD_OK) {
                         return CHILD_FAILED;
                     }
                     return ::rename(own.c_str(), path.c_str()) == 0 ? CHILD_OK
                                                                     : errno;
                 }),
              EPERM);
}

TEST_F(RequestQueueUsers, AnotherServiceCannotPostThroughTheLibrary) {
    attach_cmd();
    ASSERT_FALSE(HasFatalFailure());
    EXPECT_EQ(as(HIST_UID,
                 [base = base()] {
                     const scada_attach_opts options = options_for(base);
                     scada_ctx* ctx = nullptr;
                     return scada_tag_attach_opts("cmd", &options, &ctx);
                 }),
              SCADA_E_PERMISSION);
    // As itself it is neither producer nor consumer of the queue.
    EXPECT_NE(
        as(HIST_UID,
           [base = base()] {
               const scada_attach_opts options = options_for(base);
               scada_ctx* ctx = nullptr;
               if (scada_tag_attach_opts("hist", &options, &ctx) != SCADA_OK) {
                   return CHILD_FAILED;
               }
               scada_queue* requests = nullptr;
               const int code = scada_queue_open(ctx, "cmd.io.cmd", &requests);
               return code == SCADA_OK ? CHILD_OK : code;
           }),
        CHILD_OK);
}

// What `io` does with the queue file that holds one request, `owner` its
// user: the file is a whole copy, so that nothing but its owner differs.
class RequestQueueOwner : public RequestQueueUsers,
                          public ::testing::WithParamInterface<uid_t> {};

TEST_P(RequestQueueOwner, IoTakesARequestOnlyFromTheProducersFile) {
    const uid_t owner = GetParam();
    Child driver(IO_UID, [this](const Child::Ready& ready,
                                const Child::Stopped& stopped) {
        return takes_as_io(base(), ready, stopped);
    });
    ASSERT_TRUE(driver.is_ready());
    attach_cmd(true);
    ASSERT_FALSE(HasFatalFailure());
    // Root puts the copy in place, which `hist` itself could do only before
    // `cmd` attached (the sticky directory).
    const std::string copy = queue() + ".copy";
    ASSERT_TRUE(std::filesystem::copy_file(queue(), copy));
    ASSERT_EQ(::chown(copy.c_str(), owner, DB_GID), 0);
    ASSERT_EQ(::rename(copy.c_str(), queue().c_str()), 0);
    // 3.1: a file whose owner is not the producer's user is missing.
    EXPECT_EQ(driver.finish(),
              owner == CMD_UID ? CHILD_TOOK_A_REQUEST : CHILD_TOOK_NONE);
}

INSTANTIATE_TEST_SUITE_P(ProducerAndAnother, RequestQueueOwner,
                         ::testing::Values(CMD_UID, HIST_UID));

}  // namespace
