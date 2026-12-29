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
constexpr std::string_view GPIO_BUS = "/sys/bus/gpio";
constexpr std::string_view GPIO_DEVICES = "/sys/bus/gpio/devices";
constexpr std::string_view ALL_DEVICES = "/sys/devices";
constexpr std::string_view CHIP_PREFIX = "gpiochip";
constexpr std::string_view PLATFORM_BUS = "platform";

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
            // attribute.
            for (std::filesystem::directory_iterator each(GPIO_DEVICES, error),
                 end;
                 !error && each != end; each.increment(error)) {
                const std::string name = each->path().filename().string();
                if (chip_name(name) &&
                    !std::filesystem::exists(each->path() / "dev", error)) {
                    return Support::NO_CDEV;
                }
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

    // The chip's device in the system file system, then each device above
    // it up to the root of all devices: every one that has a bus must be on
    // the platform bus.
    [[nodiscard]] Placement placement(
        std::string_view name) const noexcept override {
        if (!chip_name(name)) {
            return Placement::UNKNOWN;
        }
        try {
            std::error_code error;
            std::filesystem::path link(GPIO_DEVICES);
            link /= name;
            const std::filesystem::path device =
                std::filesystem::canonical(link, error);
            if (error) {
                return Placement::UNKNOWN;
            }
            const std::filesystem::path root(ALL_DEVICES);
            bool platform = false;
            for (std::filesystem::path above = device.parent_path();
                 above != root && above.has_relative_path() &&
                 above != above.parent_path();
                 above = above.parent_path()) {
                std::error_code read;
                const std::filesystem::path bus =
                    std::filesystem::read_symlink(above / "subsystem", read);
                if (read) {
                    continue;  // a directory that is no device of a bus
                }
                if (bus.filename() != PLATFORM_BUS) {
                    return Placement::OTHER;
                }
                platform = true;
            }
            return platform ? Placement::PLATFORM : Placement::UNKNOWN;
        } catch (const std::bad_alloc&) {
            return Placement::UNKNOWN;
        }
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

const Kernel& system_kernel() noexcept {
    static const SystemKernel KERNEL;
    return KERNEL;
}

}  // namespace scada::io::gpio

#endif  // SCADA_IO_GPIO_V2
