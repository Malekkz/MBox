// Thin executable: all logic is in libscada-conf. In this slice it has one
// mode, the validation child (configuration schemas 13.1), which root's
// `scada-conf` starts with the staged tree as descriptor 3.

#include "scada/conf/validation_child.h"
#include "scada/confchild/child.h"

#include <unistd.h>

#include <cstddef>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

int main(int argc, char* argv[]) {
    // argv is the one C array the language hands us; wrap it with its length
    // at once so that nothing below indexes a raw pointer.
    const std::span<char*> raw_args(
        argv, argc > 0 ? static_cast<std::size_t>(argc) : 0);
    constexpr std::string_view VALIDATE_CHILD = "--validate-child";
    if (raw_args.size() < 2 || raw_args[1] != VALIDATE_CHILD) {
        std::cerr << "usage: scada-conf --validate-child <process>=<uid> ...\n"
                     "  (started by scada-conf itself, with the staged tree "
                     "as descriptor 3)\n";
        return 2;
    }
    const std::span<char*> options = raw_args.subspan(2);
    const std::vector<std::string> arguments(options.begin(), options.end());
    const scada::conf::ChildExit ended = scada::conf::validation_child_main(
        arguments, scada::confchild::INPUT_FD, STDOUT_FILENO);
    if (!ended.message.empty()) {
        std::cerr << "scada-conf --validate-child: " << ended.message << '\n';
    }
    return ended.status;
}
