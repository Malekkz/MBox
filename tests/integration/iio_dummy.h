#ifndef SCADA_TESTS_INTEGRATION_IIO_DUMMY_H
#define SCADA_TESTS_INTEGRATION_IIO_DUMMY_H

// A device of the kernel's IIO dummy driver, iio_dummy, made through configfs
// for one test and removed after it, also when the test is killed (#107
// slice 107-h2, D-403). Needs root, the iio_dummy module and configfs
// mounted at /sys/kernel/config; the test loads and mounts nothing. Its
// inputs are fixed values the driver sets; only sysfs reads are built on
// the pipeline's runners (no buffer, no events).

#include "scada/test/temp_directory.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace scada::test {

class IioDummy {
public:
    // Why no device can be made here; empty if one can: root, and the
    // dummy driver's directory in configfs.
    [[nodiscard]] static std::string unavailable();

    // A device named uniquely for this test, found on the IIO bus. Nothing,
    // with `why`, if the kernel refused or the device did not appear; what
    // was made is removed then.
    [[nodiscard]] static std::optional<IioDummy> create(std::string& why);

    // The device's IIO name, by which a channel names it (`device:`).
    [[nodiscard]] const std::string& name() const { return name_; }

    // The text of the device's `<channel>_raw`, without its newline, as the
    // backend reads it; nothing if it cannot be read.
    [[nodiscard]] std::optional<std::string> raw(
        std::string_view channel) const;

    // Takes the device away (its configfs directory removed) and brings it
    // back under the same name, as a device unplugged and plugged in: while
    // it is away it is not on the IIO bus, and a descriptor held on one of
    // its attributes answers ENODEV; back, it may have another number. False
    // if the kernel refused, or the device did not appear again.
    [[nodiscard]] bool unplug();
    [[nodiscard]] bool plug();

    // Removes the device for good, plugged in or not. True if it is gone; a
    // failure is retried by the cleaner before it is reported.
    [[nodiscard]] bool remove();

private:
    explicit IioDummy(TempDirectory item) : item_(std::move(item)) {}

    TempDirectory item_;
    std::string name_;
    std::string directory_;  // its directory on the bus, iio:deviceN
    bool plugged_ = true;
};

}  // namespace scada::test

#endif  // SCADA_TESTS_INTEGRATION_IIO_DUMMY_H
