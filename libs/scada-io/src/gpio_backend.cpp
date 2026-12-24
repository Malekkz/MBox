// The `gpio` backend, inputs only (#107 slice 107-g, D-345): the chip found
// by its label, the probe of what the kernel offers, the line requests, and
// the read of the cycle. Outputs come with 107-c2b; until then a `gpio`
// channel with an output is not run (describe.cpp).

#include "gpio_backend.h"

#if SCADA_IO_GPIO_V2

#include "gpio_uapi.h"
#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/io/binding.h"
#include "scada/io/gpio_kernel.h"

#include <linux/gpio.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <iterator>
#include <memory>
#include <new>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::io::detail {

namespace {

using driver::CompiledChannel;
using driver::CompiledDevice;
using driver::CompiledPoint;
using driver::HalChannelState;
using driver::HalStatus;
using gpio::MAX_ATTRIBUTES;
using gpio::MAX_LINES;
using gpio::MAX_NAME;

constexpr std::string_view CONSUMER = "scada-io";
constexpr std::int64_t NS_PER_US = 1'000;

// One line request: its descriptor, the mask of its lines, and each line's
// point by its index within the channel, in the order of the request.
struct Request {
    int descriptor = -1;
    std::uint32_t lines = 0;
    std::uint64_t mask = 0;
    std::uint64_t bits = 0;  // the values of the last read
    std::array<std::uint32_t, MAX_LINES> point{};
};

// A channel's open lines. Its destructor releases every line, so a state
// dropped half-built on a failed open releases what it holds (DI 13.5's
// strong guarantee).
class GpioChannel final : public HalChannelState {
public:
    explicit GpioChannel(const gpio::Kernel& kernel) noexcept
        : kernel_(&kernel) {}
    ~GpioChannel() override { release(); }
    GpioChannel(const GpioChannel&) = delete;
    GpioChannel& operator=(const GpioChannel&) = delete;
    GpioChannel(GpioChannel&&) = delete;
    GpioChannel& operator=(GpioChannel&&) = delete;

    void release() noexcept {
        for (Request& request : requests_) {
            kernel_->close(request.descriptor);
            request.descriptor = -1;
        }
        requests_.clear();
    }

    // Takes a request whose lines the kernel granted. May throw
    // std::bad_alloc, after which the caller still holds `request`.
    void add(const Request& request) { requests_.push_back(request); }

    [[nodiscard]] const gpio::Kernel& kernel() const noexcept {
        return *kernel_;
    }
    [[nodiscard]] std::span<Request> requests() noexcept { return requests_; }

private:
    const gpio::Kernel* kernel_;
    std::vector<Request> requests_;
};

// A chip descriptor held while the open runs.
class Chip {
public:
    explicit Chip(const gpio::Kernel& kernel) noexcept : kernel_(&kernel) {}
    ~Chip() { kernel_->close(descriptor_); }
    Chip(const Chip&) = delete;
    Chip& operator=(const Chip&) = delete;
    Chip(Chip&&) = delete;
    Chip& operator=(Chip&&) = delete;

