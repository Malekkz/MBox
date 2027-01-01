// The `gpio` backend (#107 slices 107-g, D-345, and 107-g3, D-411): the
// chip found by its label, the probe of what the kernel offers, the line
// requests, and the reads and writes of the cycle. A `gpio` channel with an
// output is not run until 107-g3's last slice (describe.cpp).

#include "gpio_backend.h"

#if SCADA_IO_GPIO_V2

#include "gpio_uapi.h"
#include "handover.h"
#include "open_level.h"
#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/transport.h"
#include "scada/io/binding.h"
#include "scada/io/debounce.h"
#include "scada/io/gpio_kernel.h"
#include "scada/io/io_hal.h"

#include <linux/gpio.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace scada::io::detail {

namespace {

using driver::CompiledChannel;
using driver::CompiledDevice;
using driver::CompiledOutput;
using driver::CompiledPoint;
using driver::HalChannelState;
using driver::HalStatus;
using driver::HalWrite;
using driver::HalWriteResult;
using gpio::MAX_ATTRIBUTES;
using gpio::MAX_LINES;
using gpio::MAX_NAME;
// The compile refuses a name of GPIO_NAME_BYTES or more at validation,
// CF-669 (D-387): the same bound as the kernel's field this checks at open.
static_assert(MAX_NAME == GPIO_NAME_BYTES);

constexpr std::string_view CONSUMER = "scada-io";
constexpr std::int64_t NS_PER_US = 1'000;

// The mask of the one line of an output's request.
constexpr std::uint64_t ONLY_LINE = 1;
// A point that is no output line of the channel.
constexpr std::uint32_t NO_OUTPUT = UINT32_MAX;
// No point of the channel.
constexpr std::uint32_t NO_POINT = UINT32_MAX;

// One line request of inputs: its descriptor, the mask of its lines, and each
// line's point by its index within the channel, in the order of the request.
struct Request {
    int descriptor = -1;
    std::uint32_t lines = 0;
    std::uint64_t mask = 0;
    std::uint64_t bits = 0;  // the values of the last read
    std::array<std::uint32_t, MAX_LINES> point{};
};

// A descriptor, a chip's or a line request's, held while the open runs.
class Descriptor {
public:
    explicit Descriptor(const gpio::Kernel& kernel) noexcept
        : kernel_(&kernel) {}
    ~Descriptor() { kernel_->close(descriptor_); }
    Descriptor(const Descriptor&) = delete;
    Descriptor& operator=(const Descriptor&) = delete;
    Descriptor(Descriptor&&) = delete;
    Descriptor& operator=(Descriptor&&) = delete;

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
    std::int64_t debounce_ns = 0;  // the configured duration, for the decode
    std::uint32_t point = 0;
    std::string name;  // the point's, for the records
};

// One output line to request: as Wanted, with the level the request drives
// it at, or none for `hold`, the line as it is (DI 13.4).
struct WantedOutput {
    std::uint32_t offset = 0;
    std::uint64_t flags = 0;  // ACTIVE_LOW and the bias, no direction
    std::optional<bool> level;
    std::uint32_t point = 0;
    std::string name;
};

// The lines the channel wants of the chip.
struct WantedLines {
    std::vector<Wanted> inputs;
    std::vector<WantedOutput> outputs;
};

// A request being built: the uapi struct and each line's point.
struct Building {
    gpio_v2_line_request request{};
    Request lines;
};

// One output line held: its request, of that line alone (DI 13.5), and the
// level it was driven at last; none after a write of unknown result.
struct HeldOutput {
    int descriptor = -1;
    std::optional<bool> level;
};

// The tables of a channel's lines, by the point's index but for the two
// lists of requests.
struct Lines {
    std::vector<Request> requests;
    std::vector<HeldOutput> outputs;
    std::vector<std::uint32_t> output_of;  // a point's place in `outputs`
    std::vector<LineDebounce> debounce;
    std::vector<driver::LineLevel> found;
    bool decodes = false;  // a line is debounced in the decode
};

// What a hand-over's first half made ready for its second (DI 13.5, D-404):
// copies of its own, nothing of either configuration.
struct HandOver {
    std::unique_ptr<Descriptor> chip;
    std::vector<Wanted> wanted;          // every input of the new channel
    std::vector<Building> inputs;        // the input requests to make
    std::vector<WantedOutput> outputs;   // the output lines to request
    std::vector<WantedOutput> in_place;  // those to reconfigure
    std::int64_t scan_period_ns = 0;
    // Where `next` runs (D-407): its `scan` and its chip may differ from
    // the channel's.
    driver::HalPlacement placement;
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

    // Every line, exactly once, and what a hand-over made ready.
    void release() noexcept {
        hand_over_.reset();
        for (const Request& request : lines_.requests) {
            kernel_->close(request.descriptor);
        }
        lines_.requests.clear();
        for (const HeldOutput& output : lines_.outputs) {
            kernel_->close(output.descriptor);
        }
        lines_.outputs.clear();
        std::fill(lines_.output_of.begin(), lines_.output_of.end(), NO_OUTPUT);
    }

    // Takes a request whose lines the kernel granted. May throw
    // std::bad_alloc, after which the caller still holds `request`.
    void add(const Request& request) { lines_.requests.push_back(request); }

    // One debounce in the decode per point of the channel, each passing its
    // samples as they are until `debounce_in_decode` (D-350): sized here, at
    // the open, so that the read never allocates. May throw std::bad_alloc.
    void size_points(std::size_t points) {
        lines_.debounce.assign(points, LineDebounce{});
        lines_.output_of.assign(points, NO_OUTPUT);
        lines_.found.assign(points, driver::LineLevel::NOT_KNOWN);
    }

