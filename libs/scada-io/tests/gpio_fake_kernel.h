#ifndef SCADA_IO_TESTS_GPIO_FAKE_KERNEL_H
#define SCADA_IO_TESTS_GPIO_FAKE_KERNEL_H

// A kernel with GPIO chips that are not there, for the `gpio` backend's
// tests (#107 slice 107-g, D-345): this container and the test runners
// have no GPIO chip. It answers the calls of `scada/io/gpio_kernel.h` as the
// kernel's version 2 interface does, keeps every request it was given, and
// fails a call when a test says so. Descriptors are numbers of its own,
// never real ones.

#include "gpio_uapi.h"
#include "scada/common/realtime.h"
#include "scada/io/gpio_kernel.h"

#include <linux/gpio.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::io::test {

struct FakeLine {
    std::string name;
    bool high = false;  // the level the read gives, after `active_low`
    bool used = false;  // held by another consumer: EBUSY
    // Whether the kernel can debounce the line (in the controller, or in
    // software on its interrupt). A request that asks one of a line that
    // cannot is refused with `FakeKernel::no_debounce_error` when the
    // request reaches it, after the lines before it got theirs (#524).
    bool can_debounce = true;
    // The direction, and what drives the line when it is an output: the
    // physical level, before `active_low`. As the kernel has them, both are
    // the controller's and outlive a request.
    bool output = false;
    bool driven = false;
    // Where the line falls when it is released: a controller need not keep
    // a level (CS B.1), and gpio-sim does not.
    bool pull = false;
    // The error of a `set values` or a `set config` that reaches the line.
    int set_error = 0;
    int config_error = 0;
};

// One thing the kernel did to a line, in order.
struct FakeEvent {
    enum class Kind : std::uint8_t { REQUESTED, CONFIGURED, SET, RELEASED };
    Kind kind = Kind::REQUESTED;
    std::uint32_t offset = 0;
    // The physical level the line is driven at after it; none for a line
    // that is no output.
    std::optional<bool> driven;

    friend bool operator==(const FakeEvent&, const FakeEvent&) = default;
};

struct FakeChip {
    std::string device;  // `gpiochipN`
    std::string label;
    std::vector<FakeLine> lines;
    gpio::Bus bus = gpio::Bus::PLATFORM;
    int open_error = 0;
    int info_error = 0;
};

// NOLINTBEGIN(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes): a test's model, set and read by the test
class FakeKernel final : public gpio::Kernel {
public:
    // The chip `label` with `count` lines named `name<offset>`.
    FakeChip& add_chip(std::string device, std::string label,
                       std::uint32_t count) {
        FakeChip chip{.device = std::move(device),
                      .label = std::move(label),
                      .lines = {}};
        for (std::uint32_t offset = 0; offset < count; ++offset) {
            chip.lines.push_back(
                FakeLine{.name = "line" + std::to_string(offset)});
        }
        chip_model.push_back(std::move(chip));
        return chip_model.back();
    }

    [[nodiscard]] gpio::Support support() const noexcept override {
        return support_is;
    }

    [[nodiscard]] int chips_of(std::vector<std::string>& names) const {
        for (const FakeChip& chip : chip_model) {
            names.push_back(chip.device);
        }
        return list_error;
    }

    [[nodiscard]] int chips(
        std::vector<std::string>& names) const noexcept override {
        try {
            return chips_of(names);
        } catch (...) {
            return ENOMEM;
        }
    }

    [[nodiscard]] int open_chip(std::string_view name,
                                int& chip) const noexcept override {
        for (std::size_t each = 0; each < chip_model.size(); ++each) {
            if (chip_model[each].device == name) {
                if (chip_model[each].open_error != 0) {
                    return chip_model[each].open_error;
                }
                chip = CHIP_BASE + static_cast<int>(each);
                ++open_chips;
                return 0;
            }
        }
        return ENOENT;
    }

