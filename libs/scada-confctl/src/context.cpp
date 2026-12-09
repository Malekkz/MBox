#include "scada/confctl/context.h"

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/conf/check_run.h"
#include "scada/conf/validation_child.h"
#include "scada/confchild/check_user.h"
#include "scada/confchild/child.h"
#include "scada/confctl/caller.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/lock.h"
#include "scada/confstore/records.h"

#include <fcntl.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confctl {

// A release build never lets a caller that is not root run the children as
// itself (D-203): the commands refuse such a caller first (C-1).
static_assert(!ALLOW_TEST_BUILD,
              "the config commands run the children only as root");

namespace {

// The user `scada-tagd` runs as (13.5: it owns its refusal record).
constexpr std::string_view TAGD_USER = "scada-tagd";

// The install tree's paths at run time (reference 4.4), from the CMake
// install destinations with a leading `/`.
constexpr const char* LIBEXEC_DIR = SCADA_CONFCTL_LIBEXEC_DIR;
constexpr const char* BIN_DIR = SCADA_CONFCTL_BIN_DIR;
constexpr const char* INITIAL_TREE_DIR = SCADA_CONFCTL_INITIAL_TREE_DIR;

std::int64_t wall_clock_ms() {
    timespec now{};
    ::clock_gettime(CLOCK_REALTIME, &now);
    constexpr std::int64_t MS_PER_S = 1000;
    constexpr std::int64_t NS_PER_MS = 1'000'000;
    return static_cast<std::int64_t>(now.tv_sec) * MS_PER_S +
           now.tv_nsec / NS_PER_MS;
}

Result<gid_t> group_of(const confchild::UserDirectory& directory,
                       std::string_view name) {
    const Result<std::optional<gid_t>> found = directory.group(name);
    if (!found.ok()) {
        return found.status();
    }
    const std::optional<gid_t>& gid = found.value();
    if (!gid.has_value()) {
        return Status(StatusCode::FAILED_PRECONDITION,
                      "a group of the store does not exist (scada or "
                      "scada-check)");
    }
    return *gid;
}

// The name of `uid` in the user database (getpwuid_r), never from the
// environment (C-1).
Result<std::string> user_name(uid_t uid) {
    constexpr std::size_t BUFFER_BYTES = std::size_t{16} * 1024;
    std::vector<char> buffer(BUFFER_BYTES);
    passwd entry{};
    passwd* found = nullptr;
    const int error =
        ::getpwuid_r(uid, &entry, buffer.data(), buffer.size(), &found);
    if (error != 0 || found == nullptr || found->pw_name == nullptr) {
        return Status(StatusCode::NOT_FOUND,
                      "the caller's user name cannot be looked up");
    }
    return std::string(found->pw_name);
}

}  // namespace

Status UnitContext::load() {
    context_.credentials = process_credentials();
    if (const Status status = require_root(context_.credentials);
        !status.ok()) {
        return status;
    }
    const Result<gid_t> scada = group_of(directory_, confchild::SCADA_GROUP);
    if (!scada.ok()) {
        return scada.status();
    }
    const Result<gid_t> check = group_of(directory_, confchild::CHECK_USER);
    if (!check.ok()) {
        return check.status();
    }
    context_.store_root = std::string(confstore::DEFAULT_STORE_ROOT);
    context_.validation_executable =
        std::filesystem::path(LIBEXEC_DIR) / "scada-conf";
    context_.driver_dir = BIN_DIR;
    context_.initial_tree = INITIAL_TREE_DIR;
    context_.host_lock = std::string(confchild::HOST_LOCK_FILE);
    context_.store_lock_wait = confstore::DEFAULT_LOCK_WAIT;
    context_.host_lock_wait = confchild::DEFAULT_LOCK_WAIT;
    context_.owner = confcommit::StoreOwner{.uid = 0, .gid = scada.value()};
    context_.staging_group = check.value();
    context_.users = &users_;
    context_.check_users = &directory_;
    context_.temporary_parent = std::filesystem::path(conf::PRIVATE_PARENT);
    context_.allow_test_build = ALLOW_TEST_BUILD;
    context_.now_ms = wall_clock_ms;
    const Result<std::optional<std::uint32_t>> tagd =
        users_.uid_of(std::string(TAGD_USER));
    if (!tagd.ok()) {
        return tagd.status();
    }
    const std::optional<std::uint32_t> tagd_uid = tagd.value();
    if (!tagd_uid.has_value()) {
        return {StatusCode::NOT_FOUND, "the user scada-tagd does not exist"};
    }
    const Result<std::string> author = user_name(context_.credentials.real_uid);
    if (!author.ok()) {
        return author.status();
    }
    context_.author_name = author.value();
    context_.reports = &reports_;
    context_.refused.tagd_uid = *tagd_uid;
    return {};
}

Setups setups(const Context& context, const confchild::HostLock& held) {
    Setups out;
    out.child.executable = context.validation_executable;
    out.child.staging = context.store_root / confstore::STAGING_DIR;
    out.child.users = context.users;
    out.child.held_lock = &held;
    out.child.check_users = context.check_users;
    out.child.scan_limits = context.scan_limits;
    out.checks.executables = context.driver_dir;
    out.checks.check_dir = context.store_root / confstore::CHECK_DIR;
    out.checks.users = context.check_users;
    out.checks.host_lock = context.host_lock;
    out.checks.held_lock = &held;
    // The one assignment of each (D-203).
    out.child.allow_test_build = context.allow_test_build;
    out.checks.allow_test_build = context.allow_test_build;
    return out;
}

std::optional<std::string> build_at(const std::filesystem::path& path) {
    constexpr int FLAGS =
        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd file(::open(path.c_str(), FLAGS));
    if (!file.valid()) {
        return std::nullopt;
    }
    Result<std::string> build = conf::executable_build(file.get());
    if (!build.ok()) {
        return std::nullopt;
    }
    return std::move(build).value();
}

std::optional<confstore::ValidatorIdentity> identity_at(
    const std::filesystem::path& path) {
    constexpr int FLAGS =
        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd file(::open(path.c_str(), FLAGS));
    struct stat info {};
    if (!file.valid() || ::fstat(file.get(), &info) != 0 ||
        !S_ISREG(info.st_mode) || info.st_mtim.tv_sec < 0 || info.st_size < 0) {
        return std::nullopt;
    }
    constexpr std::uint64_t NS_PER_S = 1'000'000'000;
    return confstore::ValidatorIdentity{
        .device = static_cast<std::uint64_t>(info.st_dev),
        .inode = static_cast<std::uint64_t>(info.st_ino),
        .size = static_cast<std::uint64_t>(info.st_size),
        .mtime_ns =
            (static_cast<std::uint64_t>(info.st_mtim.tv_sec) * NS_PER_S) +
            static_cast<std::uint64_t>(info.st_mtim.tv_nsec)};
}

}  // namespace scada::confctl