    // Takes the request of the output line of `point`, one of
    // `size_points`'s. May throw std::bad_alloc, and nothing else, after
    // which the caller still holds it: the place is noted before the
    // descriptor is taken, and `output` gives no place past the last.
    void add_output(std::uint32_t point, const HeldOutput& output) {
        lines_.output_of[point] =
            static_cast<std::uint32_t>(lines_.outputs.size());
        lines_.outputs.push_back(output);
    }

    // The line of `point`, one of `size_points`'s, was found at `high` and is
    // held there.
    void found(std::uint32_t point, bool high) noexcept {
        lines_.found[point] =
            high ? driver::LineLevel::HIGH : driver::LineLevel::LOW;
    }

    // The output line held of `point`, null if it is none.
    SCADA_RT [[nodiscard]] HeldOutput* output(std::uint32_t point) noexcept {
        const std::uint32_t place = point < lines_.output_of.size()
                                        ? lines_.output_of[point]
                                        : NO_OUTPUT;
        return place < lines_.outputs.size() ? &lines_.outputs[place] : nullptr;
    }

    // The point's line is debounced in the decode for `period_ns`, from what
    // its debounce there knew of it before, if anything.
    void debounce_in_decode(std::uint32_t point,
                            std::int64_t period_ns) noexcept {
        if (point < lines_.debounce.size() && period_ns > 0) {
            lines_.debounce[point] =
                lines_.debounce[point].with_period(period_ns);
            lines_.decodes = true;
        }
    }

    [[nodiscard]] const Lines& lines() const noexcept { return lines_; }
    [[nodiscard]] Lines& lines() noexcept { return lines_; }

    // Where the channel runs (D-407): set at the open, and again at a
    // hand-over's second half, from what its first half found of `next`.
    void place(const driver::HalPlacement& placement) noexcept {
        placement_ = placement;
    }
    [[nodiscard]] const driver::HalPlacement& placement() const noexcept {
        return placement_;
    }
    [[nodiscard]] const gpio::Kernel& kernel() const noexcept {
        return *kernel_;
    }

    // A hand-over's first half, all of it ready: every request that `kept`
    // has not is released, `kept` is what the channel holds, and `ready` is
    // for the second half. In place, so that nothing else of the channel
    // changes.
    void keep(Lines&& kept, std::unique_ptr<HandOver> ready) noexcept {
        for (const HeldOutput& output : lines_.outputs) {
            if (!holds(kept.outputs, output.descriptor)) {
                kernel_->close(output.descriptor);
            }
        }
        for (const Request& request : lines_.requests) {
            if (!holds(kept.requests, request.descriptor)) {
                kernel_->close(request.descriptor);
            }
        }
        lines_ = std::move(kept);
        hand_over_ = std::move(ready);
    }
    // Whether the first half was done and the second not.
    [[nodiscard]] bool handing_over() const noexcept {
        return hand_over_ != nullptr;
    }
    // What `keep` was given, once.
    [[nodiscard]] std::unique_ptr<HandOver> take_hand_over() noexcept {
        return std::move(hand_over_);
    }

private:
    template <typename Held>
    [[nodiscard]] static bool holds(const std::vector<Held>& held,
                                    int descriptor) noexcept {
        return std::any_of(held.begin(), held.end(),
                           [descriptor](const Held& each) {
                               return each.descriptor == descriptor;
                           });
    }

