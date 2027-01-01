// The bus a GPIO chip sits on, read from the system file system (DI 13.1;
// #107 slice 107-f3, D-407): `gpio::chip_bus` on trees built in a
// temporary directory in the shape the kernel gives `/sys`, since no test
// machine has a chip off the platform bus (gpio-sim's chips are platform
// devices).

#include "scada/io/gpio_kernel.h"
#include "scada/test/temp_directory.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>

namespace scada::io {
namespace {

namespace fs = std::filesystem;
using gpio::Bus;

class ChipPlacement : public ::testing::Test {
protected:
    void SetUp() override {
        if (!temp_.has_value()) {
            FAIL() << "no temporary directory";
        }
        root_ = temp_.value().path();
        fs::create_directories(root_ / "bus" / "gpio" / "devices");
        fs::create_directories(root_ / "bus" / "platform");
        fs::create_directories(root_ / "bus" / "i2c");
        fs::create_directories(root_ / "class" / "spi_master");
        fs::create_directories(root_ / "bus" / "spi");
        fs::create_directories(root_ / "bus" / "usb");
        fs::create_directories(root_ / "bus" / "mdio_bus");
    }

    // The device directory `devices/<path>`, made with its parents.
    fs::path device(std::string_view path) {
        const fs::path made = root_ / "devices" / path;
        fs::create_directories(made);
        return made;
    }

    // The device `devices/<path>` on `bus` (a link `subsystem` to
    // `<root>/<bus>`, as the kernel's relative link resolves).
    void on_bus(std::string_view path, std::string_view bus) {
        const fs::path made = device(path);
        fs::create_directory_symlink(root_ / bus, made / "subsystem");
    }

    // The chip `name` at `devices/<path>/<name>`, on the `gpio` bus, and
    // its link under `bus/gpio/devices`, relative as the kernel's is.
    void chip(std::string_view path, std::string_view name) {
        const fs::path made =
            device(std::string(path) + "/" + std::string(name));
        fs::create_directory_symlink(root_ / "bus" / "gpio",
                                     made / "subsystem");
        const fs::path link = root_ / "bus" / "gpio" / "devices" / name;
        fs::create_directory_symlink(fs::relative(made, link.parent_path()),
                                     link);
    }

    [[nodiscard]] Bus bus(std::string_view name) const {
        return gpio::chip_bus(root_.string(), name);
    }
    // Whether the tree could be read for `name` (#675).
    [[nodiscard]] bool read(std::string_view name) const {
        bool was_read = false;
        (void)gpio::chip_bus(root_.string(), name, was_read);
        return was_read;
    }