    [[nodiscard]] int get() const noexcept { return descriptor_; }
    // Holds `descriptor`, closing what it held.
    void take(int descriptor) noexcept {
        kernel_->close(descriptor_);
        descriptor_ = descriptor;
    }
    // Gives up the descriptor without closing it.
    [[nodiscard]] int release() noexcept {
        return std::exchange(descriptor_, -1);
    }

private:
    const gpio::Kernel* kernel_;
    int descriptor_ = -1;
};

// One input line to request: its offset, its flags and debounce, and its
// point.
struct Wanted {
    std::uint32_t offset = 0;
    std::uint64_t flags = 0;
    std::uint32_t debounce_us = 0;
    std::uint32_t point = 0;
    std::string_view name;  // the point's, for the records
};

GpioOpened failed(std::string reason, std::string points = {}) {
    return {.status = HalStatus::FAILED,
            .reason = std::move(reason),
            .points = std::move(points)};
}

GpioOpened absent(std::string reason, std::string points = {}) {
    return {.status = HalStatus::ABSENT,
            .reason = std::move(reason),
            .points = std::move(points)};
}

GpioOpened opened() {
    return {.status = HalStatus::OK, .reason = {}, .points = {}};
}

// The errno values a record names; others by number.
std::string errno_text(int number) {
    switch (number) {
        case EACCES:
            return "EACCES";
        case EBUSY:
            return "EBUSY";
        case EINVAL:
            return "EINVAL";
        case EIO:
            return "EIO";
        case ENODEV:
            return "ENODEV";
        case ENOENT:
            return "ENOENT";
        case ENOMEM:
            return "ENOMEM";
        case ENOTTY:
            return "ENOTTY";
        case ENXIO:
            return "ENXIO";
        case EPERM:
            return "EPERM";
        default:
            return "errno " + std::to_string(number);
    }
}

// The kernel's flags for an input line (B.2): `active_low` and `bias`; a
// `bias: none` leaves the line's bias as it is.
std::uint64_t input_flags(const PointBinding& binding) noexcept {
    std::uint64_t flags = GPIO_V2_LINE_FLAG_INPUT;
    if (binding.active_low) {
        flags |= GPIO_V2_LINE_FLAG_ACTIVE_LOW;
    }
    if (binding.bias == Bias::PULL_UP) {
        flags |= GPIO_V2_LINE_FLAG_BIAS_PULL_UP;
    } else if (binding.bias == Bias::PULL_DOWN) {
        flags |= GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN;
    }
    return flags;
}

// The chip labelled `label`, opened into `chip`. ABSENT when no chip has the
// label; FAILED when two have it, or when a chip could not be opened or
// asked and none matched (it might have been the one).
GpioOpened find_chip(const gpio::Kernel& kernel, std::string_view label,
                     Chip& chip, std::string& name, gpiochip_info& info) {
    std::vector<std::string> names;
    if (const int error = kernel.chips(names); error != 0) {
        return failed("the GPIO chips could not be listed: " +
                      errno_text(error));
    }
    std::sort(names.begin(), names.end());
    std::string unreadable;
    for (const std::string& each : names) {
        int descriptor = -1;
        int error = kernel.open_chip(each, descriptor);
        Chip candidate(kernel);
        if (error == 0) {
            candidate.take(descriptor);
            error = kernel.chip_info(candidate.get(), info);
        }
        if (error != 0) {
            if (unreadable.empty()) {
                unreadable = each;
                unreadable += ": ";
                unreadable += errno_text(error);
            }
            continue;
        }
        if (gpio::name_of(info.label) != label) {
            continue;
        }
        if (chip.get() >= 0) {
            std::string both = "two chips are labelled ";
            both += label;
            both += ": ";
            both += name;
            both += " and ";
            both += each;
            return failed(std::move(both));
        }
        chip.take(candidate.release());
        name = each;
    }
    if (chip.get() < 0) {
        if (!unreadable.empty()) {
            return failed("no chip labelled " + std::string(label) +
                          " found; " + unreadable);
        }
        return absent("no GPIO chip is labelled " + std::string(label));
    }
    // The info of the chip taken, read again: the loop went on past it.
    if (const int error = kernel.chip_info(chip.get(), info); error != 0) {
        return failed(name + " could not be read: " + errno_text(error));
    }
    return opened();
}

// The kernel's answer to a line-info call that the version 2 interface
// does not know.
bool not_version_2(int error) noexcept {
    return error == ENOTTY || error == EINVAL;
}

constexpr std::string_view NO_VERSION_2 =
    "the kernel's GPIO character device has no version 2 (Linux 5.10 or "
    "later)";

GpioOpened line_info_failed(std::uint32_t offset, int error) {
    if (not_version_2(error)) {
        return failed(std::string(NO_VERSION_2));
    }
    return failed("line " + std::to_string(offset) +
                  " could not be read: " + errno_text(error));
}

// Each line's name on the chip, by offset.
GpioOpened line_names(const gpio::Kernel& kernel, int chip, std::uint32_t lines,
                      std::vector<std::string>& names) {
    names.reserve(lines);
    for (std::uint32_t offset = 0; offset < lines; ++offset) {
        gpio_v2_line_info info{};
        info.offset = offset;
        if (const int error = kernel.line_info(chip, info); error != 0) {
            return line_info_failed(offset, error);
        }
        names.emplace_back(gpio::name_of(info.name));
    }
    return opened();
}

// The chip's lines and their names, read once, at the first point that
// names its line.
struct ChipLines {
    const gpio::Kernel* kernel = nullptr;
    int chip = -1;
    std::uint32_t count = 0;
    std::vector<std::string> names;
    bool names_read = false;
};

// The offset of `binding`'s line on the chip, into `offset`.
GpioOpened resolve(ChipLines& chip, const CompiledPoint& point,
                   const PointBinding& binding, std::uint32_t& offset) {
    if (binding.line_name.empty()) {
        if (binding.line_offset >= chip.count) {
            return absent("line " + std::to_string(binding.line_offset) +
                              " is not on the chip, which has " +
                              std::to_string(chip.count) + " lines",
                          point.name);
        }
        offset = binding.line_offset;
        return opened();
    }
    if (binding.line_name.size() >= MAX_NAME) {
        return failed("a line name has more than " +
                          std::to_string(MAX_NAME - 1) +
                          " bytes, the kernel's limit",
                      point.name);
    }
    if (!chip.names_read) {
        if (GpioOpened read =
                line_names(*chip.kernel, chip.chip, chip.count, chip.names);
            read.status != HalStatus::OK) {
            return read;
        }
        chip.names_read = true;
    }
    const auto first =
        std::find(chip.names.begin(), chip.names.end(), binding.line_name);
    if (first == chip.names.end()) {
        return absent("no line " + binding.line_name + " on the chip",
                      point.name);
    }
    if (std::find(std::next(first), chip.names.end(), binding.line_name) !=
        chip.names.end()) {
        return failed("two lines of the chip are named " + binding.line_name,
                      point.name);
    }
    offset = static_cast<std::uint32_t>(first - chip.names.begin());
    return opened();
}

// The input lines of the channel's enabled devices (3.5), with their
// offsets on the chip.
GpioOpened wanted_lines(ChipLines& chip, const CompiledChannel& channel,
                        std::vector<Wanted>& wanted) {
    std::uint32_t index = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledPoint& point : device.points) {
            const std::uint32_t this_point = index++;
            const PointBinding* binding = point_binding(point);
            if (!device.enabled || binding == nullptr || !binding->digital ||
                binding->direction != Direction::INPUT) {
                continue;
            }
            Wanted line{.offset = 0,
                        .flags = input_flags(*binding),
                        .debounce_us = static_cast<std::uint32_t>(
                            binding->debounce_ns / NS_PER_US),
                        .point = this_point,
                        .name = point.name};
            if (GpioOpened found = resolve(chip, point, *binding, line.offset);
                found.status != HalStatus::OK) {
                return found;
            }
            const auto other = std::find_if(
                wanted.begin(), wanted.end(), [&line](const Wanted& each) {
                    return each.offset == line.offset;
                });
            if (other != wanted.end()) {
                return failed("two points are line " +
                                  std::to_string(line.offset) + " of the chip",
                              std::string(other->name) + ", " + point.name);
            }
            wanted.push_back(line);
        }
    }
    if (!wanted.empty() && !chip.names_read) {
        // The interface's version, asked of one line the channel uses.
        gpio_v2_line_info probe{};
        probe.offset = wanted.front().offset;
        if (const int error = chip.kernel->line_info(chip.chip, probe);
            error != 0) {
            return line_info_failed(probe.offset, error);
        }
    }
    return opened();
}