    const gpio::Kernel* kernel_;
    Lines lines_;
    std::unique_ptr<HandOver> hand_over_;
    driver::HalPlacement placement_ =
        gpio_placement_of(Scan::AUTO, gpio::Bus::UNKNOWN);
};

GpioOpened failed(std::string reason, std::string points = {}) {
    GpioOpened outcome;
    outcome.status = HalStatus::FAILED;
    outcome.reason = std::move(reason);
    outcome.points = std::move(points);
    return outcome;
}

GpioOpened absent(std::string reason, std::string points = {}) {
    GpioOpened outcome;
    outcome.status = HalStatus::ABSENT;
    outcome.reason = std::move(reason);
    outcome.points = std::move(points);
    return outcome;
}

// A refusal by the configuration on this unit (13.5; #675): no retry can
// help until the configuration or the unit changes.
GpioOpened refused_here(std::string reason, std::string points = {}) {
    GpioOpened outcome;
    outcome.status = HalStatus::REFUSED;
    outcome.reason = std::move(reason);
    outcome.points = std::move(points);
    return outcome;
}

GpioOpened opened() {
    GpioOpened outcome;
    outcome.status = HalStatus::OK;
    return outcome;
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
        case EMFILE:
            return "EMFILE";
        case ENFILE:
            return "ENFILE";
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

// The kernel's flags of a line but its direction (B.2): `active_low` and
// `bias`; a `bias: none` leaves the line's bias as it is.
std::uint64_t line_flags(const PointBinding& binding) noexcept {
    std::uint64_t flags = 0;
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
                     Descriptor& chip, std::string& name, gpiochip_info& info) {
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
        Descriptor candidate(kernel);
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
        return refused_here(std::string(NO_VERSION_2));  // final (#675)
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

// The name of the point of `wanted` that is line `offset`, empty if none.
std::string_view user_of(const WantedLines& wanted,
                         std::uint32_t offset) noexcept {
    for (const Wanted& each : wanted.inputs) {
        if (each.offset == offset) {
            return each.name;
        }
    }
    for (const WantedOutput& each : wanted.outputs) {
        if (each.offset == offset) {
            return each.name;
        }
    }
    return {};
}

// The lines of the channel's enabled devices (3.5), with their offsets on
// the chip; every output without a level yet (`give_levels`).
GpioOpened wanted_lines(ChipLines& chip, const CompiledChannel& channel,
                        WantedLines& wanted) {
    std::uint32_t index = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (std::uint32_t at = 0; at < device.points.size(); ++at) {
            const CompiledPoint& point = device.points[at];
            const std::uint32_t this_point = index++;
            const PointBinding* binding = point_binding(point);
            if (!device.enabled || binding == nullptr || !binding->digital ||
                driver::leaves_line_out(device, at)) {
                continue;
            }
            std::uint32_t offset = 0;
            if (GpioOpened found = resolve(chip, point, *binding, offset);
                found.status != HalStatus::OK) {
                return found;
            }
            if (const std::string_view other = user_of(wanted, offset);
                !other.empty()) {
                return failed("two points are line " + std::to_string(offset) +
                                  " of the chip",
                              std::string(other) + ", " + point.name);
            }
            if (binding->direction == Direction::OUTPUT) {
                wanted.outputs.push_back(
                    WantedOutput{.offset = offset,
                                 .flags = line_flags(*binding),
                                 .level = std::nullopt,
                                 .point = this_point,
                                 .name = point.name});
                continue;
            }
            wanted.inputs.push_back(Wanted{
                .offset = offset,
                .flags = line_flags(*binding) | GPIO_V2_LINE_FLAG_INPUT,
                .debounce_us = static_cast<std::uint32_t>(binding->debounce_ns /
                                                          NS_PER_US),
                .debounce_ns = binding->debounce_ns,
                .point = this_point,
                .name = point.name});
        }
    }
    if (!chip.names_read &&
        !(wanted.inputs.empty() && wanted.outputs.empty())) {
        // The interface's version, asked of one line the channel uses.
        gpio_v2_line_info probe{};
        probe.offset = wanted.inputs.empty() ? wanted.outputs.front().offset
                                             : wanted.inputs.front().offset;
        if (const int error = chip.kernel->line_info(chip.chip, probe);
            error != 0) {
            return line_info_failed(probe.offset, error);
        }
    }
    return opened();
}

// Each output's level for an open of `kind`, by the rule every backend
// shares (`level_at_start`).
void give_levels(const CompiledChannel& channel, driver::OpenKind kind,
                 std::size_t points, WantedLines& wanted) noexcept {
    std::size_t first = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (const CompiledOutput& output : device.outputs) {
            std::size_t index = 0;
            const std::optional<bool> level =
                level_at_start(device, output, kind, first, points, index);
            const auto line =
                std::find_if(wanted.outputs.begin(), wanted.outputs.end(),
                             [index](const WantedOutput& each) {
                                 return each.point == index;
                             });
            if (line != wanted.outputs.end()) {
                line->level = level;
            }
        }
        first += device.points.size();
    }
}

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

// Gives the attribute for `value` to the lines of `mask`. The request has
// room for it (`pack` checked).
void mark(gpio_v2_line_config& config, bool debounce, std::uint64_t value,
          std::uint64_t mask) noexcept {
    if (gpio_v2_line_config_attribute* const slot =
            attribute(config, debounce, value)) {
        slot->mask |= mask;
    }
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
        mark(request.config, false, line.flags, mask);
    }
    if (line.debounce_us != 0) {
        mark(request.config, true, line.debounce_us, mask);
    }
    building.lines.point.at(bit) = line.point;
    building.lines.lines = request.num_lines;
    building.lines.mask |= mask;
}

// Outputs are never in a shared request, one made again at a hand-over
// included (DI 13.5, D-411): a line of theirs is no line for one.
static_assert(
    !std::is_invocable_v<decltype(add_line), Building&, const WantedOutput&>);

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
std::string names_of(const Building& building,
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

// The outcome of a refused line request (D-345); `points` names its points.
// A refused debounce never comes here: the open retries without it
// (D-350), and a refusal of the retry is the retry's own.
GpioOpened refused(int error, std::string points) {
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
            return failed("the lines' settings were refused: EINVAL",
                          std::move(points));
        case ENOTTY:
            return refused_here(std::string(NO_VERSION_2), std::move(points));
        default:
            return failed(
                "the lines could not be requested: " + errno_text(error),
                std::move(points));
    }
}

// Every debounce attribute of `request` set to `period_us`; 0 clears a
// debounce the kernel may have set on the controller before it refused the
// request, and is no change on a controller without one (D-350).
void set_debounces(gpio_v2_line_request& request,
                   std::uint32_t period_us) noexcept {
    for (gpio_v2_line_config_attribute& slot :
         gpio::attributes(request.config).first(request.config.num_attrs)) {
        if (slot.attr.id == GPIO_V2_LINE_ATTR_ID_DEBOUNCE) {
            gpio::set_debounce(slot.attr, period_us);
        }
    }
}

// The debounce attributes of `request` taken out, the others kept in their
// order; the slots freed are zeroed, as the kernel wants of unused room.
void drop_debounces(gpio_v2_line_request& request) noexcept {
    const auto slots = gpio::attributes(request.config);
    std::uint32_t kept = 0;
    for (std::uint32_t each = 0; each < request.config.num_attrs; ++each) {
        if (slots[each].attr.id != GPIO_V2_LINE_ATTR_ID_DEBOUNCE) {
            if (kept != each) {
                slots[kept] = slots[each];
            }
            ++kept;
        }
    }
    for (std::uint32_t each = kept; each < request.config.num_attrs; ++each) {
        slots[each] = gpio_v2_line_config_attribute{};
    }
    request.config.num_attrs = kept;
}