    [[nodiscard]] const fs::path& root() const { return root_; }

private:
    std::optional<test::TempDirectory> temp_ =
        test::TempDirectory::create("scada-io-sysfs-");
    fs::path root_;
};

// A memory-mapped controller: every device above the chip is a platform
// device.
TEST_F(ChipPlacement, EveryDeviceAboveOnThePlatformBus) {
    on_bus("platform/soc", "bus/platform");
    on_bus("platform/soc/gpio.1", "bus/platform");
    chip("platform/soc/gpio.1", "gpiochip0");
    EXPECT_EQ(bus("gpiochip0"), Bus::PLATFORM);
}

// An I2C expander: its own device and its adapter are on the `i2c` bus,
// under a platform controller.
TEST_F(ChipPlacement, AnExpanderOnI2c) {
    on_bus("platform/soc", "bus/platform");
    on_bus("platform/soc/i2c.0", "bus/platform");
    on_bus("platform/soc/i2c.0/i2c-1", "bus/i2c");
    on_bus("platform/soc/i2c.0/i2c-1/1-0020", "bus/i2c");
    chip("platform/soc/i2c.0/i2c-1/1-0020", "gpiochip3");
    EXPECT_EQ(bus("gpiochip3"), Bus::I2C);
}

// Off the platform two levels up: the chip's parent is a platform device
// (a multi-function device's cell), its grandparent an SPI controller's
// class device.
TEST_F(ChipPlacement, AnotherBusTwoLevelsUp) {
    on_bus("platform/spi.0", "bus/platform");
    on_bus("platform/spi.0/spi_master/spi0", "class/spi_master");
    on_bus("platform/spi.0/spi_master/spi0/mfd.0", "bus/platform");
    chip("platform/spi.0/spi_master/spi0/mfd.0", "gpiochip4");
    EXPECT_EQ(bus("gpiochip4"), Bus::SPI);
}

// An expander on an SPI device, on a USB interface, and on a bus of
// another kind: the first device off the platform names the bus.
TEST_F(ChipPlacement, EachBusIsNamed) {
    on_bus("platform/spi.1", "bus/platform");
    on_bus("platform/spi.1/spi1.0", "bus/spi");
    chip("platform/spi.1/spi1.0", "gpiochip11");
    EXPECT_EQ(bus("gpiochip11"), Bus::SPI);
    on_bus("pci0000:00/usb1", "bus/usb");
    on_bus("pci0000:00/usb1/1-1", "bus/usb");
    on_bus("pci0000:00/usb1/1-1/1-1:1.0", "bus/usb");
    chip("pci0000:00/usb1/1-1/1-1:1.0", "gpiochip12");
    EXPECT_EQ(bus("gpiochip12"), Bus::USB);
    on_bus("platform/mdio.0", "bus/platform");
    on_bus("platform/mdio.0/phy0", "bus/mdio_bus");
    chip("platform/mdio.0/phy0", "gpiochip13");
    EXPECT_EQ(bus("gpiochip13"), Bus::OTHER);
}

// A directory with no `subsystem`, or one that is not a link, is no device
// of a bus and is passed over.
TEST_F(ChipPlacement, DirectoriesWithoutABusArePassedOver) {
    on_bus("platform/soc", "bus/platform");
    device("platform/soc/group");
    std::ofstream(root() / "devices" / "platform" / "soc" / "group" /
                  "subsystem")
        << "not a link\n";
    chip("platform/soc/group", "gpiochip5");
    EXPECT_EQ(bus("gpiochip5"), Bus::PLATFORM);
}

// The walk ends below `devices`: what that directory says is not read.
TEST_F(ChipPlacement, TheWalkEndsBelowTheDevicesDirectory) {
    fs::create_directories(root() / "devices");
    fs::create_directory_symlink(root() / "bus" / "i2c",
                                 root() / "devices" / "subsystem");
    on_bus("platform/soc", "bus/platform");
    chip("platform/soc", "gpiochip6");
    EXPECT_EQ(bus("gpiochip6"), Bus::PLATFORM);
}

// No device above the chip has a bus: where it sits is not known, and it
// was read so: final (#675).
TEST_F(ChipPlacement, NoBusAboveIsUnknown) {
    device("virtual/gpio");
    chip("virtual/gpio", "gpiochip7");
    EXPECT_EQ(bus("gpiochip7"), Bus::UNKNOWN);
    EXPECT_TRUE(read("gpiochip7"));
}

// A link that cannot be followed is a failed read, which a retry may get
// past (#675); a bus read is read.
TEST_F(ChipPlacement, ALinkThatCannotBeFollowedIsNotRead) {
    on_bus("platform/soc", "bus/platform");
    chip("platform/soc", "gpiochip8");
    EXPECT_TRUE(read("gpiochip8"));
    EXPECT_FALSE(read("gpiochip9"));  // no link
    fs::create_directory_symlink(
        root() / "devices" / "gone",
        root() / "bus" / "gpio" / "devices" / "gpiochip10");
    EXPECT_FALSE(read("gpiochip10"));
}

// A chip whose device is not under `devices` is not placed, whatever the
// directories above it say: the walk does not go on up to `/`.
TEST_F(ChipPlacement, AChipOutsideTheDevicesDirectoryIsUnknown) {
    const fs::path outside = root() / "elsewhere" / "soc";
    fs::create_directories(outside / "gpiochip11");
    fs::create_directory_symlink(root() / "bus" / "platform",
                                 outside / "subsystem");
    fs::create_directory_symlink(root() / "bus" / "gpio",
                                 outside / "gpiochip11" / "subsystem");
    const fs::path link = root() / "bus" / "gpio" / "devices" / "gpiochip11";
    fs::create_directory_symlink(
        fs::relative(outside / "gpiochip11", link.parent_path()), link);
    EXPECT_EQ(bus("gpiochip11"), Bus::UNKNOWN);
}

// No link for the chip, a link that leads nowhere, and a name that is not
// a chip's: not known.
TEST_F(ChipPlacement, WhatCannotBeFollowedIsUnknown) {
    on_bus("platform/soc", "bus/platform");
    chip("platform/soc", "gpiochip8");
    EXPECT_EQ(bus("gpiochip9"), Bus::UNKNOWN);
    fs::create_directory_symlink(
        root() / "devices" / "gone",
        root() / "bus" / "gpio" / "devices" / "gpiochip10");
    EXPECT_EQ(bus("gpiochip10"), Bus::UNKNOWN);
    EXPECT_EQ(bus("spidev0"), Bus::UNKNOWN);
    EXPECT_EQ(bus("gpiochip"), Bus::UNKNOWN);
    EXPECT_EQ(bus("gpiochip8/.."), Bus::UNKNOWN);
}

}  // namespace
}  // namespace scada::io