    [[nodiscard]] int chip_info(int chip,
                                gpiochip_info& info) const noexcept override {
        const FakeChip* found = chip_of(chip);
        if (found == nullptr) {
            return EBADF;
        }
        if (found->info_error != 0) {
            return found->info_error;
        }
        info = {};
        gpio::set_name(info.name, found->device);
        gpio::set_name(info.label, found->label);
        info.lines = static_cast<std::uint32_t>(found->lines.size());
        return 0;
    }

    [[nodiscard]] int line_info(
        int chip, gpio_v2_line_info& info) const noexcept override {
        const FakeChip* found = chip_of(chip);
        if (found == nullptr) {
            return EBADF;
        }
        if (line_info_error != 0) {
            return line_info_error;
        }
        if (info.offset >= found->lines.size()) {
            return EINVAL;
        }
        const std::uint32_t offset = info.offset;
        info = {};
        info.offset = offset;
        gpio::set_name(info.name, found->lines[offset].name);
        return 0;
    }

    [[nodiscard]] int request_lines(
        int chip, gpio_v2_line_request& request) const noexcept override {
        const FakeChip* found = chip_of(chip);
        if (found == nullptr) {
            return EBADF;
        }
        const std::size_t attempt = attempts_made.size();
        try {
            attempts_made.push_back(request);
        } catch (...) {
            return ENOMEM;
        }
        if (const auto planned = attempt_errors.find(attempt);
            planned != attempt_errors.end()) {
            return planned->second;
        }
        if (requests_refused > 0 && requests_made.size() >= first_refused) {
            --requests_refused;
            return request_error;
        }
        if (request.num_lines == 0 || request.num_lines > GPIO_V2_LINES_MAX ||
            request.config.num_attrs > GPIO_V2_LINE_NUM_ATTRS_MAX ||
            !zero_filled(request)) {
            return EINVAL;
        }
        if (!config_taken(request.config, request.num_lines)) {
            return EINVAL;
        }
        for (std::uint32_t each = 0; each < request.num_lines; ++each) {
            const std::uint32_t offset = gpio::offsets(request)[each];
            if (offset >= found->lines.size()) {
                return EINVAL;
            }
            if (found->lines[offset].used || held(chip, offset)) {
                return EBUSY;
            }
        }
        try {
            if (const int error = set_debounces(chip, *found, request);
                error != 0) {
                return error;
            }
        } catch (...) {
            return ENOMEM;
        }
        try {
            const int descriptor = next_request_++;
            request.fd = descriptor;
            requests_made.push_back(request);
            live[descriptor] = Live{.chip = chip, .request = request};
            for (std::uint32_t bit = 0; bit < request.num_lines; ++bit) {
                (void)apply(chip, request, bit, FakeEvent::Kind::REQUESTED);
            }
        } catch (...) {
            return ENOMEM;
        }
        return 0;
    }

    [[nodiscard]] gpio::Bus bus(std::string_view name,
                                bool& read) const noexcept override {
        ++buses_asked;
        read = !bus_unreadable;
        for (const FakeChip& chip : chip_model) {
            if (chip.device == name) {
                return chip.bus;
            }
        }
        return gpio::Bus::UNKNOWN;
    }

    void close(int descriptor) const noexcept override {
        if (descriptor >= CHIP_BASE && descriptor < REQUEST_BASE) {
            --open_chips;
            return;
        }
        const auto held_lines = live.find(descriptor);
        if (held_lines == live.end()) {
            return;
        }
        const Live gone = held_lines->second;
        live.erase(held_lines);
        for (std::uint32_t bit = 0; bit < gone.request.num_lines; ++bit) {
            FakeLine& line =
                line_of(gone.chip, gpio::offsets(gone.request)[bit]);
            if (line.output) {
                line.driven = line.pull;
            }
            note(FakeEvent{.kind = FakeEvent::Kind::RELEASED,
                           .offset = gpio::offsets(gone.request)[bit],
                           .driven = std::nullopt});
        }
    }

