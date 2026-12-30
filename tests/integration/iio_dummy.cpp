#include "iio_dummy.h"

#include "scada/test/temp_directory.h"

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace scada::test {

namespace {

namespace fs = std::filesystem;

// Where configfs is mounted and the dummy driver makes its devices, and the
// IIO bus (the kernel's iio_dummy documentation and sysfs ABI).
constexpr std::string_view DUMMY_CONFIGFS =
    "/sys/kernel/config/iio/devices/dummy";
constexpr std::string_view IIO_DEVICES = "/sys/bus/iio/devices";

std::optional<std::string> first_line(const fs::path& file) {
    std::ifstream attribute(file);
    std::string value;
    if (!std::getline(attribute, value)) {
        return std::nullopt;
    }
    return value;
}

// The bus directory of the device named `name`; empty if none.
std::string directory_of(std::string_view name) {
    std::error_code error;
    for (fs::directory_iterator each(IIO_DEVICES, error), end;
         !error && each != end; each.increment(error)) {
        if (first_line(each->path() / "name") == std::string(name)) {
            return each->path().filename().string();
        }
    }
    return {};
}

}  // namespace

std::string IioDummy::unavailable() {
    if (::geteuid() != 0) {
        return "the iio_dummy test needs root";
    }
    std::error_code error;
    if (!fs::is_directory(DUMMY_CONFIGFS, error)) {
        return "no " + std::string(DUMMY_CONFIGFS) +
               ": the iio_dummy module is not loaded or configfs is not "
               "mounted";
    }
    return {};
}

std::optional<IioDummy> IioDummy::create(std::string& why) {
    // The driver makes the device in the mkdir itself, named as the
    // directory: unique on the machine (mkdtemp's).
    std::optional<TempDirectory> item =
        TempDirectory::create_in(fs::path(DUMMY_CONFIGFS), "scada-it-",
                                 TempDirectory::Removal::CONFIGFS);
    if (!item.has_value()) {
        why = "no iio_dummy device could be made in configfs";
        return std::nullopt;
    }
    IioDummy dummy(std::move(*item));
    dummy.name_ = dummy.item_.path().filename().string();
    dummy.directory_ = directory_of(dummy.name_);
    if (dummy.directory_.empty()) {
        why = "the iio_dummy device " + dummy.name_ + " is not on the IIO bus";
        return std::nullopt;  // the directory goes with `dummy`
    }
    return dummy;
}

bool IioDummy::unplug() {
    std::error_code error;
    if (!plugged_ || !fs::remove(item_.path(), error)) {
        return false;
    }
    plugged_ = false;
    directory_.clear();
    return true;
}

bool IioDummy::plug() {
    std::error_code error;
    if (plugged_ || !fs::create_directory(item_.path(), error)) {
        return false;
    }
    plugged_ = true;
    directory_ = directory_of(name_);
    return !directory_.empty();
}

bool IioDummy::remove() {
    // The directory is the cleaner's to remove: put it back first.
    if (!plugged_ && !plug()) {
        return false;
    }
    return item_.remove();
}

std::optional<std::string> IioDummy::raw(std::string_view channel) const {
    return first_line(fs::path(IIO_DEVICES) / directory_ /
                      (std::string(channel) + "_raw"));
}

}  // namespace scada::test
