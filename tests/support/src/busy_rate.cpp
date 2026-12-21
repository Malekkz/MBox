#include "scada/test/busy_rate.h"

#include "scada/tag/scada_tag.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <string_view>

namespace scada::test {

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

}  // namespace scada::test
