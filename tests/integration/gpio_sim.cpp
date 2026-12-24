#include "gpio_sim.h"

#include "scada/test/temp_directory.h"

#include <unistd.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace scada::test {

namespace {

namespace fs = std::filesystem;

// Where configfs is mounted and gpio-sim keeps its devices (the kernel's
// gpio-sim documentation).
constexpr std::string_view GPIO_SIM_CONFIGFS = "/sys/kernel/config/gpio-sim";
constexpr std::string_view PLATFORM_DEVICES = "/sys/devices/platform";

// Writes `value` to the configfs or sysfs attribute `file`. False if the
// kernel refused it: such files report the error on write or on close.
bool write_attribute(const fs::path& file, const std::string& value) {
    std::ofstream out(file);
    out << value;
    out.close();
    return !out.fail();
}

std::optional<std::string> read_attribute(const fs::path& file) {
    std::ifstream attribute(file);
    std::string value;
    if (!std::getline(attribute, value)) {
        return std::nullopt;
    }
    return value;
}

}  // namespace

std::string GpioSim::unavailable() {
    if (::geteuid() != 0) {
        return "the gpio-sim test needs root";
    }
    std::error_code error;
    if (!fs::is_directory(GPIO_SIM_CONFIGFS, error)) {
        return "no " + std::string(GPIO_SIM_CONFIGFS) +
               ": the gpio-sim module is not loaded or configfs is not "
               "mounted";
    }
    return {};
}

std::optional<GpioSim> GpioSim::create(const std::vector<GpioSimBank>& banks,
                                       std::string& why) {
    std::optional<TempDirectory> item =
        TempDirectory::create_in(fs::path(GPIO_SIM_CONFIGFS), "scada-it-",
                                 TempDirectory::Removal::CONFIGFS);
    if (!item.has_value()) {
        why = "no gpio-sim device could be made in configfs";
        return std::nullopt;
    }
    GpioSim sim(std::move(*item));
    const fs::path top = sim.item_.path();
    std::error_code error;
    for (std::size_t index = 0; index < banks.size(); ++index) {
        const fs::path bank = top / ("bank" + std::to_string(index));
        // Unique on the machine and in the run: the device's own unique
        // name, this process and the bank (within the kernel's 31 bytes).
        Bank made{.label = top.filename().string() + "-" +
                           std::to_string(::getpid()) + "-" +
                           std::to_string(index),
                  .chip = {}};
        if (!fs::create_directory(bank, error) ||
            !write_attribute(bank / "label", made.label) ||
            !write_attribute(bank / "num_lines",
                             std::to_string(banks[index].lines))) {
            why = "gpio-sim refused bank " + std::to_string(index);
            return std::nullopt;
        }
        for (const auto& [offset, name] : banks[index].names) {
            const fs::path line = bank / ("line" + std::to_string(offset));
            if (!fs::create_directory(line, error) ||
                !write_attribute(line / "name", name)) {
                why = "gpio-sim refused the name of line " +
                      std::to_string(offset);
                return std::nullopt;
            }
        }
        sim.banks_.push_back(std::move(made));
    }
    if (!write_attribute(top / "live", "1")) {
        why = "gpio-sim refused to make the device live";
        return std::nullopt;
    }
    const std::optional<std::string> device = read_attribute(top / "dev_name");
    if (!device.has_value()) {
        why = "gpio-sim gave no device name";
        return std::nullopt;
    }
    sim.device_name_ = *device;
    for (std::size_t index = 0; index < sim.banks_.size(); ++index) {
        const std::optional<std::string> chip = read_attribute(
            top / ("bank" + std::to_string(index)) / "chip_name");
        if (!chip.has_value()) {
            why =
                "gpio-sim gave no chip name for bank " + std::to_string(index);
            return std::nullopt;
        }
        sim.banks_[index].chip = *chip;
    }
    return sim;
}

std::string GpioSim::device(std::size_t bank) const {
    return "/dev/" + banks_.at(bank).chip;
}

bool GpioSim::pull(std::size_t bank, unsigned offset, bool high) const {
    const fs::path line = fs::path(PLATFORM_DEVICES) / device_name_ /
                          banks_.at(bank).chip /
                          ("sim_gpio" + std::to_string(offset)) / "pull";
    return write_attribute(line, high ? "pull-up" : "pull-down");
}

}  // namespace scada::test
