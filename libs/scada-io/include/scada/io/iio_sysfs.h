#ifndef SCADA_IO_IIO_SYSFS_H
#define SCADA_IO_IIO_SYSFS_H

// The kernel's industrial I/O devices as the `iio` backend of the I/O HAL
// reads them: the attribute files of the system file system's IIO bus,
// one single value per read (driver interface contract 13; configuration
// schemas contract annex B; #107 slice 107-h1, D-403). The backend reaches
// the kernel only through `Sysfs`, so that its tests can give it a device
// that is not there. `SysfsTree` reads a directory laid out as the bus's
// devices directory; `system_sysfs()` is the bus itself.
//
// No kernel header is needed: the layout (`iio:deviceN` directories, each
// with a `name` attribute and one `<channel>_raw` attribute per channel) is
// the kernel's documented sysfs ABI.

#include "scada/common/realtime.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::io::iio {

// The bytes one read of a `_raw` attribute takes: a value of 2^53 and its
// sign and newline fit with room to spare; a longer answer is not a value.
inline constexpr std::size_t MAX_RAW_BYTES = 32;

// Every call returns 0 or an errno value; none throws.
class Sysfs {
public:
    Sysfs() = default;
    virtual ~Sysfs() = default;
    Sysfs(const Sysfs&) = delete;
    Sysfs& operator=(const Sysfs&) = delete;
    Sysfs(Sysfs&&) = delete;
    Sysfs& operator=(Sysfs&&) = delete;

    // Main thread, outside the cycle. The kernel's names of the devices'
    // directories (`iio:deviceN`), in any order. ENOENT when the kernel has
    // no IIO bus. Allocates.
    [[nodiscard]] virtual int devices(
        std::vector<std::string>& names) const noexcept = 0;

    // Main thread. The text of the attribute `attribute` of the device
    // `device` (one of `devices`), at most 256 bytes, into `text`.
    // Allocates.
    [[nodiscard]] virtual int read_attribute(
        std::string_view device, std::string_view attribute,
        std::string& text) const noexcept = 0;

    // Main thread. Opens the attribute, read-only and close-on-exec, into
    // `descriptor`.
    [[nodiscard]] virtual int open_attribute(
        std::string_view device, std::string_view attribute,
        int& descriptor) const noexcept = 0;

    // Main thread. Closes a descriptor `open_attribute` gave.
    virtual void close(int descriptor) const noexcept = 0;

    // The scan thread or a helper. One read of the attribute from its
    // start (`pread` at offset 0), which makes the driver take a new value:
    // one system call (DI 13.3), no allocation. `bytes` is set to what was
    // read.
    SCADA_RT [[nodiscard]] virtual int read_value(
        int descriptor, std::span<char> buffer,
        std::size_t& bytes) const noexcept = 0;
};

// A directory laid out as the IIO bus's devices directory: `root` holds
// the devices' directories (or links to them). A device's name is a
// `iio:device` followed by digits; an attribute's name holds only letters,
// digits, `_` and `-` (a differential channel's, `in_voltage1-voltage2`), so
// that no name from a configuration reaches another file.
class SysfsTree final : public Sysfs {
public:
    explicit SysfsTree(std::string root) noexcept;

    [[nodiscard]] int devices(
        std::vector<std::string>& names) const noexcept override;
    [[nodiscard]] int read_attribute(std::string_view device,
                                     std::string_view attribute,
                                     std::string& text) const noexcept override;
    [[nodiscard]] int open_attribute(std::string_view device,
                                     std::string_view attribute,
                                     int& descriptor) const noexcept override;
    void close(int descriptor) const noexcept override;
    SCADA_RT [[nodiscard]] int read_value(
        int descriptor, std::span<char> buffer,
        std::size_t& bytes) const noexcept override;

private:
    std::string root_;
};

// The kernel's IIO bus, `/sys/bus/iio/devices`. One object for the process.
[[nodiscard]] const Sysfs& system_sysfs() noexcept;

// Whether `name` is a device directory's name: `iio:device` and digits.
[[nodiscard]] bool device_name(std::string_view name) noexcept;

// Whether `name` can name an attribute: 1 to 64 letters, digits, `_` and
// `-`.
[[nodiscard]] bool attribute_name(std::string_view name) noexcept;

// The value of a `_raw` attribute's text, the integer the converter gave:
// an optional `-`, 1 to 16 decimal digits, at most 2^53 in magnitude (so
// that the binary64 sample holds it exactly), and an optional newline;
// nothing else; `-0` is 0. Empty for any other text. Outside input. Allocates
// nothing.
SCADA_RT [[nodiscard]] std::optional<double> parse_raw(
    std::span<const char> text) noexcept;

}  // namespace scada::io::iio

#endif  // SCADA_IO_IIO_SYSFS_H
