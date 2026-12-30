#ifndef SCADA_IO_TESTS_GPIO_FIXTURE_H
#define SCADA_IO_TESTS_GPIO_FIXTURE_H

// A `gpio` channel compiled and an I/O HAL on the kernel the test makes up,
// with the records it logs, for the `gpio` backend's tests (D-345, D-411).

#include "gpio_fake_kernel.h"
#include "io_fixture.h"
#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/io/io_hal.h"
#include "scada/io/sim_state.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::io::test {

inline constexpr std::string_view GPIO_CHANNEL = "backend: gpio, chip: board";

// The records a logger delivered, each as "LEVEL|message|KEY=value|...".
class Records {
public:
    void add(std::string line) {
        const std::lock_guard<std::mutex> hold(mutex_);
        lines_.push_back(std::move(line));
    }
    [[nodiscard]] std::vector<std::string> lines() const {
        const std::lock_guard<std::mutex> hold(mutex_);
        return lines_;
    }
    [[nodiscard]] std::size_t count(std::string_view part) const {
        std::size_t found = 0;
        for (const std::string& line : lines()) {
            if (line.find(part) != std::string::npos) {
                ++found;
            }
        }
        return found;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::string> lines_;
};

class RecordsSink final : public LogSink {
public:
    explicit RecordsSink(Records& records) : records_(&records) {}
    [[nodiscard]] Status write(const LogRecord& record) noexcept override {
        try {
            std::string line = std::to_string(static_cast<int>(record.level)) +
                               "|" + std::string(record.message);
            for (const LogField& field : record.fields) {
                line.append("|").append(field.key).append("=").append(
                    field.value);
            }
            records_->add(std::move(line));
        } catch (...) {
            return {StatusCode::RESOURCE_EXHAUSTED, "no memory"};
        }
        return {};
    }

private:
    Records* records_;
};

// A whole tree, for a fixture.
struct Tree {
    std::string yaml;
};

// A channel of `points` on the chip `board`, compiled, and an I/O HAL on
// the fake kernel whose records go to `records` once `logger` is reset.
struct Fixture {
    explicit Fixture(std::string_view points,
                     std::string_view channel = GPIO_CHANNEL,
                     std::string_view outputs = {})
        : Fixture(Tree{io_tree(channel, points, outputs)}) {}

    explicit Fixture(
        const Tree& tree,
        std::optional<std::int64_t> scan_period_ns = std::nullopt) {
        compiled = compile_io(tree.yaml, scan_period_ns);
        Result<Logger> made =
            Logger::create(std::make_unique<RecordsSink>(records),
                           LoggerOptions{.component = "scada-io-test",
                                         .min_level = LogLevel::DEBUG});
        if (made.ok()) {
            logger.emplace(std::move(made).value());
        }
        hal = std::make_unique<IoHal>(clock, logger ? &*logger : nullptr,
                                      sim::SimWriter::IO, &kernel);
    }

    [[nodiscard]] const driver::CompiledChannel& channel() const {
        return compiled.config.channels.at(0);
    }

    driver::HalStatus open(driver::OpenKind kind = driver::OpenKind::START) {
        return hal->open_channel(channel(), kind, state);
    }

    // The samples of one read, by point index; empty on FAILED.
    std::map<std::uint32_t, bool> read(driver::HalStatus& status) const {
        constexpr std::size_t MOST_SAMPLES = 256;
        std::array<driver::DeliveredSample, MOST_SAMPLES> storage{};
        driver::SampleSink sink(storage);
        status = hal->read_inputs(channel(), *state, sink);
        std::map<std::uint32_t, bool> out;
        for (const driver::DeliveredSample& each : sink.samples()) {
            out[each.point] = each.sample.raw.number_u != 0;
        }
        return out;
    }

    // Every record so far; the logger is gone afterwards.
    std::vector<std::string> records_now() {
        logger.reset();
        return records.lines();
    }

    // NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): a test's fixture, read and set by the test
    TestClock clock;
    FakeKernel kernel;
    Records records;
    std::optional<Logger> logger;
    IoCompiled compiled;
    std::unique_ptr<IoHal> hal;
    std::unique_ptr<driver::HalChannelState> state;
    // NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes)
};

// A point `name` that is the input `line`, with `more` of its keys.
inline std::string input(std::string_view name, std::string_view line,
                         std::string_view more = {}) {
    std::string text = "          - { name: ";
    text += name;
    text += ", address: { line: ";
    text += line;
    text += ", direction: input";
    text += more;
    text += " } }\n";
    return text;
}

}  // namespace scada::io::test

#endif  // SCADA_IO_TESTS_GPIO_FIXTURE_H
