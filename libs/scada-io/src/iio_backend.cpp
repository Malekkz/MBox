// The `iio` backend, analog inputs only (#107 slice 107-h1, D-403): the
// device found by its name, one `_raw` attribute held open per point, and
// the read of the cycle. Phase 2 reads single values; buffered capture and
// IIO outputs are reserved (CS annex B).

#include "iio_backend.h"

#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/driver/raw_value.h"
#include "scada/driver/sample_processing.h"
#include "scada/io/binding.h"
#include "scada/io/iio_sysfs.h"
#include "scada/io/io_hal.h"

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <optional>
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
using driver::Outcome;
using driver::RawSample;

constexpr std::string_view NAME_ATTRIBUTE = "name";
constexpr std::string_view RAW_SUFFIX = "_raw";
constexpr std::string_view INPUT_SUFFIX = "_input";

// One point's open `_raw` attribute.
struct Attribute {
    int descriptor = -1;
    std::uint32_t point = 0;  // its index within the channel
};

// A channel's open attributes. Its destructor closes every one, so a state
// dropped half-built on a failed open holds nothing (DI 13.5's strong
// guarantee).
class IioChannel final : public HalChannelState {
public:
    explicit IioChannel(const iio::Sysfs& sysfs) noexcept : sysfs_(&sysfs) {}
    ~IioChannel() override { release(); }
    IioChannel(const IioChannel&) = delete;
    IioChannel& operator=(const IioChannel&) = delete;
    IioChannel(IioChannel&&) = delete;
    IioChannel& operator=(IioChannel&&) = delete;

    void release() noexcept {
        for (Attribute& each : attributes_) {
            sysfs_->close(each.descriptor);
            each.descriptor = -1;
        }
        attributes_.clear();
    }

    // Room for every point's attribute and sample, made at the open so that
    // neither `add` nor the read allocates. May throw std::bad_alloc.
    void reserve(std::size_t points) {
        attributes_.reserve(points);
        samples_.assign(points, RawSample{});
    }

    // Takes an open descriptor; the reservation leaves room for it.
    void add(int descriptor, std::uint32_t point) noexcept {
        if (attributes_.size() < attributes_.capacity()) {
            attributes_.push_back(
                Attribute{.descriptor = descriptor, .point = point});
        } else {
            sysfs_->close(descriptor);  // never: reserve made the room
        }
    }

    [[nodiscard]] const iio::Sysfs& sysfs() const noexcept { return *sysfs_; }
    [[nodiscard]] std::span<const Attribute> attributes() const noexcept {
        return attributes_;
    }
    [[nodiscard]] std::span<RawSample> samples() noexcept { return samples_; }

private:
    const iio::Sysfs* sysfs_;
    std::vector<Attribute> attributes_;
    std::vector<RawSample> samples_;  // the read's, by attribute
};

IioOpened outcome(HalStatus status, std::string reason,
                  std::string points = {}) {
    IioOpened made;
    made.status = status;
    made.reason = std::move(reason);
    made.points = std::move(points);
    return made;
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
        case EPERM:
            return "EPERM";
        default:
            return "errno " + std::to_string(number);
    }
}

// A device's `name` attribute as the kernel writes it: the name and a
// newline.
std::string_view trimmed(std::string_view text) noexcept {
    if (text.ends_with('\n')) {
        text.remove_suffix(1);
    }
    return text;
}

// The directory of the device named `wanted`, into `found`.
IioOpened find_device(const iio::Sysfs& sysfs, std::string_view wanted,
                      std::string& found) {
    std::vector<std::string> names;
    if (const int error = sysfs.devices(names); error != 0) {
        return error == ENOENT
                   ? outcome(HalStatus::ABSENT, "the kernel has no IIO bus")
                   : outcome(HalStatus::FAILED,
                             "the IIO devices could not "
                             "be listed: " +
                                 errno_text(error));
    }
    std::size_t matches = 0;
    int unread = 0;
    for (const std::string& each : names) {
        std::string text;
        if (const int error = sysfs.read_attribute(each, NAME_ATTRIBUTE, text);
            error != 0) {
            unread = error;
            continue;
        }
        if (trimmed(text) == wanted) {
            ++matches;
            found = each;
        }
    }
    const std::string quoted = "\"" + std::string(wanted) + "\"";
    if (matches > 1) {
        return outcome(HalStatus::FAILED,
                       "two IIO devices are named " + quoted);
    }
    if (matches == 0 && unread != 0) {
        return outcome(HalStatus::FAILED,
                       "no IIO device named " + quoted +
                           ", and the name of one could not be read: " +
                           errno_text(unread));
    }
    if (matches == 0) {
        return outcome(HalStatus::ABSENT, "no IIO device named " + quoted);
    }
    return outcome(HalStatus::OK, {});
}

