#ifndef SCADA_DRIVER_TESTS_TEST_PROTOCOL_H
#define SCADA_DRIVER_TESTS_TEST_PROTOCOL_H

// The test protocol of the conformance tests (driver interface contract 15:
// "a scripted frame protocol over a loopback transport"). Its frames are
// invented for the tests; every number is big-endian.
//
//   read request:  tid(2) unit(1) 'R' space(1) first(4) count(2)
//   write request: tid(2) unit(1) 'W' space(1) first(4) count(2)
//                  data(2 * count)
//   answer:        tid(2) unit(1) status(1) count(2) data(2 * count)
//
// A unit is a 16-bit register. A point reads 1 to 4 adjacent units of one
// space as one unsigned raw value; a write sets 1 to 4 adjacent units to
// the value's low `16 * count` bits, high unit first. `status` is one of
// AnswerStatus; any status but OK carries no data. The answer to a write
// is OK with the count written and no data; REFUSED gives the device's
// code in `count` (D-180). An OK whose count is not the request's is an
// echo that does not match: ECHO_MISMATCH (D-285).

#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/exchange.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>

namespace scada::driver::test {

inline constexpr std::size_t REQUEST_BYTES = 11;
inline constexpr std::size_t ANSWER_HEADER_BYTES = 6;
inline constexpr std::uint64_t MAX_UNITS = 64;
inline constexpr std::uint64_t MAX_POINT_UNITS = 4;
inline constexpr std::byte READ_KIND{'R'};
inline constexpr std::byte WRITE_KIND{'W'};
// The codes the test protocol gives a busy answer, a gateway's "no path"
// and its "target silent" (as Modbus 06, 0A and 0B), which a command's
// result carries (DI 8.8; #406).
inline constexpr std::uint16_t BUSY_CODE = 0x06;
inline constexpr std::uint16_t UNREACHABLE_CODE = 0x0A;
inline constexpr std::uint16_t TARGET_SILENT_CODE = 0x0B;

// The length of the request that starts with `header` (REQUEST_BYTES of
// it): a write carries its data after the header.
[[nodiscard]] std::size_t request_length(
    std::span<const std::byte> header) noexcept;

enum class AnswerStatus : std::uint8_t {
    OK = 0,
    ILLEGAL_ADDRESS = 1,  // DecodeResult::SPLIT
    BUSY = 2,
    DEVICE_INVALID = 3,
    ABSENT = 4,
    UNREACHABLE = 5,  // a gateway did not forward it (DecodeResult kind)
    // A write refused: `count` is the device's code. The test protocol
    // gives it as the reason of 8.8 when it is one of REJECTED (10 to 28),
    // and as DEVICE_FAULT otherwise (D-180).
    REFUSED = 6,
    // A gateway forwarded it and the unit did not answer (R-19).
    TARGET_SILENT = 7,
    // OK's data, every point of it the device's "no value" marker, or
    // reported invalid by the device (outcomes NO_VALUE and DEVICE_INVALID
    // of 5.2; DI conformance tests 4 and 19, D-236).
    NO_VALUE = 8,
    VALUES_INVALID = 9,
    // The device refuses service (2.2: DEVICE_INVALID marked
    // REFUSES_SERVICE, as Modbus exception 04; DI 0.19, D-278).
    REFUSES_SERVICE = 10,
    // A read decoded ECHO_MISMATCH: a protocol's error, which the framework
    // takes as a broken answer with no record (2.2; D-285, the C++ review).
    ECHO_MISMATCH = 11,
};

// The binding of a device: its unit id, and its decoded-text bound (2.8;
// 0: `max_frame_bytes`), which `configure` sets to twice the frame for a
// device with a `latin1` string (the text buffer of DI 2.2).
struct TestDevice final : ProtocolData {
    std::uint8_t unit_id = 1;
    std::size_t text_bound = 0;
};

// How `decode` gives a STRING point's text (DI 2.2, 5.1).
enum class TextForm : std::uint8_t {
    FRAME,   // the units' bytes, a view of the frame
    LATIN1,  // `encoding: latin1`: converted to UTF-8 in the text buffer
    // Faults, set in code only: LATIN1 with a `text_used` past the free
    // part; a sample pointing into the protocol's own memory; a view that
    // starts in the frame and runs 2 bytes past its end (into the engine's
    // receive buffer); LATIN1 whose sample runs 2 bytes past the used part
    // of the text buffer.
    PAST_FREE,
    OUTSIDE,
    PAST_FRAME,
    PAST_USED,
};

// The binding of a point: the units it reads.
struct TestPoint final : ProtocolData {
    std::uint8_t space = 0;
    std::uint32_t first = 0;
    std::uint8_t count = 1;  // 1 to MAX_POINT_UNITS
    // A bit of its register: its raw shape cannot be written alone, only
    // through an encoding (`PointCaps::writable_shape`, 8.4; D-181).
    bool bit = false;
    std::uint8_t bit_index = 0;  // of a `bit` point: 0 to 15
    // The kind its VALUE samples are sent as in place of the point's raw
    // type, a protocol fault the processing refuses (5.1, D-376); none:
    // the raw type, as a protocol sends.
    std::optional<RawKind> sent_kind;
    TextForm text = TextForm::FRAME;  // for a STRING point
};

// The reason `TestProtocol(…, held_from)` gives an output it holds
// (D-258): fixed text, as CompiledOutput::held asks.
inline constexpr HeldReason HELD_REASON =
    "writes from this register on are not in this build";

// Test hooks of #299 (D-250): `configure` or `plan` of the device whose
// unit is given makes an allocation no system grants, so that a real
// std::bad_alloc meets the protocol's own catch.
struct AllocationFaults {
    std::optional<std::uint8_t> configure_unit;  // in `configure`
    std::optional<std::uint8_t> plan_unit;       // in `plan`
    // How many more times the plan fault fires, shared by the copies of
    // the protocol and taken on the loader thread; null: every time
    // (`--fail-plan-allocations N`; #301, D-292).
    std::shared_ptr<std::atomic<std::uint32_t>> plan_left;
};

// Asks for a block of half the address space, which no system maps:
// throws std::bad_alloc. The test hooks' failing allocation.
void allocate_what_no_system_grants();

class TestProtocol final : public FrameProtocol {
public:
    TestProtocol() noexcept = default;
    // `unwritable_shapes`: every point's raw shape is reported unwritable,
    // so that a configuration the compile takes is refused by
    // `check_writable_outputs` alone (`scada-drv-test --unwritable-shapes`;
    // the committee's delta on PR 254, item 1).
    // `not_run_rtu`: `configure` declares every `rtu` and `rtu_over_tcp`
    // channel not runnable, as a build without RTU framing does
    // (`scada-drv-test --not-run-rtu`; D-244).
    // `held_from`: `configure` holds every output whose target's first
    // register is at least this one (CompiledOutput::held, DI 8.2 check 3,
    // 0.15), as a build that cannot write part of a device yet does
    // (`scada-drv-test --held-from REGISTER`; D-258). The target's register
    // is one of the output's digested keys (D-214).
    explicit TestProtocol(bool unwritable_shapes, AllocationFaults faults = {},
                          bool not_run_rtu = false,
                          std::optional<std::uint32_t> held_from = {}) noexcept
        : unwritable_shapes_(unwritable_shapes),
          faults_(std::move(faults)),
          not_run_rtu_(not_run_rtu),
          held_from_(held_from) {}
    // Binds the Modbus addresses of a subset of Annex A
    // (`test_protocol_configure.cpp`), for the compile step's tests; most
    // tests build their configuration in code instead. An allocation
    // failure is RESOURCE_EXHAUSTED, caught here (DI 2.2; D-250).
    [[nodiscard]] Status configure(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept override;

    [[nodiscard]] DeviceCaps device_caps(
        const CompiledDevice& device) const noexcept override;
    [[nodiscard]] PointCaps point_caps(
        const CompiledPoint& point) const noexcept override;

    // Plans with `plan_blocks`: a point and its companions form one cluster.
    // An allocation failure is RESOURCE_EXHAUSTED, caught here (DI 2.2;
    // D-250).
    [[nodiscard]] Status plan(const CompiledDevice& device,
                              const ReadRules& read_rules,
                              ReadPlan& out) const noexcept override;

    SCADA_RT [[nodiscard]] EncodeResult encode(
        const CompiledDevice& device, ChannelState& channel,
        const Request& request, Attempt& attempt,
        TxBuffer& out) const noexcept override;

    SCADA_RT [[nodiscard]] FrameState frame_state(
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> received) const noexcept override;

    SCADA_RT [[nodiscard]] DecodeResult decode(
        const CompiledDevice& device, DeviceState& state,
        const Request& request, const Attempt& attempt,
        std::span<const std::byte> frame,
        SampleSink& out) const noexcept override;

private:
    // The bodies of `configure` and `plan`, which may throw std::bad_alloc.
    Status configure_throwing(const DriverConfig& config, CompiledConfig& out,
                              ConfigErrors& errors) const;
    Status plan_throwing(const CompiledDevice& device,
                         const ReadRules& read_rules, ReadPlan& out) const;

    bool unwritable_shapes_ = false;
    AllocationFaults faults_;
    bool not_run_rtu_ = false;
    std::optional<std::uint32_t> held_from_;
};

}  // namespace scada::driver::test

#endif  // SCADA_DRIVER_TESTS_TEST_PROTOCOL_H
