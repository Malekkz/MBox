#ifndef SCADA_DRIVER_PROTOCOL_H
#define SCADA_DRIVER_PROTOCOL_H

// The interface a frame protocol implements (driver interface contract 2.2):
// one request at a time, as pure functions. The framework owns the device
// exchange, the transport, scheduling, retries, pacing and every tag write;
// the protocol plans the requests of a device, encodes one request, says
// what the bytes received so far are, and decodes a complete answer.
//
// No type of a protocol library appears here (reference 16.3).

#include "scada/common/realtime.h"
#include "scada/common/status.h"
#include "scada/conf/diagnostic.h"
#include "scada/conf/node.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace scada::conf {
struct ExpandedTree;  // scada/conf/expand.h: only a pointer is passed here
}  // namespace scada::conf

namespace scada::driver {

// What encode returns.
struct EncodeResult {
    enum class Kind : std::uint8_t {
        OK,
        REFUSED
    };  // REFUSED: cannot be encoded
    Kind kind = Kind::REFUSED;
    std::size_t length = 0;  // bytes written into the TxBuffer when OK
    std::size_t expected_max =
        0;  // the longest answer this request allows (7.1)
};

// What frame_state returns, given the bytes received so far.
struct FrameState {
    enum class Kind : std::uint8_t {
        NEED_MORE,  // incomplete; `need` more bytes at least (1 if unknown)
        COMPLETE,   // a whole answer of `length` bytes for this request
        STALE,      // a whole frame of `length` bytes answering an earlier
                    // request (an older transaction id), or another unit:
                    // discard, keep waiting
        BROKEN      // not a valid answer: the framework discards input (7.1),
                    // and on `tcp` closes the connection (7.3)
    };
    Kind kind = Kind::NEED_MORE;
    std::size_t need = 1;
    std::size_t length = 0;
    // STALE: the unit id the dropped frame carries, when the frame tells
    // it (a serial line's, or a gateway's, frame of another unit); none
    // when it does not (a TCP answer of an older transaction). For the
    // `driver-stale-frame` record (11.3; DI 0.26).
    std::optional<std::uint32_t> received_unit = std::nullopt;
};

// What decode returns. For a read, the per-point outcomes of 5.2 go to the
// sink; the kind tells the framework what to do with the request. For a
// write, the kind is the write's outcome.
struct DecodeResult {
    enum class Kind : std::uint8_t {
        SAMPLES,         // read: answered; samples delivered to the sink
        SPLIT,           // read: refused whole as an illegal address: use its
                         // split form once (6.3)
        ABSENT,          // read: the points are not on this device (5.2, 3)
        DEVICE_INVALID,  // read: the device cannot serve the values now (5.2,
                         // 4)
        BUSY,            // read or write: busy, not executed
        UNREACHABLE,     // read or write: a gateway cannot reach this unit
                         // and did not forward the request; counts toward
                         // that unit's demotion only (7.4)
        TARGET_SILENT,   // read or write: a gateway forwarded the request
                         // and this unit did not answer (Modbus 0x0B); on
                         // a read as UNREACHABLE; a write may have been
                         // carried out (8.8, R-19; D-182)
        WRITE_OK,        // write: accepted
        REFUSED,         // write: refused; `reason` of 8.8 and `raw`
        BROKEN,          // a complete frame whose content is not valid; samples
                         // already delivered for it are dropped, not written
        // write: an answer of the normal form whose echo of the request
        // (address, value or quantity) differs. The framework treats it
        // exactly as BROKEN (TIMEOUT NO_RESPONSE, an abortive close, counted
        // broken, never sent again but by the fail-safe repeat of 8.13.4),
        // and logs it with the sent and echoed fields that `decode` put in
        // `DeviceState::echo` (DI 0.20, D-285).
        // On a read, a protocol's error: as BROKEN, with no record.
        ECHO_MISMATCH
    };
    Kind kind = Kind::BROKEN;
    // A reason of 8.8, for REFUSED. On a read's DEVICE_INVALID,
    // REFUSES_SERVICE marks that the device refuses service (a server
    // function off, a device not started; Modbus exception 04): only such
    // answers make a device REFUSING (3.5, 7.4; DI 0.19, D-278).
    std::uint16_t reason = 0;
    std::uint16_t raw = 0;  // the protocol's code
};

// The 8.8 reason REJECTED_MODE, as a read's DEVICE_INVALID carries it when
// the device refuses service (2.2; D-278).
inline constexpr std::uint16_t REFUSES_SERVICE = 23;

// True when `decoded` is a read's whole answer that the device refuses
// service (2.2): DEVICE_INVALID marked REFUSES_SERVICE.
[[nodiscard]] constexpr bool refuses_service(
    const DecodeResult& decoded) noexcept {
    return decoded.kind == DecodeResult::Kind::DEVICE_INVALID &&
           decoded.reason == REFUSES_SERVICE;
}

// Static facts of a device (2.8). Each has a default, so a protocol sets
// only what applies.
struct DeviceCaps {
    std::uint64_t max_read_units = 1;   // protocol units in one read
    std::uint64_t max_write_units = 1;  // protocol units in one write
    std::size_t max_frame_bytes = 0;    // largest legal answer (7.1)
    // The bytes of decoded text one answer may give its STRING VALUE
    // samples, an empty string counting as one (5.1, D-238); 0:
    // `max_frame_bytes`. More than MAX_DECODED_TEXT_BYTES is refused when
    // the channel's engine is built, at its start or at a reload.
    std::size_t max_decoded_text_bytes = 0;
};

// The largest decoded-text bound a device may declare (5.1, D-238).
inline constexpr std::size_t MAX_DECODED_TEXT_BYTES = std::size_t{1} << 20U;

// The decoded-text bound of a device with `caps` (5.1, D-238).
[[nodiscard]] constexpr std::size_t decoded_text_bound(
    const DeviceCaps& caps) noexcept {
    return caps.max_decoded_text_bytes != 0 ? caps.max_decoded_text_bytes
                                            : caps.max_frame_bytes;
}

// Static facts of a point (2.8).
struct PointCaps {
    enum class Select : std::uint8_t { GATEWAY = 1, NATIVE };
    enum class WriteCompletion : std::uint8_t { IMMEDIATE = 1, TWO_PHASE };
    enum class Acquisition : std::uint8_t { POLL = 1, REPORT };
    Select select = Select::GATEWAY;
    std::int64_t native_select_window_ns = 0;  // with Select::NATIVE only
    WriteCompletion write_completion = WriteCompletion::IMMEDIATE;
    bool writable_shape = false;  // the point's raw shape can be written (8.4)
    Acquisition acquisition = Acquisition::POLL;
};

// A protocol's binding as `configure` receives it: the typed configuration
// tree of the driver's generation (17, B-12), every value with its file,
// line and column (CS 13.3).
struct DriverConfig {
    const conf::Document* document = nullptr;  // never null when passed
    conf::NodeId root = 0;
    // The expanded tree that holds `document`, so that a refusal stands
    // where validation places it (`conf::expanded_diagnostic`: at the
    // device instance, with the template's line in a note). Never null
    // when the compile step passes it.
    const conf::ExpandedTree* tree = nullptr;
};

// Where `configure` reports what it refuses, each with a location and a CS
// code (CF-650 to CF-699 for a protocol).
using ConfigErrors = conf::Diagnostics;

// A frame protocol: request and answer over a transport the framework owns
// (TCP, serial, RTU framing over TCP). The object holds no mutable state.
// It is called from the main thread, the loader thread (DI 10) and every
// channel worker at once; all mutable state lives in the framework's
// objects: ChannelState (per connection) and DeviceState (per device).
//
// In the check mode (CS 13.1; D-211) `configure`, `plan` and the caps run
// in a child with RLIMIT_NPROC 1, no file writes, no logger and an empty
// environment, and test 22 traces its system calls: they start no thread
// and open, log or write nothing, so that the check and the start compile
// alike.
//
// The SCADA_RT annotation is not inherited: every override of encode,
// frame_state and decode repeats it, and the `check` target reports one
// that does not.
class FrameProtocol {
public:
    FrameProtocol() = default;
    virtual ~FrameProtocol() = default;
    FrameProtocol(const FrameProtocol&) = delete;
    FrameProtocol& operator=(const FrameProtocol&) = delete;
    FrameProtocol(FrameProtocol&&) = delete;
    FrameProtocol& operator=(FrameProtocol&&) = delete;