// The outcome of a `_raw` attribute that did not open with `error`.
IioOpened not_opened(const iio::Sysfs& sysfs, std::string_view device,
                     std::string_view channel, int error,
                     std::string_view point) {
    const std::string name(point);
    if (error == ENOENT) {
        int descriptor = -1;
        const std::string input =
            std::string(channel) + std::string(INPUT_SUFFIX);
        if (sysfs.open_attribute(device, input, descriptor) == 0) {
            sysfs.close(descriptor);
            return outcome(HalStatus::FAILED,
                           "channel " + std::string(channel) +
                               " has no `_raw` (only `_input`); not "
                               "supported",
                           name);
        }
        return outcome(
            HalStatus::ABSENT,
            "no channel " + std::string(channel) + " on the IIO device", name);
    }
    if (error == ENODEV) {
        return outcome(HalStatus::ABSENT, "the IIO device went away", name);
    }
    return outcome(HalStatus::FAILED,
                   "channel " + std::string(channel) +
                       " could not be opened: " + errno_text(error),
                   name);
}

// Each analog input of the channel's enabled devices, its attribute open.
IioOpened open_points(const iio::Sysfs& sysfs, std::string_view device,
                      const CompiledChannel& channel, IioChannel& lines) {
    std::size_t points = 0;
    for (const CompiledDevice& each : channel.devices) {
        points += each.points.size();
    }
    lines.reserve(points);
    std::uint32_t index = 0;
    for (const CompiledDevice& each : channel.devices) {
        for (const CompiledPoint& point : each.points) {
            const std::uint32_t this_point = index++;
            if (!each.enabled) {
                continue;  // a disabled device's points are not opened (3.5)
            }
            const PointBinding* binding = point_binding(point);
            if (binding == nullptr || binding->digital) {
                return outcome(HalStatus::FAILED, "not an analog input",
                               point.name);
            }
            if (!iio::attribute_name(binding->analog_channel +
                                     std::string(RAW_SUFFIX))) {
                return outcome(HalStatus::FAILED,
                               "channel \"" + binding->analog_channel +
                                   "\" is not an IIO channel name",
                               point.name);
            }
            const std::string attribute =
                binding->analog_channel + std::string(RAW_SUFFIX);
            int descriptor = -1;
            if (const int error =
                    sysfs.open_attribute(device, attribute, descriptor);
                error != 0) {
                return not_opened(sysfs, device, binding->analog_channel, error,
                                  point.name);
            }
            lines.add(descriptor, this_point);
        }
    }
    return outcome(HalStatus::OK, {});
}

}  // namespace

IioOpened iio_open(const iio::Sysfs& sysfs, const CompiledChannel& channel,
                   std::unique_ptr<HalChannelState>& state) noexcept {
    try {
        const ChannelBinding* binding = channel_binding(channel);
        if (binding == nullptr || binding->backend != Backend::IIO) {
            return outcome(HalStatus::FAILED, "not an iio channel");
        }
        std::string device;
        if (IioOpened found = find_device(sysfs, binding->device, device);
            found.status != HalStatus::OK) {
            return found;
        }
        auto lines = std::make_unique<IioChannel>(sysfs);
        if (IioOpened opened = open_points(sysfs, device, channel, *lines);
            opened.status != HalStatus::OK) {
            return opened;  // `lines` closes what it opened
        }
        state = std::move(lines);
        return outcome(HalStatus::OK, {});
    } catch (const std::bad_alloc&) {
        return IioOpened{.status = HalStatus::FAILED,
                         .reason = "out of memory",
                         .points = {}};
    }
}

void iio_close(HalChannelState& state) noexcept {
    if (auto* lines = dynamic_cast<IioChannel*>(&state); lines != nullptr) {
        lines->release();
    }
}

SCADA_RT HalStatus iio_read(HalChannelState& state,
                            driver::SampleSink& out) noexcept {
    auto* lines = dynamic_cast<IioChannel*>(&state);
    if (lines == nullptr) {
        return HalStatus::FAILED;
    }
    const std::span<const Attribute> attributes = lines->attributes();
    const std::span<RawSample> samples = lines->samples();
    // Every read first, then the samples: a failed read leaves none.
    for (std::size_t each = 0; each < attributes.size(); ++each) {
        std::array<char, iio::MAX_RAW_BYTES> buffer{};
        std::size_t bytes = 0;
        int error = lines->sysfs().read_value(attributes[each].descriptor,
                                              buffer, bytes);
        if (error == EINTR) {
            error = lines->sysfs().read_value(attributes[each].descriptor,
                                              buffer, bytes);
        }
        if (error == ENODEV) {
            return HalStatus::GONE;
        }
        if (error != 0) {
            return HalStatus::FAILED;
        }
        // A read that fills the buffer is longer than any value.
        const std::optional<double> value =
            bytes < buffer.size()
                ? iio::parse_raw(std::span<const char>(buffer.data(), bytes))
                : std::nullopt;
        samples[each] =
            value ? RawSample{.outcome = Outcome::VALUE,
                              .raw = driver::raw_float64(*value)}
                  : RawSample{.outcome = Outcome::DEVICE_INVALID, .raw = {}};
    }
    for (std::size_t each = 0; each < attributes.size(); ++each) {
        (void)out.add(attributes[each].point, samples[each]);
    }
    return HalStatus::OK;
}

}  // namespace scada::io::detail