// A request being built: the uapi struct and each line's point.
struct Building {
    gpio_v2_line_request request{};
    Request lines;
};

// Whether `slot` is the attribute `flags` (`debounce` false) or the
// debounce period `value` (`debounce` true).
bool same_attribute(const gpio_v2_line_config_attribute& slot, bool debounce,
                    std::uint64_t value) noexcept {
    if (debounce) {
        return slot.attr.id == GPIO_V2_LINE_ATTR_ID_DEBOUNCE &&
               gpio::debounce_of(slot.attr) == value;
    }
    return slot.attr.id == GPIO_V2_LINE_ATTR_ID_FLAGS &&
           gpio::flags_of(slot.attr) == value;
}

// The attribute of `config` for the flags or debounce period `value`; null
// if it has none.
gpio_v2_line_config_attribute* find_attribute(gpio_v2_line_config& config,
                                              bool debounce,
                                              std::uint64_t value) noexcept {
    const auto used = gpio::attributes(config).first(config.num_attrs);
    const auto found =
        std::find_if(used.begin(), used.end(), [&](const auto& slot) {
            return same_attribute(slot, debounce, value);
        });
    return found != used.end() ? &*found : nullptr;
}

// As find_attribute, adding the attribute when it is new; null when the
// request has no room for it.
gpio_v2_line_config_attribute* attribute(gpio_v2_line_config& config,
                                         bool debounce,
                                         std::uint64_t value) noexcept {
    if (gpio_v2_line_config_attribute* found =
            find_attribute(config, debounce, value)) {
        return found;
    }
    if (config.num_attrs >= MAX_ATTRIBUTES) {
        return nullptr;
    }
    gpio_v2_line_config_attribute& slot =
        gpio::attributes(config)[config.num_attrs++];
    if (debounce) {
        gpio::set_debounce(slot.attr, static_cast<std::uint32_t>(value));
    } else {
        gpio::set_flags(slot.attr, value);
    }
    return &slot;
}