// A duration for a record, in the largest of ms, us and ns that holds it
// whole.
std::string duration_text(std::int64_t duration_ns) {
    constexpr std::int64_t NS_PER_MS = 1'000'000;
    if (duration_ns % NS_PER_MS == 0) {
        return std::to_string(duration_ns / NS_PER_MS) + "ms";
    }
    if (duration_ns % NS_PER_US == 0) {
        return std::to_string(duration_ns / NS_PER_US) + "us";
    }
    return std::to_string(duration_ns) + "ns";
}

// The lines a channel debounces in the decode, gathered over its requests
// for the record (D-350).
struct Decoded {
    std::string points;
    std::string reason;
    std::string each_period;  // "point duration, ..."
    std::int64_t first_ns = 0;
    bool same = true;
    bool below_scan = false;
};

// The kernel refused `first` (EINVAL or ENXIO) for `building`, which asks
// for a debounce: the request again with a debounce of 0 on those lines,
// and on EINVAL to that, with no debounce attribute (the committee's
// change (d) on #524). On OK `building.request` is the request granted and
// `why` says what was asked; otherwise the refusal of the last retry, which
// names no debounce.
int retry_without_debounce(const gpio::Kernel& kernel, int chip,
                           Building& building,
                           const gpio_v2_line_request& asked, int first,
                           std::string& why) {
    gpio_v2_line_request zero = asked;
    set_debounces(zero, 0);
    int error = kernel.request_lines(chip, zero);
    why = errno_text(first);
    if (error == 0) {
        building.request = zero;
        return 0;
    }
    if (error != EINVAL) {
        return error;
    }
    gpio_v2_line_request none = asked;
    drop_debounces(none);
    error = kernel.request_lines(chip, none);
    if (error == 0) {
        building.request = none;
        why += "; a debounce of 0 refused too (EINVAL): asked with none";
    }
    return error;
}

// The lines of `building` that ask for a debounce, now debounced in the
// decode: into `held` and the record.
void note_decoded(const Building& building, const std::vector<Wanted>& wanted,
                  std::int64_t scan_period_ns, GpioChannel& held,
                  std::string_view why, Decoded& decoded) {
    for (std::uint32_t bit = 0; bit < building.request.num_lines; ++bit) {
        const std::uint32_t point = building.lines.point.at(bit);
        const auto line = std::find_if(
            wanted.begin(), wanted.end(),
            [point](const Wanted& each) { return each.point == point; });
        if (line == wanted.end() || line->debounce_us == 0) {
            continue;
        }
        held.debounce_in_decode(point, line->debounce_ns);
        if (!decoded.points.empty()) {
            decoded.points += ", ";
            decoded.each_period += ", ";
        } else {
            decoded.first_ns = line->debounce_ns;
        }
        decoded.points += line->name;
        decoded.each_period +=
            std::string(line->name) + " " + duration_text(line->debounce_ns);
        decoded.same = decoded.same && line->debounce_ns == decoded.first_ns;
        decoded.below_scan =
            decoded.below_scan || line->debounce_ns < scan_period_ns;
    }
    if (decoded.reason.find(why) == std::string::npos) {
        decoded.reason += decoded.reason.empty() ? "" : ", ";
        decoded.reason += why;
    }
}

// `config` drives its one line, with the line's `flags`, at `level`.
void drive(gpio_v2_line_config& config, std::uint64_t flags,
           bool level) noexcept {
    config.flags = flags | GPIO_V2_LINE_FLAG_OUTPUT;
    config.num_attrs = 1;
    gpio_v2_line_config_attribute& slot = gpio::attributes(config).front();
    gpio::set_output_values(slot.attr, level ? ONLY_LINE : 0);
    slot.mask = ONLY_LINE;
}

// The request of `line` alone, into `descriptor`: with a level, as an output
// at it from the request on; without one, as it is, its level then read and
// the line made an output at that level (DI 13.4, CS B.2). An errno value;
// on one, `descriptor` may hold the request, for the caller to close. On 0
// `level_found` is the level read, none for a line given one. The
// kernel refuses a bias of a line given no direction, so a held line gets
// its bias with its direction.
int request_output(const gpio::Kernel& kernel, int chip,
                   const WantedOutput& line, int& descriptor,
                   std::optional<bool>& level_found) noexcept {
    gpio_v2_line_request request{};
    gpio::set_name(request.consumer, CONSUMER);
    gpio::offsets(request).front() = line.offset;
    request.num_lines = 1;
    if (line.level) {
        drive(request.config, line.flags, *line.level);
    } else {
        request.config.flags = line.flags & GPIO_V2_LINE_FLAG_ACTIVE_LOW;
    }
    if (const int error = kernel.request_lines(chip, request); error != 0) {
        return error;
    }
    descriptor = request.fd;
    if (line.level) {
        return 0;
    }
    gpio_v2_line_values found{};
    found.mask = ONLY_LINE;
    if (const int error = kernel.get_values(descriptor, found); error != 0) {
        return error;
    }
    gpio_v2_line_config config{};
    level_found = (found.bits & ONLY_LINE) != 0;
    drive(config, line.flags, *level_found);
    return kernel.set_config(descriptor, config);
}

// The output lines, each in a request of its own (DI 13.5), into `held`:
// the held ones first, since the others move their line, which a refusal
// after them would have done for an open that fails (D-411).
GpioOpened open_outputs(const gpio::Kernel& kernel, int chip,
                        const std::vector<WantedOutput>& outputs,
                        GpioChannel& held) {
    for (const bool driven : {false, true}) {
        for (const WantedOutput& line : outputs) {
            if (line.level.has_value() != driven) {
                continue;
            }
            Descriptor request(kernel);
            int descriptor = -1;
            std::optional<bool> level_found;
            const int error =
                request_output(kernel, chip, line, descriptor, level_found);
            request.take(descriptor);
            if (error != 0) {
                return refused(error, std::string(line.name));
            }
            held.add_output(
                line.point,
                HeldOutput{.descriptor = request.get(),
                           .level = line.level ? line.level : level_found});
            (void)request.release();
            if (level_found) {
                held.found(line.point, *level_found);
            }
        }
    }
    return opened();
}

