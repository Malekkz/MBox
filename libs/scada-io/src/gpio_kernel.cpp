// The kernel's GPIO character device (`scada/io/gpio_kernel.h`; #107 slice
// 107-g, D-345): the system calls the `gpio` backend makes, and the look
// at the `gpio` bus that says whether the kernel has GPIO and where a chip
// sits. Nothing here decides anything; `gpio_backend.cpp` does.

#include "scada/io/gpio_kernel.h"

#if SCADA_IO_GPIO_V2

#include "scada/common/realtime.h"

#include <fcntl.h>
#include <linux/gpio.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <filesystem>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace scada::io::gpio {

namespace {

// The kernel's names (the GPIO character device's ABI, not a
// distribution's): the device directory where a chip's character device
// appears, and the `gpio` bus of the system file system.
constexpr std::string_view DEVICE_DIRECTORY = "/dev";
constexpr std::string_view SYSTEM_FILE_SYSTEM = "/sys";
constexpr std::string_view GPIO_BUS = "/sys/bus/gpio";
constexpr std::string_view GPIO_DEVICES = "/sys/bus/gpio/devices";
// The same two places, under a system file system's root.
constexpr std::string_view CHIP_LINKS = "bus/gpio/devices";
constexpr std::string_view ALL_DEVICES = "devices";
constexpr std::string_view CHIP_PREFIX = "gpiochip";
constexpr std::string_view PLATFORM_BUS = "platform";

// The bus of a device whose `subsystem` link ends in `name`, not
// `platform` (D-407).
Bus bus_named(const std::filesystem::path& name) {
    if (name == "i2c") {
        return Bus::I2C;
    }
    if (name == "spi" || name == "spi_master") {
        return Bus::SPI;
    }
    if (name == "usb") {
        return Bus::USB;
    }
    return Bus::OTHER;
}

// The ioctl numbers as constants of one type (they are macros of
// <linux/gpio.h>).
// NOLINTBEGIN(misc-include-cleaner,hicpp-signed-bitwise): the uapi's macros
constexpr unsigned long CHIP_INFO = GPIO_GET_CHIPINFO_IOCTL;
constexpr unsigned long LINE_INFO = GPIO_V2_GET_LINEINFO_IOCTL;
constexpr unsigned long GET_LINE = GPIO_V2_GET_LINE_IOCTL;
constexpr unsigned long SET_CONFIG = GPIO_V2_LINE_SET_CONFIG_IOCTL;
constexpr unsigned long GET_VALUES = GPIO_V2_LINE_GET_VALUES_IOCTL;
constexpr unsigned long SET_VALUES = GPIO_V2_LINE_SET_VALUES_IOCTL;
// NOLINTEND(misc-include-cleaner,hicpp-signed-bitwise)

// A chip's name names one file of the device directory, never a path.
bool chip_name(std::string_view name) noexcept {
    return name.starts_with(CHIP_PREFIX) && name.size() > CHIP_PREFIX.size() &&
           name.find('/') == std::string_view::npos;
}

class SystemKernel final : public Kernel {
public:
    [[nodiscard]] Support support() const noexcept override {
        try {
            std::error_code error;
            if (!std::filesystem::is_directory(GPIO_BUS, error)) {
                return Support::NO_GPIO;
            }
            // A chip registered without the character device has no `dev`
            // attribute; one being registered may lack it for a moment, so
            // only when no chip has it is the device missing for good (#675).
            bool with = false;
            bool without = false;
            for (std::filesystem::directory_iterator each(GPIO_DEVICES, error),
                 end;
                 !error && each != end; each.increment(error)) {
                const std::string name = each->path().filename().string();
                if (!chip_name(name)) {
                    continue;
                }
                std::error_code looked;
                if (std::filesystem::exists(each->path() / "dev", looked)) {
                    with = true;
                } else {
                    without = true;
                    // A failed read says nothing for good: not NO_CDEV.
                    with = with || static_cast<bool>(looked);
                }
            }
            if (without) {
                return with ? Support::SOME_WITHOUT_CDEV : Support::NO_CDEV;
            }
        } catch (const std::bad_alloc&) {
            // Unknown: the lookup of the chips says more.
            return Support::OK;
        }
        return Support::OK;
    }

    [[nodiscard]] int chips(
        std::vector<std::string>& names) const noexcept override {
        try {
            std::error_code error;
            for (std::filesystem::directory_iterator
                     each(DEVICE_DIRECTORY, error),
                 end;
                 !error && each != end; each.increment(error)) {
                const std::string name = each->path().filename().string();
                std::error_code kind;
                if (chip_name(name) && each->is_character_file(kind)) {
                    names.push_back(name);
                }
            }
            return error ? error.value() : 0;
        } catch (const std::bad_alloc&) {
            return ENOMEM;
        }
    }

