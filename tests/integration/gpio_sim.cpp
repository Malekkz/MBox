#include "gpio_sim.h"

#include "scada/test/temp_directory.h"

#include <fcntl.h>
#include <linux/gpio.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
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

// Writes `value` to the configfs attribute `file` itself, never through a
// link (D-348). False if the kernel refused it.
bool write_own_attribute(const fs::path& file, std::string_view value) {
    constexpr int FLAGS = O_WRONLY | O_CLOEXEC | O_NOFOLLOW;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg): open is variadic
    const int descriptor = ::open(file.c_str(), FLAGS);
    if (descriptor < 0) {
        return false;
    }
    ssize_t written = ::write(descriptor, value.data(), value.size());
    while (written < 0 && errno == EINTR) {
        written = ::write(descriptor, value.data(), value.size());
    }
    // configfs reports a refused value on the write or on the close.
    const bool closed = ::close(descriptor) == 0;
    return closed && written == static_cast<ssize_t>(value.size());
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
    why = sim.read_names();
    if (!why.empty()) {
        return std::nullopt;
    }
    return sim;
}

std::string GpioSim::read_names() {
    const fs::path top = item_.path();
    const std::optional<std::string> device = read_attribute(top / "dev_name");
    if (!device.has_value()) {
        return "gpio-sim gave no device name";
    }
    device_name_ = *device;
    for (std::size_t index = 0; index < banks_.size(); ++index) {
        const std::optional<std::string> chip = read_attribute(
            top / ("bank" + std::to_string(index)) / "chip_name");
        if (!chip.has_value()) {
            return "gpio-sim gave no chip name for bank " +
                   std::to_string(index);
        }
        banks_[index].chip = *chip;
    }
    return {};
}

bool GpioSim::live(bool plugged) {
    if (!write_own_attribute(item_.path() / "live", plugged ? "1" : "0")) {
        return false;
    }
    return !plugged || read_names().empty();
}

std::string GpioSim::device(std::size_t bank) const {
    return "/dev/" + banks_.at(bank).chip;
}

std::string GpioSim::directory(std::size_t bank) const {
    return fs::path(PLATFORM_DEVICES) / device_name_ / banks_.at(bank).chip;
}

std::string GpioSim::line_attribute(std::size_t bank, unsigned offset,
                                    const std::string& name) const {
    return fs::path(directory(bank)) / ("sim_gpio" + std::to_string(offset)) /
           name;
}

bool GpioSim::pull(std::size_t bank, unsigned offset, bool high) const {
    return write_attribute(line_attribute(bank, offset, "pull"),
                           high ? "pull-up" : "pull-down");
}

std::optional<bool> GpioSim::level(std::size_t bank, unsigned offset) const {
    const std::optional<std::string> value =
        read_attribute(line_attribute(bank, offset, "value"));
    if (value != "0" && value != "1") {
        return std::nullopt;
    }
    return value == "1";
}

LineWatch::LineWatch(const std::string& device, std::uint32_t offset)
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the system call has no other form
    : chip_(::open(device.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK)) {
    gpio_v2_line_info info{};
    info.offset = offset;
    const int answer =
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the system call has no other form
        ::ioctl(chip_, GPIO_V2_GET_LINEINFO_WATCH_IOCTL, &info);
    watching_ = answer == 0;
}

LineWatch::~LineWatch() {
    (void)::close(chip_);
}

std::vector<std::uint32_t> LineWatch::wait(int releases) const {
    constexpr int WAIT_MS = 5000;
    std::vector<std::uint32_t> out;
    pollfd ready{.fd = chip_, .events = POLLIN, .revents = 0};
    while (releases > 0 && ::poll(&ready, 1, WAIT_MS) == 1) {
        gpio_v2_line_info_changed change{};
        if (::read(chip_, &change, sizeof change) <= 0) {
            break;
        }
        out.push_back(change.event_type);
        releases -= change.event_type == GPIO_V2_LINE_CHANGED_RELEASED ? 1 : 0;
    }
    return out;
}

bool LineWatch::nothing() const {
    pollfd ready{.fd = chip_, .events = POLLIN, .revents = 0};
    return ::poll(&ready, 1, 0) == 0;
}

}  // namespace scada::test
