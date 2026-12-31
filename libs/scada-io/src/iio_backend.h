#ifndef SCADA_IO_SRC_IIO_BACKEND_H
#define SCADA_IO_SRC_IIO_BACKEND_H

// The `iio` backend of the I/O HAL: single values of analog inputs, read
// from the system file system on a helper thread (driver interface
// contract 13; configuration schemas contract annex B; #107 slice 107-h1,
// D-403). Internal to libscada-io: `IoHal` calls it for a channel of
// `backend: iio`.

#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/hal.h"
#include "scada/io/iio_sysfs.h"

#include <memory>
#include <string>

namespace scada::io::detail {

// The outcome of an open, and why it was not OK, for the record that
// `IoHal` writes once per change: the reason, and the points it concerns,
// if any.
struct IioOpened {
    driver::HalStatus status = driver::HalStatus::FAILED;
    std::string reason;
    std::string points;
};

// Main thread, outside the cycle (DI 13.5). Finds the device whose `name`
// is the channel's `device`, and opens the `<channel>_raw` attribute of each
// analog input of the channel's enabled devices (3.5), one descriptor per
// point, kept until the close (D-403):
// - ABSENT: no device of that name, no IIO bus, a point's channel not on the
//   device (neither `_raw` nor `_input`), or ENOENT or ENODEV while opening
//   (the device went away);
// - FAILED: two devices of that name; a device whose name could not be read
//   when none matched (it might have been the one); a channel that has only
//   `_input` ("channel {c} has no `_raw` (only `_input`); not supported");
//   a channel name that is no attribute name; EACCES or any other error.
// On OK sets `state`; otherwise every descriptor it opened is closed and
// `state` stays empty. Allocates.
[[nodiscard]] IioOpened iio_open(
    const iio::Sysfs& sysfs, const driver::CompiledChannel& channel,
    std::unique_ptr<driver::HalChannelState>& state) noexcept;

// Main thread: closes the descriptors of a state `iio_open` set.
void iio_close(driver::HalChannelState& state) noexcept;

// The scan thread or the channel's helper. One read per point, each from
// the attribute's start; a read interrupted by a signal (EINTR) is made
// once more. GONE, with no sample, when a read answers ENODEV (the device
// went away); FAILED, with no sample, for any other error. Otherwise one
// sample per point: VALUE with the converter's integer as a binary64, or
// DEVICE_INVALID for a text `iio::parse_raw` refuses. Allocates nothing.
SCADA_RT [[nodiscard]] driver::HalStatus iio_read(
    driver::HalChannelState& state, driver::SampleSink& out) noexcept;

}  // namespace scada::io::detail

#endif  // SCADA_IO_SRC_IIO_BACKEND_H