// The result of a write the kernel answered `error`, not ENODEV. These
// three say that the line was not touched; any other error may have come
// after it was (D-411, the committee's mapping).
SCADA_RT HalWriteResult failed_write(int error) noexcept {
    return error == EPERM || error == EINVAL || error == EBUSY
               ? HalWriteResult::REFUSED
               : HalWriteResult::UNKNOWN;
}

// A channel that serves outputs and needs a helper thread, refused with
// `why` (D-411), whatever a step has marked NOT_REQUESTED: a helper serves
// no output, for want of the rules for a write in flight and at the stop
// (D-355, D-359). A channel of inputs only runs on its helper (D-407).
// REFUSED (#675) when `final`; FAILED when the helper follows only from a
// bus not known because a read of the system file system failed.
GpioOpened outputs_need_the_scan(const CompiledChannel& channel,
                                 std::string_view why, bool final) {
    GpioOpened out =
        final ? refused_here(std::string(why))
              : failed(std::string(why) + "; its bus could not be read");
    const auto device =
        std::find_if(channel.devices.begin(), channel.devices.end(),
                     [](const driver::CompiledDevice& each) {
                         return each.enabled && !each.outputs.empty();
                     });
    out.unserved_output = device->outputs.front().name;
    return out;
}

// What the channel's binding and the kernel allow, before any chip is
// opened.
GpioOpened check_channel(const gpio::Kernel& kernel,
                         const ChannelBinding* binding) {
    // Each is final for the configuration on this unit (#675): REFUSED.
    if (binding == nullptr || binding->backend != Backend::GPIO) {
        return refused_here("not a gpio channel");
    }
    if (binding->chip.size() >= MAX_NAME) {
        return refused_here("the chip label has more than " +
                            std::to_string(MAX_NAME - 1) +
                            " bytes, the kernel's limit");
    }
    switch (kernel.support()) {
        case gpio::Support::NO_GPIO:
            return refused_here("the kernel has no GPIO");
        case gpio::Support::NO_CDEV:
            return refused_here("the kernel's GPIO has no character device");
        case gpio::Support::SOME_WITHOUT_CDEV:
            // A chip being registered lacks its `dev` for a moment.
            return failed(
                "a GPIO chip has no character device yet (being registered?)");
        case gpio::Support::OK:
            break;
    }
    return opened();
}

// The chip of `channel`, opened into `chip`, the lines it wants there,
// each output at its level for an open of `kind`, and where the channel
// runs, `placement`, from its `scan` and its chip's bus (D-407). Requests
// nothing.
GpioOpened find_lines(const gpio::Kernel& kernel,
                      const CompiledChannel& channel, driver::OpenKind kind,
                      Descriptor& chip, WantedLines& wanted,
                      driver::HalPlacement& placement) {
    const ChannelBinding* binding = channel_binding(channel);
    if (GpioOpened checked = check_channel(kernel, binding);
        checked.status != HalStatus::OK) {
        return checked;
    }
    std::string name;
    gpiochip_info info{};
    if (GpioOpened found = find_chip(kernel, binding->chip, chip, name, info);
        found.status != HalStatus::OK) {
        return found;
    }
    // For every `scan`: the thread follows the binding, the call bound the
    // chip's bus.
    bool bus_read = true;
    placement = gpio_placement_of(binding->scan, kernel.bus(name, bus_read));
    if (placement.helper && driver::serves_outputs(channel)) {
        // Final, but for a bus not known because a read failed (#675).
        const bool chosen = binding->scan == Scan::HELPER;
        return outputs_need_the_scan(
            channel,
            chosen ? "scan: helper: a helper thread serves no outputs"
                   : "channel not served on this unit: its chip needs a "
                     "helper",
            chosen || bus_read);
    }
    ChipLines lines{.kernel = &kernel,
                    .chip = chip.get(),
                    .count = info.lines,
                    .names = {},
                    .names_read = false};
    if (GpioOpened found = wanted_lines(lines, channel, wanted);
        found.status != HalStatus::OK) {
        return found;
    }
    give_levels(channel, kind, points_of(channel), wanted);
    return opened();
}

// The input requests `inputs`, whose lines are of `wanted`, made and taken
// into `held`; `decoded` gathers the lines debounced in the decode.
GpioOpened open_inputs(const gpio::Kernel& kernel, int chip,
                       std::vector<Building>& inputs,
                       const std::vector<Wanted>& wanted,
                       std::int64_t scan_period_ns, GpioChannel& held,
                       Decoded& decoded) {
    for (Building& building : inputs) {
        const gpio_v2_line_request asked = building.request;
        int error = kernel.request_lines(chip, building.request);
        std::string why;
        const bool retried =
            (error == EINVAL || error == ENXIO) && debounces(asked);
        if (retried) {
            error = retry_without_debounce(kernel, chip, building, asked, error,
                                           why);
        }
        if (error != 0) {
            return refused(error, names_of(building, wanted));
        }
        Descriptor request(kernel);
        request.take(building.request.fd);
        if (retried) {
            note_decoded(building, wanted, scan_period_ns, held, why, decoded);
        }
        building.lines.descriptor = request.get();
        held.add(building.lines);
        (void)request.release();
    }
    return opened();
}