    // As Linux 5.10 and 6.1 do (D-411): the flags of every line, one given
    // no direction included, then the direction; a line that refuses leaves
    // the lines before it changed.
    [[nodiscard]] int set_config(
        int request, gpio_v2_line_config& config) const noexcept override {
        const auto held_lines = live.find(request);
        if (held_lines == live.end()) {
            return EBADF;
        }
        gpio_v2_line_request& holds = held_lines->second.request;
        if (config.num_attrs > GPIO_V2_LINE_NUM_ATTRS_MAX ||
            !zero_filled(config) || !config_taken(config, holds.num_lines)) {
            return EINVAL;
        }
        holds.config = config;
        for (std::uint32_t bit = 0; bit < holds.num_lines; ++bit) {
            if (const int error = apply(held_lines->second.chip, holds, bit,
                                        FakeEvent::Kind::CONFIGURED);
                error != 0) {
                return error;
            }
        }
        return 0;
    }

    // As the kernel, one bit per line of the mask: EPERM for a line that is
    // no output.
    SCADA_RT [[nodiscard]] int set_values(
        int request, gpio_v2_line_values& values) const noexcept override {
        ++sets;
        const auto held_lines = live.find(request);
        if (held_lines == live.end()) {
            return EBADF;
        }
        const Live& holds = held_lines->second;
        bool any = false;
        for (std::uint32_t bit = 0; bit < holds.request.num_lines; ++bit) {
            const std::uint64_t mask = std::uint64_t{1} << bit;
            if ((values.mask & mask) == 0) {
                continue;
            }
            any = true;
            const std::uint32_t offset = gpio::offsets(holds.request)[bit];
            FakeLine& line = line_of(holds.chip, offset);
            if (!line.output) {
                return EPERM;
            }
            if (line.set_error != 0) {
                return line.set_error;
            }
            line.driven =
                ((values.bits & mask) != 0) != low(holds.request.config, bit);
            note(FakeEvent{.kind = FakeEvent::Kind::SET,
                           .offset = offset,
                           .driven = line.driven});
        }
        return any ? 0 : EINVAL;
    }

    SCADA_RT [[nodiscard]] int get_values(
        int request, gpio_v2_line_values& values) const noexcept override {
        ++reads;
        if (get_error != 0) {
            return get_error;
        }
        const auto found_request = live.find(request);
        if (found_request == live.end()) {
            return EBADF;
        }
        const FakeChip* found = chip_of(found_request->second.chip);
        std::uint64_t bits = 0;
        for (std::uint32_t each = 0;
             each < found_request->second.request.num_lines; ++each) {
            const std::uint64_t bit = std::uint64_t{1} << each;
            const FakeLine& line =
                found
                    ->lines[gpio::offsets(found_request->second.request)[each]];
            const bool high =
                line.output
                    ? line.driven !=
                          low(found_request->second.request.config, each)
                    : line.high;
            if ((values.mask & bit) != 0 && high) {
                bits |= bit;
            }
        }
        values.bits = bits;
        return 0;
    }

    // The flags the request that holds `offset` of `chip` gives it, and its
    // debounce period; false if no request holds it.
    [[nodiscard]] bool settings_of(std::size_t chip, std::uint32_t offset,
                                   std::uint64_t& flags,
                                   std::uint32_t& debounce_us) const {
        for (const auto& [descriptor, each] : live) {
            if (each.chip != CHIP_BASE + static_cast<int>(chip)) {
                continue;
            }
            const gpio_v2_line_request& request = each.request;
            for (std::uint32_t bit = 0; bit < request.num_lines; ++bit) {
                if (gpio::offsets(request)[bit] != offset) {
                    continue;
                }
                const std::uint64_t mask = std::uint64_t{1} << bit;
                flags = request.config.flags;
                debounce_us = 0;
                for (std::uint32_t slot = 0; slot < request.config.num_attrs;
                     ++slot) {
                    const gpio_v2_line_config_attribute& attribute =
                        gpio::attributes(request.config)[slot];
                    if ((attribute.mask & mask) == 0) {
                        continue;
                    }
                    if (attribute.attr.id == GPIO_V2_LINE_ATTR_ID_FLAGS) {
                        flags = gpio::flags_of(attribute.attr);
                    } else if (attribute.attr.id ==
                               GPIO_V2_LINE_ATTR_ID_DEBOUNCE) {
                        debounce_us = gpio::debounce_of(attribute.attr);
                    }
                }
                return true;
            }
        }
        return false;
    }

