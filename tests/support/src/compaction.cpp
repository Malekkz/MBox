// The kernel setting of the zero-fault tests (compaction.h).

#include "scada/test/compaction.h"

#include <cstdlib>
#include <fstream>
#include <string>
#include <string_view>

namespace scada::test {

std::string unevictable_compaction_setting() {
    std::ifstream file("/proc/sys/vm/compact_unevictable_allowed");
    std::string line;
    if (!std::getline(file, line)) {
        return "missing";
    }
    return line;
}

std::string unevictable_compaction_note() {
    return "vm.compact_unevictable_allowed=" +
           unevictable_compaction_setting() + " (D-357)";
}

std::string unevictable_compaction_refusal() {
    constexpr const char* NAME = "SCADA_REQUIRE_NO_UNEVICTABLE_COMPACTION";
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* const required = std::getenv(NAME);
    if (required == nullptr || std::string_view(required) != "1") {
        return {};
    }
    const std::string setting = unevictable_compaction_setting();
    if (setting == "0") {
        return {};
    }
    return "SCADA_REQUIRE_NO_UNEVICTABLE_COMPACTION=1, but "
           "vm.compact_unevictable_allowed reads " +
           setting +
           ", not 0: compaction can move locked pages, and this test's bound "
           "of 0 page faults does not hold (D-357)";
}

}  // namespace scada::test
