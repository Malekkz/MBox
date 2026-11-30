// The memory of the patterns the task rules follow (D-125; N1 of the delta
// check of #189). A pattern once kept every virtual tag it matched, so the
// memory grew with distinct patterns x matched tags: 551 MB here. It now
// keeps none and walks the names again. The peak of the process is read, so
// this is an executable of its own. A performance test, with release flags.
// Invented examples only.

#include "expand_cases.h"
#include "peak_memory.h"
#include "scada/common/result.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/validate.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace scada::conf {
namespace {

// The bound of the process's peak, in KiB: well under the bound of D-114
// (838 MiB, revised) and below the 551 MB of the form that kept the matches
// (D-125 gives the measured peak).
constexpr std::int64_t MAX_PEAK_KIB = std::int64_t{256} * 1024;

// 3,400 distinct patterns that each match every name `p.i<n>`: 10 x 10
// forms of the first segment and 2 x 17 of the second.
std::vector<std::string> patterns() {
    constexpr std::size_t STARS = 10;
    constexpr std::size_t SECOND = 17;
    std::vector<std::string> out;
    for (std::size_t before = 0; before < STARS; ++before) {
        for (std::size_t after = 0; after < STARS; ++after) {
            std::string first = std::string(before, '*');
            first += 'p';
            first.append(after, '*');
            for (std::size_t stars = 1; stars <= SECOND; ++stars) {
                out.push_back(first + "." + std::string(stars, '*'));
                out.push_back(first + ".i" + std::string(stars, '*'));
            }
        }
    }
    return out;
}

// 20,000 virtual tags `p.i<n>` and 3,400 distinct patterns that each match
// all of them, each read by one virtual tag.
TEST(TaskRulesMemory, ManyDistinctPatternsOfVirtualTags) {
    constexpr std::size_t TAGS = 20000;
    std::string tags = "tags:\n";
    for (std::size_t i = 0; i < TAGS; ++i) {
        tags += "  - { name: p.i" + std::to_string(i) +
                ", type: virtual, expr: \"1\" }\n";
    }
    std::size_t reader = 0;
    for (const std::string& pattern : patterns()) {
        tags += "  - { name: q.i" + std::to_string(reader++) +
                R"(, type: virtual, expr: "sum(\")";
        tags += pattern;
        tags += R"x(\")" })x"
                "\n";
    }
    const Result<Validation> validation =
        validated({{"tags/site.yaml", tags},
                   {"system.yaml",
                    std::string(SYSTEM) + "limits: { max_tags: 100000 }\n"}});
    ASSERT_TRUE(validation.ok());
    EXPECT_EQ(validation.value().report.error_count, 0U)
        << (validation.value().report.errors.empty()
                ? std::string()
                : validation.value().report.errors.front().message);
    const std::int64_t peak = peak_kib();
    ASSERT_GT(peak, 0);
    RecordProperty("peak_kib", std::to_string(peak));
    EXPECT_LT(peak, MAX_PEAK_KIB);
}

}  // namespace
}  // namespace scada::conf