    // The offsets held by a live request on chip `chip`.
    [[nodiscard]] std::set<std::uint32_t> held_offsets(std::size_t chip) const {
        std::set<std::uint32_t> out;
        for (const auto& [descriptor, each] : live) {
            if (each.chip == CHIP_BASE + static_cast<int>(chip)) {
                for (std::uint32_t bit = 0; bit < each.request.num_lines;
                     ++bit) {
                    out.insert(gpio::offsets(each.request)[bit]);
                }
            }
        }
        return out;
    }

    gpio::Support support_is = gpio::Support::OK;
    mutable std::vector<FakeChip> chip_model;
    int list_error = 0;
    int line_info_error = 0;
    // From the request numbered `first_refused` (0 the first) on, the next
    // `requests_refused` requests end with `request_error`.
    int request_error = 0;
    std::size_t first_refused = 0;
    mutable std::size_t requests_refused = 0;
    int get_error = 0;

    // From the attempt numbered `n` (0 the first, refused ones counted), the
    // error the test plans for it.
    std::map<std::size_t, int> attempt_errors;
    // The error for a debounce asked of a line that cannot have one: ENXIO
    // (no interrupt for the kernel's own) or EINVAL.
    int no_debounce_error = ENXIO;
    // A debounce of 0 refused with EINVAL, as a kernel that took 0 as a
    // setting it cannot make would.
    bool zero_debounce_refused = false;

    // What the backend did: every attempt, refused ones too, and the
    // requests granted.
    mutable std::vector<gpio_v2_line_request> attempts_made;
    mutable std::vector<gpio_v2_line_request> requests_made;
    // The debounce each line's controller holds, by chip index and offset:
    // set by a request that asked one, kept when a later line of the same
    // request is refused and after the request ends, cleared by a debounce
    // of 0 (the systems review on #524).
    mutable std::map<std::pair<std::size_t, std::uint32_t>, std::uint32_t>
        controller_debounce;
    // Every change of a line, in order. A test that counts allocations
    // turns it off.
    mutable std::vector<FakeEvent> events;
    bool record_events = true;
    mutable bool lost_events = false;
    mutable std::size_t sets = 0;
    mutable int open_chips = 0;
    mutable std::size_t reads = 0;
    // Calls of `bus`: the open asks once; `IoHal::placement` never does
    // (D-407).
    mutable std::size_t buses_asked = 0;
    // `bus` answers as after a failed read of the system file system (#675).
    bool bus_unreadable = false;