// OK, with the record of the lines debounced in the decode.
GpioOpened opened_with(Decoded& decoded) {
    GpioOpened outcome = opened();
    outcome.decode_points = std::move(decoded.points);
    outcome.decode_reason = std::move(decoded.reason);
    if (!outcome.decode_points.empty()) {
        outcome.decode_periods = decoded.same ? duration_text(decoded.first_ns)
                                              : std::move(decoded.each_period);
    }
    outcome.decode_below_scan = decoded.below_scan;
    return outcome;
}

GpioOpened open_lines(const gpio::Kernel& kernel,
                      const CompiledChannel& channel, driver::OpenKind kind,
                      std::unique_ptr<HalChannelState>& state) {
    Descriptor chip(kernel);
    WantedLines wanted;
    driver::HalPlacement placement;
    if (GpioOpened found =
            find_lines(kernel, channel, kind, chip, wanted, placement);
        found.status != HalStatus::OK) {
        return found;
    }
    auto held = std::make_unique<GpioChannel>(kernel);
    held->size_points(points_of(channel));
    held->place(placement);
    Decoded decoded;
    // The inputs first: a request of theirs refused then moves no output.
    std::vector<Building> inputs = pack(wanted.inputs);
    if (GpioOpened made = open_inputs(kernel, chip.get(), inputs, wanted.inputs,
                                      channel_binding(channel)->scan_period_ns,
                                      *held, decoded);
        made.status != HalStatus::OK) {
        return made;
    }
    if (GpioOpened made =
            open_outputs(kernel, chip.get(), wanted.outputs, *held);
        made.status != HalStatus::OK) {
        return made;
    }
    state = std::move(held);
    return opened_with(decoded);
}

// By an old point's index, the new point that keeps its line; NO_POINT for
// a line that no new point keeps. Empty when `changes` names an old point
// that is not there, or one twice.
std::vector<std::uint32_t> kept_by(std::span<const driver::LineChange> changes,
                                   std::size_t old_points) {
    std::vector<std::uint32_t> out(old_points, NO_POINT);
    for (std::size_t index = 0; index < changes.size(); ++index) {
        const driver::LineChange& change = changes[index];
        if (change.kind == driver::LineChangeKind::REPLACE) {
            continue;
        }
        if (change.old_point >= out.size() ||
            out[change.old_point] != NO_POINT) {
            return {};
        }
        out[change.old_point] = static_cast<std::uint32_t>(index);
    }
    return out;
}

// Whether `request` holds the lines of `building`, all of them SAME and no
// other: it then stays as it is, its kernel debounce with it.
bool stays(const Request& request, const Building& building,
           std::span<const driver::LineChange> changes) noexcept {
    if (request.lines != building.lines.lines) {
        return false;
    }
    const auto old_points = std::span(request.point).first(request.lines);
    const auto points =
        std::span(building.lines.point).first(building.lines.lines);
    return std::all_of(points.begin(), points.end(), [&](std::uint32_t point) {
        return changes[point].kind == driver::LineChangeKind::SAME &&
               std::find(old_points.begin(), old_points.end(),
                         changes[point].old_point) != old_points.end();
    });
}

// The input requests of `ready.wanted`: one that a request of `held` serves
// as it is goes to `kept`, its points by their new index; the others to
// `ready.inputs`.
void sort_inputs(const Lines& held, std::span<const driver::LineChange> changes,
                 std::span<const std::uint32_t> new_point, Lines& kept,
                 HandOver& ready) {
    for (const Building& building : pack(ready.wanted)) {
        const auto same =
            std::find_if(held.requests.begin(), held.requests.end(),
                         [&](const Request& request) {
                             return stays(request, building, changes);
                         });
        if (same == held.requests.end()) {
            ready.inputs.push_back(building);
            continue;
        }
        Request request = *same;
        for (std::uint32_t& point :
             std::span(request.point).first(request.lines)) {
            point = new_point[point];
        }
        kept.requests.push_back(request);
    }
}

// The output lines of `wanted`: one that is kept goes to `kept`, and to
// `ready.in_place` when its settings change; the others to `ready.outputs`.
GpioOpened sort_outputs(GpioChannel& held, std::vector<WantedOutput> wanted,
                        std::span<const driver::LineChange> changes,
                        Lines& kept, HandOver& ready) {
    for (WantedOutput& line : wanted) {
        const driver::LineChange& change = changes[line.point];
        if (change.kind == driver::LineChangeKind::REPLACE) {
            ready.outputs.push_back(std::move(line));
            continue;
        }
        const HeldOutput* const output = held.output(change.old_point);
        if (output == nullptr) {
            return failed("an output to be kept is not held", line.name);
        }
        if (change.kind == driver::LineChangeKind::RECONFIGURE) {
            if (!output->level) {
                return failed(
                    "the level of an output to be reconfigured is not known",
                    line.name);
            }
            line.level = output->level;
            ready.in_place.push_back(line);
        }
        kept.output_of[line.point] =
            static_cast<std::uint32_t>(kept.outputs.size());
        kept.outputs.push_back(*output);
    }
    return opened();
}

// What the decode's debounces of `held` know, by the new points: that of a
// line whose request stays as it is; that of one whose request is made again
// passes its samples until the kernel refuses its debounce there.
void carry_debounces(const Lines& held,
                     std::span<const driver::LineChange> changes,
                     Lines& kept) noexcept {
    for (std::size_t index = 0; index < changes.size(); ++index) {
        if (changes[index].kind != driver::LineChangeKind::REPLACE) {
            kept.debounce[index] =
                held.debounce[changes[index].old_point].with_period(0);
        }
    }
    for (const Request& request : kept.requests) {
        for (const std::uint32_t point :
             std::span(request.point).first(request.lines)) {
            kept.debounce[point] = held.debounce[changes[point].old_point];
            kept.decodes = kept.decodes || kept.debounce[point].period_ns() > 0;
        }
    }
}

