#ifndef SCADA_TESTS_INTEGRATION_GPIO_SIM_H
#define SCADA_TESTS_INTEGRATION_GPIO_SIM_H

// A GPIO chip of the kernel's simulator, gpio-sim, made through configfs for
// one test and removed after it, also when the test is killed (#107 slice
// 107-g, D-345). Needs root, the gpio-sim module and configfs mounted at
// /sys/kernel/config; the test loads and mounts nothing.

#include "scada/test/temp_directory.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace scada::test {

// One bank: one chip of the device, with its line count and the names of
// some of its lines (offset, name).
struct GpioSimBank {
    unsigned lines = 0;
    std::vector<std::pair<unsigned, std::string>> names;
};

class GpioSim {
public:
    // Why no chip can be made here; empty if one can: root, and gpio-sim's
    // directory in configfs.
    [[nodiscard]] static std::string unavailable();

    // A live device with `banks`, each a chip labelled uniquely for this
    // test. Nothing, with `why`, if the kernel refused; what was made is
    // removed then.
    [[nodiscard]] static std::optional<GpioSim> create(
        const std::vector<GpioSimBank>& banks, std::string& why);

    // The label of bank `bank`'s chip, by which a channel names it.
    [[nodiscard]] const std::string& label(std::size_t bank) const {
        return banks_.at(bank).label;
    }

    // Removes the device: `live` set to 0, then its lines and banks, then
    // its directory, as TempDirectory::Removal::CONFIGFS does. True if it
    // is gone; a failure is retried by the cleaner before it is reported.
    [[nodiscard]] bool remove() { return item_.remove(); }

    // Sets the device's `live` to 1 (`plugged`) or 0, as a chip plugged in or
    // unplugged: at 0 its chips are gone and their line requests dead; at
    // 1 they come back with the same labels, maybe under other numbers,
    // which `device` and `pull` then follow. False if the kernel refused.
    [[nodiscard]] bool live(bool plugged);

    // The character device of bank `bank`'s chip, /dev/gpiochipN.
    [[nodiscard]] std::string device(std::size_t bank) const;

    // The directory of bank `bank`'s chip in sysfs, whose sim_gpioN is line
    // N's.
    [[nodiscard]] std::string directory(std::size_t bank) const;

    // Pulls line `offset` of bank `bank` up (`high`) or down: what an
    // input line that nobody drives reads. False if the kernel refused.
    [[nodiscard]] bool pull(std::size_t bank, unsigned offset, bool high) const;

    // The level of line `offset` of bank `bank` now: what an output drives
    // it at, else its pull. A released line falls back to its pull, so a
    // level opposite to it shows that the line is held. Nothing if the
    // kernel gave none.
    [[nodiscard]] std::optional<bool> level(std::size_t bank,
                                            unsigned offset) const;

private:
    struct Bank {
        std::string label;
        std::string chip;  // gpiochipN, once the device is live
    };

    explicit GpioSim(TempDirectory item) : item_(std::move(item)) {}

    // The attribute `name` of line `offset` of bank `bank` in sysfs.
    [[nodiscard]] std::string line_attribute(std::size_t bank, unsigned offset,
                                             const std::string& name) const;

    // Reads the live device's name and its chips' names; why not, or
    // empty.
    [[nodiscard]] std::string read_names();

    TempDirectory item_;
    std::string device_name_;  // gpio-sim.N, once live
    std::vector<Bank> banks_;
};

// The kernel's own record of what is done to a line, through a chip opened
// for it alone: each request, release and reconfiguration, by whomever.
class LineWatch {
public:
    // `device`: a chip's character device, as `GpioSim::device` gives it.
    LineWatch(const std::string& device, std::uint32_t offset);
    ~LineWatch();
    LineWatch(const LineWatch&) = delete;
    LineWatch& operator=(const LineWatch&) = delete;
    LineWatch(LineWatch&&) = delete;
    LineWatch& operator=(LineWatch&&) = delete;

    // False if the kernel refused the watch.
    [[nodiscard]] bool watching() const { return watching_; }
    // What was done, by the kernel's event type, in order, to the release
    // numbered `releases`, or less when nothing more comes within 5 s. Since
    // Linux 6.13 the kernel notes a change a little after it, in the order
    // of the changes.
    [[nodiscard]] std::vector<std::uint32_t> wait(int releases) const;
    // Whether nothing was noted so far.
    [[nodiscard]] bool nothing() const;

private:
    int chip_;
    bool watching_ = false;
};

}  // namespace scada::test

#endif  // SCADA_TESTS_INTEGRATION_GPIO_SIM_H