    struct Live {
        int chip = 0;
        gpio_v2_line_request request{};
    };
    mutable std::map<int, Live> live;

private:
    // The kernel refuses a request whose reserved fields are not zero
    // (`padding` of the request, of its config and of each attribute the
    // config uses). The bytes of a debounce attribute's union past its
    // 32-bit period must be zero too: stricter than the kernel, which reads
    // only the period, so that a request built from memory that was not
    // cleared fails here.
    [[nodiscard]] static bool zero_filled(
        const gpio_v2_line_request& request) noexcept {
        return std::all_of(std::begin(request.padding),
                           std::end(request.padding),
                           [](std::uint32_t word) { return word == 0; }) &&
               zero_filled(request.config);
    }
    [[nodiscard]] static bool zero_filled(
        const gpio_v2_line_config& config) noexcept {
        if (!std::all_of(std::begin(config.padding), std::end(config.padding),
                         [](std::uint32_t word) { return word == 0; })) {
            return false;
        }
        const auto used = gpio::attributes(config).first(config.num_attrs);
        return std::all_of(used.begin(), used.end(), [](const auto& slot) {
            if (slot.attr.padding != 0) {
                return false;
            }
            if (slot.attr.id != GPIO_V2_LINE_ATTR_ID_DEBOUNCE) {
                return true;
            }
            // id, padding, then the union; the period is its first member.
            constexpr std::size_t UPPER = 12;
            const auto bytes =
                std::bit_cast<std::array<unsigned char, sizeof slot.attr>>(
                    slot.attr);
            return std::all_of(bytes.begin() + UPPER, bytes.end(),
                               [](unsigned char byte) { return byte == 0; });
        });
    }

    // The flags of line `bit` in `config`: its flags attribute's, else the
    // configuration's.
    [[nodiscard]] static std::uint64_t flags_in(
        const gpio_v2_line_config& config, std::uint32_t bit) noexcept {
        for (const auto& slot :
             gpio::attributes(config).first(config.num_attrs)) {
            if (slot.attr.id == GPIO_V2_LINE_ATTR_ID_FLAGS &&
                ((slot.mask >> bit) & 1U) != 0) {
                return gpio::flags_of(slot.attr);
            }
        }
        return config.flags;
    }
    [[nodiscard]] static bool low(const gpio_v2_line_config& config,
                                  std::uint32_t bit) noexcept {
        return (flags_in(config, bit) & GPIO_V2_LINE_FLAG_ACTIVE_LOW) != 0;
    }
    // The value `config` gives output line `bit`: 0 without an attribute.
    [[nodiscard]] static bool value_in(const gpio_v2_line_config& config,
                                       std::uint32_t bit) noexcept {
        for (const auto& slot :
             gpio::attributes(config).first(config.num_attrs)) {
            if (slot.attr.id == GPIO_V2_LINE_ATTR_ID_OUTPUT_VALUES &&
                ((slot.mask >> bit) & 1U) != 0) {
                return ((gpio::output_values_of(slot.attr) >> bit) & 1U) != 0;
            }
        }
        return false;
    }

    // Whether the kernel takes the flags of `config`'s lines: not both
    // directions, and neither a bias nor a debounce without the direction it
    // needs.
    [[nodiscard]] static bool config_taken(const gpio_v2_line_config& config,
                                           std::uint32_t lines) noexcept {
        constexpr std::uint64_t BIAS = GPIO_V2_LINE_FLAG_BIAS_PULL_UP |
                                       GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN |
                                       GPIO_V2_LINE_FLAG_BIAS_DISABLED;
        const auto used = gpio::attributes(config).first(config.num_attrs);
        for (std::uint32_t bit = 0; bit < lines; ++bit) {
            const std::uint64_t flags = flags_in(config, bit);
            const bool input = (flags & GPIO_V2_LINE_FLAG_INPUT) != 0;
            const bool output = (flags & GPIO_V2_LINE_FLAG_OUTPUT) != 0;
            const bool debounced =
                std::any_of(used.begin(), used.end(), [bit](const auto& slot) {
                    return slot.attr.id == GPIO_V2_LINE_ATTR_ID_DEBOUNCE &&
                           ((slot.mask >> bit) & 1U) != 0;
                });
            if ((input && output) ||
                ((flags & BIAS) != 0 && !input && !output) ||
                (debounced && !input)) {
                return false;
            }
        }
        return true;
    }