// How many attributes `line` adds to `request`.
std::uint32_t added_attributes(gpio_v2_line_request& request,
                               const Wanted& line) noexcept {
    std::uint32_t added = 0;
    if (request.num_lines > 0 && line.flags != request.config.flags &&
        find_attribute(request.config, false, line.flags) == nullptr) {
        ++added;
    }
    if (line.debounce_us != 0 &&
        find_attribute(request.config, true, line.debounce_us) == nullptr) {
        ++added;
    }
    return added;
}

// Adds `line` to `building` as its next line. The request has room
// (`pack` checked it).
void add_line(Building& building, const Wanted& line) noexcept {
    gpio_v2_line_request& request = building.request;
    const std::uint32_t bit = request.num_lines++;
    const std::uint64_t mask = std::uint64_t{1} << bit;
    gpio::offsets(request)[bit] = line.offset;
    if (bit == 0) {
        request.config.flags = line.flags;
    } else if (line.flags != request.config.flags) {
        attribute(request.config, false, line.flags)->mask |= mask;
    }
    if (line.debounce_us != 0) {
        attribute(request.config, true, line.debounce_us)->mask |= mask;
    }
    building.lines.point.at(bit) = line.point;
    building.lines.lines = request.num_lines;
    building.lines.mask |= mask;
}

// The requests for `wanted`: in order, each with at most 64 lines and 10
// attributes (D-345).
std::vector<Building> pack(const std::vector<Wanted>& wanted) {
    std::vector<Building> out;
    for (const Wanted& line : wanted) {
        if (out.empty() || out.back().request.num_lines >= MAX_LINES ||
            out.back().request.config.num_attrs +
                    added_attributes(out.back().request, line) >
                MAX_ATTRIBUTES) {
            Building fresh;
            gpio::set_name(fresh.request.consumer, CONSUMER);
            out.push_back(fresh);
        }
        add_line(out.back(), line);
    }
    return out;
}

// The points of a request, for the record.
std::string points_of(const Building& building,
                      const std::vector<Wanted>& wanted) {
    std::string text;
    for (std::uint32_t bit = 0; bit < building.request.num_lines; ++bit) {
        for (const Wanted& line : wanted) {
            if (line.point == building.lines.point.at(bit)) {
                text += text.empty() ? "" : ", ";
                text += line.name;
            }
        }
    }
    return text;
}

// Whether `request` asks for a debounce period.
bool debounces(const gpio_v2_line_request& request) {
    const auto used =
        gpio::attributes(request.config).first(request.config.num_attrs);
    return std::any_of(used.begin(), used.end(), [](const auto& slot) {
        return slot.attr.id == GPIO_V2_LINE_ATTR_ID_DEBOUNCE;
    });
}

// The reason for a refused debounce, `why` naming the errno and its cause.
// It stays under a field's 96 bytes.
std::string no_debounce(std::string_view why) {
    return "debounce refused: " + std::string(why) +
           "; no decode debounce yet (#524)";
}

// The outcome of a refused line request (D-345); `points` names its points.
// ENXIO with a debounce is a controller whose lines give the kernel no
// interrupt, which its own debounce needs.
GpioOpened refused(int error, bool debounced, std::string points) {
    if (error == ENXIO && debounced) {
        return failed(no_debounce("ENXIO (no interrupt for it)"),
                      std::move(points));
    }
    switch (error) {
        case ENOENT:
        case ENODEV:
            return absent(
                "the chip went away while the lines were "
                "requested: " +
                    errno_text(error),
                std::move(points));
        case EBUSY:
            return failed("a line is in use by another consumer",
                          std::move(points));
        case EPERM:
        case EACCES:
            return failed(
                "the lines may not be requested: " + errno_text(error) +
                    " (the device's group or permissions)",
                std::move(points));
        case EINVAL:
            // Not a bias: the kernel ignores a pull-up or pull-down the
            // controller cannot set, and grants the request (D-345).
            return failed(
                no_debounce("EINVAL (an unsupported bias is ignored)"),
                std::move(points));
        case ENOTTY:
            return failed(std::string(NO_VERSION_2), std::move(points));
        default:
            return failed(
                "the lines could not be requested: " + errno_text(error),
                std::move(points));
    }
}