// The first half of a hand-over: all is made ready before the first line is
// released (DI 13.5, D-404).
GpioOpened release_lines(const CompiledChannel& next,
                         std::span<const driver::LineChange> changes,
                         GpioChannel& held) {
    const Lines& lines = held.lines();
    if (held.handing_over() || changes.size() != points_of(next)) {
        return failed("a hand-over out of its order");
    }
    const std::vector<std::uint32_t> new_point =
        kept_by(changes, lines.output_of.size());
    if (new_point.size() != lines.output_of.size()) {
        return failed("a hand-over of a line that is not there");
    }
    auto ready = std::make_unique<HandOver>();
    ready->chip = std::make_unique<Descriptor>(held.kernel());
    WantedLines wanted;
    // A line not kept is requested as at a START (13.5).
    if (GpioOpened found =
            find_lines(held.kernel(), next, driver::OpenKind::START,
                       *ready->chip, wanted, ready->placement);
        found.status != HalStatus::OK) {
        return found;
    }
    ready->scan_period_ns = channel_binding(next)->scan_period_ns;
    ready->wanted = std::move(wanted.inputs);
    Lines kept;
    kept.outputs.reserve(wanted.outputs.size());
    kept.output_of.assign(changes.size(), NO_OUTPUT);
    kept.debounce.assign(changes.size(), LineDebounce{});
    kept.found.assign(changes.size(), driver::LineLevel::NOT_KNOWN);
    sort_inputs(lines, changes, new_point, kept, *ready);
    if (GpioOpened sorted = sort_outputs(held, std::move(wanted.outputs),
                                         changes, kept, *ready);
        sorted.status != HalStatus::OK) {
        return sorted;
    }
    carry_debounces(lines, changes, kept);
    held.keep(std::move(kept), std::move(ready));
    return opened();
}

// The second half: the outputs, those that stay first, and the inputs last.
// On a failure `held` has the lines it kept and those requested so far.
GpioOpened request_released(GpioChannel& held) {
    const std::unique_ptr<HandOver> ready = held.take_hand_over();
    if (ready == nullptr) {
        return failed("a hand-over out of its order");
    }
    // From here the state is `next`'s, in place: on OK the framework places
    // it by this; on a failure it is closed and opened again (D-404).
    held.place(ready->placement);
    const gpio::Kernel& kernel = held.kernel();
    for (const WantedOutput& line : ready->in_place) {
        const HeldOutput* const output = held.output(line.point);
        if (output == nullptr || !line.level) {
            return failed("an output to be reconfigured is not held",
                          line.name);
        }
        gpio_v2_line_config config{};
        drive(config, line.flags, *line.level);
        if (const int error = kernel.set_config(output->descriptor, config);
            error != 0) {
            return refused(error, line.name);
        }
    }
    if (GpioOpened made =
            open_outputs(kernel, ready->chip->get(), ready->outputs, held);
        made.status != HalStatus::OK) {
        return made;
    }
    // Inputs only: `ready->inputs` is made of `Wanted` lines, never of an
    // output's.
    Decoded decoded;
    if (GpioOpened made =
            open_inputs(kernel, ready->chip->get(), ready->inputs,
                        ready->wanted, ready->scan_period_ns, held, decoded);
        made.status != HalStatus::OK) {
        return made;
    }
    return opened_with(decoded);
}

}  // namespace

GpioDescriptors gpio_descriptors(const CompiledChannel& channel) {
    GpioDescriptors out;
    // The input lines in the order `wanted_lines` takes them: their offsets
    // decide nothing in the packing, their flags and debounce periods do.
    std::vector<Wanted> inputs;
    std::uint32_t index = 0;
    for (const CompiledDevice& device : channel.devices) {
        for (std::uint32_t at = 0; at < device.points.size(); ++at) {
            const CompiledPoint& point = device.points[at];
            const std::uint32_t this_point = index++;
            const PointBinding* binding = point_binding(point);
            if (!device.enabled || binding == nullptr || !binding->digital ||
                driver::leaves_line_out(device, at)) {
                continue;
            }
            if (binding->direction == Direction::OUTPUT) {
                ++out.output_lines;
                continue;
            }
            inputs.push_back(Wanted{
                .offset = this_point,
                .flags = line_flags(*binding) | GPIO_V2_LINE_FLAG_INPUT,
                .debounce_us = static_cast<std::uint32_t>(binding->debounce_ns /
                                                          NS_PER_US),
                .debounce_ns = binding->debounce_ns,
                .point = this_point,
                .name = {}});
        }
    }
    out.input_requests = pack(inputs).size();
    out.chip = (out.input_requests + out.output_lines) > 0 ? 1 : 0;
    return out;
}

std::span<const driver::LineLevel> gpio_found(
    const HalChannelState& state) noexcept {
    const auto* const lines = dynamic_cast<const GpioChannel*>(&state);
    return lines != nullptr ? std::span(lines->lines().found)
                            : std::span<const driver::LineLevel>{};
}