    // Line `bit` of `request` as its configuration has it: an output at its
    // value, an input, or, without a direction, as it is.
    [[nodiscard]] int apply(int chip, const gpio_v2_line_request& request,
                            std::uint32_t bit,
                            FakeEvent::Kind kind) const noexcept {
        const std::uint32_t offset = gpio::offsets(request)[bit];
        FakeLine& line = line_of(chip, offset);
        if (kind == FakeEvent::Kind::CONFIGURED && line.config_error != 0) {
            return line.config_error;
        }
        const std::uint64_t flags = flags_in(request.config, bit);
        if ((flags & GPIO_V2_LINE_FLAG_OUTPUT) != 0) {
            line.output = true;
            line.driven =
                value_in(request.config, bit) != low(request.config, bit);
        } else if ((flags & GPIO_V2_LINE_FLAG_INPUT) != 0) {
            line.output = false;
        }
        note(FakeEvent{
            .kind = kind,
            .offset = offset,
            .driven = line.output ? std::optional(line.driven) : std::nullopt});
        return 0;
    }

    void note(const FakeEvent& event) const noexcept {
        if (!record_events) {
            return;
        }
        try {
            events.push_back(event);
        } catch (...) {
            lost_events = true;  // no memory: a test sees it
        }
    }

    // The debounce of each line of `request` that asks one, in the
    // request's order, as the kernel sets them: a line that cannot have one
    // refuses the request there, the lines before it keeping theirs.
    [[nodiscard]] int set_debounces(int chip, const FakeChip& found,
                                    const gpio_v2_line_request& request) const {
        const auto index = static_cast<std::size_t>(chip - CHIP_BASE);
        const auto used =
            gpio::attributes(request.config).first(request.config.num_attrs);
        for (std::uint32_t bit = 0; bit < request.num_lines; ++bit) {
            const std::uint64_t mask = std::uint64_t{1} << bit;
            const auto slot = std::find_if(
                used.begin(), used.end(), [mask](const auto& each) {
                    return each.attr.id == GPIO_V2_LINE_ATTR_ID_DEBOUNCE &&
                           (each.mask & mask) != 0;
                });
            if (slot == used.end()) {
                continue;
            }
            const std::uint32_t offset = gpio::offsets(request)[bit];
            const std::uint32_t period = gpio::debounce_of(slot->attr);
            if (period == 0) {
                if (zero_debounce_refused) {
                    return EINVAL;
                }
                controller_debounce.erase({index, offset});
                continue;
            }
            if (!found.lines[offset].can_debounce) {
                return no_debounce_error;
            }
            controller_debounce[{index, offset}] = period;
        }
        return 0;
    }

    static constexpr int CHIP_BASE = 100;
    static constexpr int REQUEST_BASE = 1000;

    // A line of a chip a request holds. The model is the kernel's: a
    // `const` call changes it, as a real one changes the hardware.
    [[nodiscard]] FakeLine& line_of(int chip,
                                    std::uint32_t offset) const noexcept {
        return chip_model[static_cast<std::size_t>(chip - CHIP_BASE)]
            .lines[offset];
    }

    [[nodiscard]] const FakeChip* chip_of(int chip) const noexcept {
        const int index = chip - CHIP_BASE;
        return index >= 0 && static_cast<std::size_t>(index) < chip_model.size()
                   ? &chip_model[static_cast<std::size_t>(index)]
                   : nullptr;
    }

    [[nodiscard]] bool held(int chip, std::uint32_t offset) const noexcept {
        for (const auto& [descriptor, each] : live) {
            if (each.chip != chip) {
                continue;
            }
            for (std::uint32_t bit = 0; bit < each.request.num_lines; ++bit) {
                if (gpio::offsets(each.request)[bit] == offset) {
                    return true;
                }
            }
        }
        return false;
    }

    mutable int next_request_ = REQUEST_BASE;
};
// NOLINTEND(misc-non-private-member-variables-in-classes,cppcoreguidelines-non-private-member-variables-in-classes)

}  // namespace scada::io::test

#endif  // SCADA_IO_TESTS_GPIO_FAKE_KERNEL_H