    // The loader thread (one load at a time, DI 10), or the driver's check
    // mode. Allocates; no I/O. Validates every binding and compiles it into
    // `out`, built aside: the running configuration is not touched. Errors
    // go to `errors`, each with file, line and a CS code.
    //
    // `out` holds what the framework compiled from the same file (D-185):
    // `channels[i].devices[j].points[k]` is the k-th point of the j-th
    // device of the i-th item of the file's `channels`. After a device's
    // points come, in order, one point per item of its `identify` that
    // gives an `address` (CS 4.8; D-147): no tag, no poll group, read only
    // by the identity check. The protocol binds each from that address.
    [[nodiscard]] virtual Status configure(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept = 0;

    // Any thread: the main thread (`check_writable_outputs`), the loader
    // thread or the check mode (the compile, whose check of an output's raw
    // shape is CF-641 at its target), and the workers. Static facts of a
    // device and of each of its points (2.8).
    [[nodiscard]] virtual DeviceCaps device_caps(
        const CompiledDevice& device) const noexcept = 0;
    [[nodiscard]] virtual PointCaps point_caps(
        const CompiledPoint& point) const noexcept = 0;

    // Any thread, at set-up: the name of the address space `space` (a
    // `Request`'s or a point's), as the protocol's configuration names it
    // (Modbus: "coil", "discrete", "input", "holding"), for the records
    // that name a range (`driver-side-effect-lost`, 11.3; DI 0.33, D-322).
    // The view refers to static storage, valid for the life of the
    // process. Empty for a space the protocol does not name, and by
    // default: a record then leaves its TABLE out.
    [[nodiscard]] virtual std::string_view space_name(
        std::uint32_t /*space*/) const noexcept {
        return {};
    }

    // The loader thread, or the check mode (the compile). Groups the points
    // of each poll group into requests within the read rules (6.3), each
    // with its split form, and names the device's keep-alive and probe
    // requests (6.5, 7.4). `out.by_group` arrives with one empty list per
    // poll group of the channel. Allocates. OUT_OF_RANGE means only that
    // points cannot be read within the request limits, as `plan_blocks`
    // gives it (6.6; D-384); any other refusal uses another code.
    [[nodiscard]] virtual Status plan(const CompiledDevice& device,
                                      const ReadRules& rules,
                                      ReadPlan& out) const noexcept = 0;

    // The CS code the compile gives an OUT_OF_RANGE refusal of `plan`
    // (2.2, 17.1; #136 D-6, D-384): one of the protocol's own, 650 to 699.
    // Any other value, and the default, is the framework's CF-641.
    [[nodiscard]] virtual std::uint16_t plan_refusal_code() const noexcept {
        return DEFAULT_PLAN_REFUSAL_CODE;
    }
    static constexpr std::uint16_t DEFAULT_PLAN_REFUSAL_CODE = 641;

    // Channel worker. Encodes one request into `out`, a buffer of the
    // framework sized at configure. Takes the next transaction id from
    // `channel` and records it in `attempt`: the planned request stays
    // immutable, and every attempt, a retry included, gets a new id.
    SCADA_RT [[nodiscard]] virtual EncodeResult encode(
        const CompiledDevice& device, ChannelState& channel,
        const Request& request, Attempt& attempt,
        TxBuffer& out) const noexcept = 0;

    // Channel worker. Given the bytes received so far for `request` and its
    // `attempt`, says what they are. Never reads beyond `received`.
    SCADA_RT [[nodiscard]] virtual FrameState frame_state(
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> received) const noexcept = 0;

    // Channel worker. Decodes a complete answer into raw samples (5.1), or
    // into the outcome of a write. `state` is the device's mutable protocol
    // state, owned by the framework's Device.
    SCADA_RT [[nodiscard]] virtual DecodeResult decode(
        const CompiledDevice& device, DeviceState& state,
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> frame, SampleSink& out) const noexcept = 0;
};

}  // namespace scada::driver

#endif  // SCADA_DRIVER_PROTOCOL_H