    [[nodiscard]] int open_chip(std::string_view name,
                                int& chip) const noexcept override {
        if (!chip_name(name)) {
            return EINVAL;
        }
        try {
            std::string path(DEVICE_DIRECTORY);
            path += '/';
            path += name;
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
            const int opened = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (opened < 0) {
                return errno;
            }
            chip = opened;
            return 0;
        } catch (const std::bad_alloc&) {
            return ENOMEM;
        }
    }

    [[nodiscard]] int chip_info(int chip,
                                gpiochip_info& info) const noexcept override {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ioctl has no other form
        return ::ioctl(chip, CHIP_INFO, &info) == 0 ? 0 : errno;
    }

    [[nodiscard]] int line_info(
        int chip, gpio_v2_line_info& info) const noexcept override {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ioctl has no other form
        return ::ioctl(chip, LINE_INFO, &info) == 0 ? 0 : errno;
    }

    [[nodiscard]] int request_lines(
        int chip, gpio_v2_line_request& request) const noexcept override {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ioctl has no other form
        return ::ioctl(chip, GET_LINE, &request) == 0 ? 0 : errno;
    }

    [[nodiscard]] int set_config(
        int held_lines, gpio_v2_line_config& config) const noexcept override {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ioctl has no other form
        return ::ioctl(held_lines, SET_CONFIG, &config) == 0 ? 0 : errno;
    }

    [[nodiscard]] Bus bus(std::string_view name,
                          bool& read) const noexcept override {
        return chip_bus(SYSTEM_FILE_SYSTEM, name, read);
    }

    void close(int descriptor) const noexcept override {
        if (descriptor >= 0) {
            (void)::close(descriptor);
        }
    }

    SCADA_RT [[nodiscard]] int get_values(
        int held_lines, gpio_v2_line_values& values) const noexcept override {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ioctl has no other form
        return ::ioctl(held_lines, GET_VALUES, &values) == 0 ? 0 : errno;
    }

    SCADA_RT [[nodiscard]] int set_values(
        int held_lines, gpio_v2_line_values& values) const noexcept override {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): ioctl has no other form
        return ::ioctl(held_lines, SET_VALUES, &values) == 0 ? 0 : errno;
    }
};

}  // namespace

Bus chip_bus(std::string_view sysfs_root, std::string_view name,
             bool& read) noexcept {
    read = true;
    if (!chip_name(name)) {
        return Bus::UNKNOWN;
    }
    try {
        const std::filesystem::path base(sysfs_root);
        std::error_code error;
        const std::filesystem::path device = std::filesystem::canonical(
            base / CHIP_LINKS / std::filesystem::path(name), error);
        if (error) {
            read = false;
            return Bus::UNKNOWN;
        }
        // Where the walk ends, as the walk sees it (a test's tree may sit
        // under a link).
        const std::filesystem::path root =
            std::filesystem::weakly_canonical(base / ALL_DEVICES, error);
        if (error) {
            read = false;
            return Bus::UNKNOWN;
        }
        // A device outside `devices` is none the walk can place: what lies
        // above it up to `/` says nothing of a bus.
        const std::filesystem::path under = device.lexically_relative(root);
        if (under.empty() || *under.begin() == ".." || under == ".") {
            return Bus::UNKNOWN;
        }
        bool platform = false;
        // The chip's own device is on the `gpio` bus: the walk starts above.
        for (std::filesystem::path above = device.parent_path();
             above != root && above.has_relative_path() &&
             above != above.parent_path();
             above = above.parent_path()) {
            std::error_code link;
            const std::filesystem::path bus =
                std::filesystem::read_symlink(above / "subsystem", link);
            if (link) {
                continue;  // a directory that is no device of a bus
            }
            if (bus.filename() != PLATFORM_BUS) {
                return bus_named(bus.filename());
            }
            platform = true;
        }
        return platform ? Bus::PLATFORM : Bus::UNKNOWN;
    } catch (const std::bad_alloc&) {
        read = false;
        return Bus::UNKNOWN;
    }
}

Bus chip_bus(std::string_view sysfs_root, std::string_view name) noexcept {
    bool read = true;
    return chip_bus(sysfs_root, name, read);
}

const Kernel& system_kernel() noexcept {
    static const SystemKernel KERNEL;
    return KERNEL;
}

}  // namespace scada::io::gpio

#endif  // SCADA_IO_GPIO_V2