// What the channel's binding and the kernel allow, before any chip is
// opened.
GpioOpened check_channel(const gpio::Kernel& kernel,
                         const ChannelBinding* binding) {
    if (binding == nullptr || binding->backend != Backend::GPIO) {
        return failed("not a gpio channel");
    }
    if (binding->scan == Scan::HELPER) {
        return failed(
            "scan: helper needs a helper thread, not in this build yet (DI "
            "13.1)");
    }
    if (binding->chip.size() >= MAX_NAME) {
        return failed("the chip label has more than " +
                      std::to_string(MAX_NAME - 1) +
                      " bytes, the kernel's limit");
    }
    switch (kernel.support()) {
        case gpio::Support::NO_GPIO:
            return failed("the kernel has no GPIO");
        case gpio::Support::NO_CDEV:
            return failed("the kernel's GPIO has no character device");
        case gpio::Support::OK:
            break;
    }
    return opened();
}

GpioOpened open_lines(const gpio::Kernel& kernel,
                      const CompiledChannel& channel,
                      std::unique_ptr<HalChannelState>& state) {
    const ChannelBinding* binding = channel_binding(channel);
    if (GpioOpened checked = check_channel(kernel, binding);
        checked.status != HalStatus::OK) {
        return checked;
    }
    Chip chip(kernel);
    std::string name;
    gpiochip_info info{};
    if (GpioOpened found = find_chip(kernel, binding->chip, chip, name, info);
        found.status != HalStatus::OK) {
        return found;
    }
    if (binding->scan == Scan::AUTO &&
        kernel.placement(name) != gpio::Placement::PLATFORM) {
        return failed(name +
                      " is not memory-mapped, or its bus is unknown: it "
                      "needs a helper thread (DI 13.1)");
    }
    ChipLines lines{.kernel = &kernel,
                    .chip = chip.get(),
                    .count = info.lines,
                    .names = {},
                    .names_read = false};
    std::vector<Wanted> wanted;
    if (GpioOpened found = wanted_lines(lines, channel, wanted);
        found.status != HalStatus::OK) {
        return found;
    }
    auto held = std::make_unique<GpioChannel>(kernel);
    for (Building& building : pack(wanted)) {
        if (const int error =
                kernel.request_lines(chip.get(), building.request);
            error != 0) {
            return refused(error, debounces(building.request),
                           points_of(building, wanted));
        }
        building.lines.descriptor = building.request.fd;
        try {
            held->add(building.lines);
        } catch (const std::bad_alloc&) {
            kernel.close(building.lines.descriptor);
            throw;
        }
    }
    state = std::move(held);
    return opened();
}

}  // namespace

GpioOpened gpio_open(const gpio::Kernel& kernel, const CompiledChannel& channel,
                     std::unique_ptr<HalChannelState>& state) noexcept {
    try {
        return open_lines(kernel, channel, state);
    } catch (const std::bad_alloc&) {
        // A state half built released its lines with its destructor; the
        // reason is empty, as no memory is left to write it.
        return {};
    }
}

void gpio_close(HalChannelState& state) noexcept {
    if (auto* lines = dynamic_cast<GpioChannel*>(&state); lines != nullptr) {
        lines->release();
    }
}

SCADA_RT HalStatus gpio_read(HalChannelState& state,
                             driver::SampleSink& out) noexcept {
    auto* lines = dynamic_cast<GpioChannel*>(&state);
    if (lines == nullptr) {
        return HalStatus::FAILED;
    }
    // Every request first, so that a failed one gives no sample at all.
    for (Request& request : lines->requests()) {
        gpio_v2_line_values values{};
        values.mask = request.mask;
        if (lines->kernel().get_values(request.descriptor, values) != 0) {
            return HalStatus::FAILED;
        }
        request.bits = values.bits;
    }
    for (const Request& request : lines->requests()) {
        const std::span<const std::uint32_t> points =
            std::span(request.point).first(request.lines);
        std::uint32_t bit = 0;
        for (const std::uint32_t point : points) {
            const bool high = ((request.bits >> bit++) & 1U) != 0;
            (void)out.add(point,
                          driver::RawSample{.outcome = driver::Outcome::VALUE,
                                            .raw = driver::raw_bool(high)});
        }
    }
    return HalStatus::OK;
}

}  // namespace scada::io::detail

#endif  // SCADA_IO_GPIO_V2
