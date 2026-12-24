// scada-test-as-user: runs a command as another user, for the root tests
// that start real services as two users. Test code; not installed.
//
// Usage: scada-test-as-user <uid> <gid> <command> [<argument>...]
//
// It sets its supplementary groups to <gid> alone, its group to <gid> and
// its user to <uid>, checks that it is that user and group in every id and,
// unless <uid> is root, that root cannot be taken back, and runs <command>
// from the PATH. The kernel clears the parent-death signal when the ids
// change, so the helper sets SIGKILL again after the change, and does not
// run the command if its parent has ended by then: a test process that is
// killed takes the command with it (decision D-48; PR 538's review).
// Exit code 2: wrong arguments; 126: the user could not be taken, or the
// parent-death signal not set again, or the parent is gone; 127: the
// command could not be run.

#include <grp.h>
#include <sys/prctl.h>
#include <unistd.h>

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

constexpr int EXIT_USAGE = 2;
constexpr int EXIT_NO_USER = 126;
constexpr int EXIT_NO_COMMAND = 127;
constexpr std::size_t FIRST_COMMAND_ARGUMENT = 3;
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
    const std::span<char*> args(argv,
                                argc > 0 ? static_cast<std::size_t>(argc) : 0);
    if (args.size() <= FIRST_COMMAND_ARGUMENT) {
        std::cerr << "scada-test-as-user: expected <uid> <gid> <command>\n";
        return EXIT_USAGE;
    }
    const std::optional<std::uint32_t> uid = parse_id(args[1]);
    const std::optional<std::uint32_t> gid = parse_id(args[2]);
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
    // The arguments of the command, ending with the null pointer execvp
    // reads.
    std::vector<char*> command(args.begin() + FIRST_COMMAND_ARGUMENT,
                               args.end());
    command.push_back(nullptr);
    ::execvp(command.front(), command.data());
    std::cerr << "scada-test-as-user: cannot run " << command.front() << "\n";
    return EXIT_NO_COMMAND;
}
