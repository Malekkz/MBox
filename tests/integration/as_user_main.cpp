// scada-test-as-user: runs a command as another user, for the root tests
// that start real services as two users. Test code; not installed.
//
// Usage: scada-test-as-user [--idle] <uid> <gid> <command> [<argument>...]
//
// It sets its supplementary groups to <gid> alone, its group to <gid> and
// its user to <uid>, checks that it is that user and group in every id and,
// unless <uid> is root, that root cannot be taken back, and runs <command>
// from the PATH. The kernel clears the parent-death signal when the ids
// change, so the helper sets SIGKILL again after the change, and does not
// run the command if its parent has ended by then: a test process that is
// killed takes the command with it (decision D-48; PR 538's review). With
// --idle, once it is that user, it lowers its RLIMIT_NICE to 0 and puts
// itself under SCHED_IDLE, which it then may not leave: the command starts
// as a service started under SCHED_IDLE by an unprivileged user would
// (#544, D-349). Both steps need no privilege.
// Exit code 2: wrong arguments; 125: --idle could not be set up; 126: the
// user could not be taken, or the parent-death signal not set again, or the
// parent is gone; 127: the command could not be run.

#include <grp.h>
#include <sched.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <vector>

namespace {

// Becomes `uid` in group `gid` for good: the real, effective and saved ids
// are those, and a user other than root cannot take root back.
bool become(uid_t uid, gid_t gid) {
    if (::setgroups(1, &gid) != 0 || ::setgid(gid) != 0 || ::setuid(uid) != 0) {
        return false;
    }
    uid_t real = 0;
    uid_t effective = 0;
    uid_t saved = 0;
    gid_t real_group = 0;
    gid_t effective_group = 0;
    gid_t saved_group = 0;
    if (::getresuid(&real, &effective, &saved) != 0 ||
        ::getresgid(&real_group, &effective_group, &saved_group) != 0 ||
        real != uid || effective != uid || saved != uid || real_group != gid ||
        effective_group != gid || saved_group != gid) {
        return false;
    }
    return uid == 0 || ::setuid(0) != 0;
}

// Under SCHED_IDLE with no room in RLIMIT_NICE: leaving SCHED_IDLE needs
// the nice value within RLIMIT_NICE (or CAP_SYS_NICE, which a user other
// than root does not hold), so the kernel refuses it. The refusal is
// checked, so that the command surely runs where it may not leave.
bool idle_for_good() {
    const rlimit none{.rlim_cur = 0, .rlim_max = 0};
    const sched_param zero{};
    if (::setrlimit(RLIMIT_NICE, &none) != 0 ||
        ::sched_setscheduler(0, SCHED_IDLE, &zero) != 0) {
        return false;
    }
    return ::sched_setscheduler(0, SCHED_OTHER, &zero) != 0 && errno == EPERM &&
           ::sched_getscheduler(0) == SCHED_IDLE;
}

constexpr int EXIT_USAGE = 2;
constexpr int EXIT_NO_IDLE = 125;
constexpr int EXIT_NO_USER = 126;
constexpr int EXIT_NO_COMMAND = 127;
constexpr std::size_t ID_ARGUMENTS = 2;
constexpr std::string_view IDLE_OPTION = "--idle";
// Sets the parent-death signal to SIGKILL again, since changing the ids
// cleared it, and checks that the parent is still `parent`: if it ended
// before the signal was set, the helper has another parent now and must
// not run the command.
bool dies_with(pid_t parent) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,misc-include-cleaner): prctl has no other form; PR_SET_PDEATHSIG and SIGKILL are from <sys/prctl.h> and <csignal>, which the check does not map
    return ::prctl(PR_SET_PDEATHSIG, static_cast<unsigned long>(SIGKILL)) ==
               0 &&
           ::getppid() == parent;
}

// The largest uid or gid, below the "no user" value.
constexpr std::uint64_t MAX_ID = 0xFFFF'FFFEU;

std::optional<std::uint32_t> parse_id(std::string_view text) {
    std::uint64_t value = 0;
    const std::from_chars_result parsed =
        std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
        value > MAX_ID) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(value);
}

}  // namespace

int main(int argc, char* argv[]) {
    // Before the ids change: the parent whose end must end the command.
    const pid_t parent = ::getppid();
    // argv is the one C array the language hands us; wrap it with its length
    // at once so that nothing below indexes a raw pointer.
    const std::span<char*> all(argv,
                               argc > 0 ? static_cast<std::size_t>(argc) : 0);
    const bool idle = all.size() > 1 && std::string_view(all[1]) == IDLE_OPTION;
    // The arguments after the program's name and the option.
    const std::span<char*> args =
        all.subspan(std::min<std::size_t>(all.size(), idle ? 2 : 1));
    if (args.size() <= ID_ARGUMENTS) {
        std::cerr << "scada-test-as-user: expected [--idle] <uid> <gid> "
                     "<command>\n";
        return EXIT_USAGE;
    }
    const std::optional<std::uint32_t> uid = parse_id(args[0]);
    const std::optional<std::uint32_t> gid = parse_id(args[1]);
    if (!uid || !gid) {
        std::cerr << "scada-test-as-user: bad uid or gid\n";
        return EXIT_USAGE;
    }
    if (!become(*uid, *gid)) {
        std::cerr << "scada-test-as-user: cannot become user " << *uid << "\n";
        return EXIT_NO_USER;
    }
    if (!dies_with(parent)) {
        std::cerr << "scada-test-as-user: cannot die with its parent\n";
        return EXIT_NO_USER;
    }
    if (idle && !idle_for_good()) {
        std::cerr << "scada-test-as-user: cannot stay under SCHED_IDLE\n";
        return EXIT_NO_IDLE;
    }
    // The arguments of the command, ending with the null pointer execvp
    // reads.
    std::vector<char*> command(args.begin() + ID_ARGUMENTS, args.end());
    command.push_back(nullptr);
    ::execvp(command.front(), command.data());
    std::cerr << "scada-test-as-user: cannot run " << command.front() << "\n";
    return EXIT_NO_COMMAND;
}