driver::HalPlacement gpio_placement_of(Scan scan, gpio::Bus chip) noexcept {
    const bool on_platform = chip == gpio::Bus::PLATFORM;
    driver::HalPlacement placed{
        .helper = !on_platform,
        .call_bound_ns = on_platform ? GPIO_PLATFORM_CALL_BOUND_NS
                                     : GPIO_OFF_PLATFORM_CALL_BOUND_NS,
        .reason = on_platform ? driver::PlacementReason::AUTO_PLATFORM
                              : driver::PlacementReason::AUTO_OFF_PLATFORM,
        .bus = chip};
    switch (scan) {
        case Scan::EVERY_CYCLE:
            // Taken as given (CW-660), on a chip that may sleep too.
            placed.helper = false;
            placed.reason = driver::PlacementReason::SCAN_EXPLICIT;
            break;
        case Scan::HELPER:
            placed.helper = true;
            placed.reason = driver::PlacementReason::HELPER_EXPLICIT;
            break;
        case Scan::AUTO:
            break;
    }
    return placed;
}

driver::HalPlacement gpio_placement(const HalChannelState& state) noexcept {
    if (const auto* lines = dynamic_cast<const GpioChannel*>(&state);
        lines != nullptr) {
        return lines->placement();
    }
    return gpio_placement_of(Scan::AUTO, gpio::Bus::UNKNOWN);
}

GpioOpened gpio_open(const gpio::Kernel& kernel, const CompiledChannel& channel,
                     driver::OpenKind kind,
                     std::unique_ptr<HalChannelState>& state) noexcept {
    try {
        return open_lines(kernel, channel, kind, state);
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

GpioOpened gpio_release(const CompiledChannel& next,
                        std::span<const driver::LineChange> changes,
                        HalChannelState& state) noexcept {
    auto* const held = dynamic_cast<GpioChannel*>(&state);
    try {
        return held != nullptr ? release_lines(next, changes, *held)
                               : failed("not a gpio channel's state");
    } catch (const std::bad_alloc&) {
        return {};  // before the first release; no memory for a reason
    }
}

GpioOpened gpio_reconfigure(HalChannelState& state) noexcept {
    auto* const held = dynamic_cast<GpioChannel*>(&state);
    try {
        return held != nullptr ? request_released(*held)
                               : failed("not a gpio channel's state");
    } catch (const std::bad_alloc&) {
        return {};
    }
}

SCADA_RT HalStatus gpio_read(HalChannelState& state, const driver::Clock& clock,
                             driver::SampleSink& out) noexcept {
    auto* lines = dynamic_cast<GpioChannel*>(&state);
    if (lines == nullptr) {
        return HalStatus::FAILED;
    }
    // Every request first, so that a failed one gives no sample at all.
    for (Request& request : lines->lines().requests) {
        gpio_v2_line_values values{};
        values.mask = request.mask;
        const int error =
            lines->kernel().get_values(request.descriptor, values);
        if (error != 0) {
            // As at the open: the next good sample is taken at once (D-350).
            for (LineDebounce& line : lines->lines().debounce) {
                line.reset();
            }
            // ENODEV: the chip was unplugged; its requests are dead for
            // good, and the framework opens the channel again by its label
            // (DI 13.5, GONE; D-346).
            if (error == ENODEV) {
                return HalStatus::GONE;
            }
            return HalStatus::FAILED;
        }
        request.bits = values.bits;
    }
    // One read of the clock, and only where a line is debounced here.
    const bool decodes = lines->lines().decodes;
    const std::int64_t now_ns = decodes ? clock.monotonic_ns() : 0;
    const std::span<LineDebounce> debounce = lines->lines().debounce;
    for (const Request& request : lines->lines().requests) {
        const std::span<const std::uint32_t> points =
            std::span(request.point).first(request.lines);
        std::uint32_t bit = 0;
        for (const std::uint32_t point : points) {
            bool high = ((request.bits >> bit++) & 1U) != 0;
            if (decodes && point < debounce.size()) {
                high = debounce[point].apply(high, now_ns);
            }
            (void)out.add(point,
                          driver::RawSample{.outcome = driver::Outcome::VALUE,
                                            .raw = driver::raw_bool(high)});
        }
    }
    return HalStatus::OK;
}

SCADA_RT HalStatus gpio_write(HalChannelState& state,
                              std::span<const HalWrite> writes,
                              std::span<HalWriteResult> results) noexcept {
    auto* lines = dynamic_cast<GpioChannel*>(&state);
    if (lines == nullptr || results.size() != writes.size()) {
        return HalStatus::FAILED;
    }
    HalStatus status = HalStatus::OK;
    for (std::size_t each = 0; each < writes.size(); ++each) {
        HeldOutput* const output = lines->output(writes[each].point);
        if (output == nullptr) {
            results[each] = HalWriteResult::REFUSED;
            continue;
        }
        gpio_v2_line_values values{};
        values.mask = ONLY_LINE;
        // The pattern: a list's fixed value and every fail-safe value carry
        // nothing else (8.4).
        values.bits = writes[each].value.pattern & ONLY_LINE;
        const int error =
            lines->kernel().set_values(output->descriptor, values);
        if (error == 0) {
            output->level = values.bits != 0;
            results[each] = HalWriteResult::OK;
            continue;
        }
        if (error == ENODEV) {
            // The chip was unplugged: this write and the rest did not go,
            // those before keep their results (DI 13.5, GONE; D-351).
            std::fill(results.begin() + static_cast<std::ptrdiff_t>(each),
                      results.end(), HalWriteResult::NOT_WRITTEN);
            return HalStatus::GONE;
        }
        // The rest still go: one bad line keeps no other from its safe
        // state. A line whose level is not known fails the call, and so
        // demotes the device (D-344).
        results[each] = failed_write(error);
        if (results[each] == HalWriteResult::UNKNOWN) {
            output->level.reset();
            status = HalStatus::FAILED;
        }
    }
    return status;
}

}  // namespace scada::io::detail

#endif  // SCADA_IO_GPIO_V2
