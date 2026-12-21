#include "scada/test/busy_rate.h"

#include "scada/tag/scada_tag.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::test {
namespace {

// Adds a line for `what` that gave `code` to `lines`, while there is room.
void note_line(std::vector<std::string>& lines, const std::string& what,
               int code) {
    if (lines.size() < MAX_NAMED) {
        lines.push_back(what + ": " + code_name(code));
    }
}

}  // namespace

std::uint64_t poisson_quantile(double mean, double quantile) {
    // Summed in logarithms, so that a mean of thousands does not underflow;
    // the terms far below the mean are 0 and do not matter.
    double log_term = -mean;  // log P(X = 0)
    double sum = 0.0;
    // Far above the quantile of any mean: the loop always ends.
    const auto last =
        static_cast<std::uint64_t>(mean + (20.0 * std::sqrt(mean)) + 100.0);
    for (std::uint64_t k = 0; k < last; ++k) {
        if (k > 0) {
            log_term += std::log(mean) - std::log(static_cast<double>(k));
        }
        sum += std::exp(log_term);
        if (sum >= quantile) {
            return k;
        }
    }
    return last;
}

std::uint64_t busy_bound(std::uint64_t reads) {
    return poisson_quantile(static_cast<double>(reads) / READS_PER_ALLOWED_BUSY,
                            BUSY_QUANTILE);
}

bool busy_within_bound(std::uint64_t busy, std::uint64_t reads) {
    return busy <= busy_bound(reads);
}

double busy_per_million(std::uint64_t busy, std::uint64_t reads) {
    return static_cast<double>(busy) * READS_PER_ALLOWED_BUSY /
           static_cast<double>(std::max<std::uint64_t>(reads, 1));
}

bool busy_rate_gates() {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): nothing changes the environment while the tests run
    const char* const gate = std::getenv("SCADA_TAG_BUSY_GATE");
    return gate != nullptr && std::string_view(gate) == "1";
}

ReadManyTally tally_read_many(int code, std::span<const int> status) {
    ReadManyTally tally;
    int first = SCADA_OK;
    for (const int item : status) {
        if (item == SCADA_E_BUSY) {
            ++tally.busy;
        } else if (item != SCADA_OK) {
            tally.other = true;
        }
        if (first == SCADA_OK) {
            first = item;
        }
    }
    if (code != first) {
        tally.other = true;
    }
    return tally;
}

bool busy_run_fails(std::uint64_t busy, std::uint64_t reads, bool gates) {
    return gates && !busy_within_bound(busy, reads);
}

std::string code_name(int code) {
    static constexpr std::array<const char*, 15> NAMES{
        "SCADA_OK",           "SCADA_E_INVALID",   "SCADA_E_LAYOUT",
        "SCADA_E_NOT_FOUND",  "SCADA_E_NOT_OWNER", "SCADA_E_TYPE",
        "SCADA_E_FULL",       "SCADA_E_PEER_DOWN", "SCADA_E_GAP",
        "SCADA_E_TIMEOUT",    "SCADA_E_RETIRING",  "SCADA_E_TAGD_DOWN",
        "SCADA_E_PERMISSION", "SCADA_E_IO",        "SCADA_E_BUSY"};
    static_assert(NAMES.size() == SCADA_E_BUSY + 1);
    const std::string name =
        code >= 0 && static_cast<std::size_t>(code) < NAMES.size()
            ? NAMES.at(static_cast<std::size_t>(code))
            : "unknown";
    return name + " (" + std::to_string(code) + ")";
}

void note_failed_call(CallLedger& ledger, const std::string& what, int code) {
    ++ledger.failed;
    note_line(ledger.lines, what, code);
}

bool judge_read_many(CallLedger& ledger, const std::string& what, int code,
                     std::span<const int> status) {
    const ReadManyTally tally = tally_read_many(code, status);
    ledger.reads += status.size();
    ledger.busy += tally.busy;
    if (tally.other) {
        note_failed_call(ledger, what, code);
    }
    for (std::size_t item = 0; item < status.size(); ++item) {
        const int item_code = status[item];
        if (item_code == SCADA_OK) {
            continue;
        }
        const std::string named = what + " item " + std::to_string(item);
        if (item_code == SCADA_E_BUSY) {
            note_line(ledger.busy_lines, named, item_code);
        }
        if (tally.other) {
            note_line(ledger.lines, named, item_code);
        }
    }
    return tally.other;
}

std::string failure_text(const CallLedger& ledger) {
    std::string text =
        std::to_string(ledger.failed) +
        " calls failed: a code other than SCADA_OK, or one their items "
        "disagree with";
    for (const std::string& line : ledger.lines) {
        text += "\n  " + line;
    }
    return text;
}

std::string busy_text(const CallLedger& ledger, std::uint64_t bound) {
    std::string text = std::to_string(ledger.busy) + " SCADA_E_BUSY in " +
                       std::to_string(ledger.reads) + " reads; bound " +
                       std::to_string(bound);
    for (const std::string& line : ledger.busy_lines) {
        text += "\n  " + line;
    }
    return text;
}

}  // namespace scada::test
