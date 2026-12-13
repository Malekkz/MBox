#ifndef SCADA_DRIVER_SRC_BINDING_H
#define SCADA_DRIVER_SRC_BINDING_H

// What the compile asks of the code that owns a process's binding keys: a
// frame protocol (driver interface contract 2.2) or a HAL (13.5; D-251).
// The compile needs three things of either, so it depends on neither.

#include "scada/common/status.h"
#include "scada/driver/compiled.h"
#include "scada/driver/hal.h"
#include "scada/driver/plan.h"
#include "scada/driver/protocol.h"

namespace scada::driver::detail {

class Binding {
public:
    Binding() = default;
    virtual ~Binding() = default;
    Binding(const Binding&) = delete;
    Binding& operator=(const Binding&) = delete;
    Binding(Binding&&) = delete;
    Binding& operator=(Binding&&) = delete;

    // Compiles the binding keys into `out` (FrameProtocol::configure,
    // Hal::describe_channels). Out of memory: RESOURCE_EXHAUSTED.
    [[nodiscard]] virtual Status configure(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept = 0;
    // The point's raw shape can be written whole (8.4).
    [[nodiscard]] virtual bool writable_shape(
        const CompiledPoint& point) const noexcept = 0;
    // Plans the device's reads into `out` (6.3), whose `by_group` arrives
    // with one empty list per poll group.
    [[nodiscard]] virtual Status plan(const CompiledDevice& device,
                                      const ReadRules& rules,
                                      ReadPlan& out) const noexcept = 0;
    // Every output must come out of `configure` with an `at_start` (a
    // local output, 13.4): true for a HAL, false for a frame protocol.
    [[nodiscard]] virtual bool outputs_need_at_start() const noexcept = 0;
    // The frame protocol whose workers complete write lists at a stop, for
    // the stop-budget check (D-286); none for a HAL, whose writes are the
    // scan's.
    [[nodiscard]] virtual const FrameProtocol* frame_protocol()
        const noexcept = 0;
};

// A frame protocol's binding: its configure, point_caps and plan.
class ProtocolBinding final : public Binding {
public:
    explicit ProtocolBinding(const FrameProtocol& protocol) noexcept
        : protocol_(&protocol) {}
    [[nodiscard]] Status configure(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept override {
        return protocol_->configure(config, out, errors);
    }
    [[nodiscard]] bool writable_shape(
        const CompiledPoint& point) const noexcept override {
        return protocol_->point_caps(point).writable_shape;
    }
    [[nodiscard]] Status plan(const CompiledDevice& device,
                              const ReadRules& rules,
                              ReadPlan& out) const noexcept override {
        return protocol_->plan(device, rules, out);
    }
    [[nodiscard]] bool outputs_need_at_start() const noexcept override {
        return false;
    }
    [[nodiscard]] const FrameProtocol* frame_protocol()
        const noexcept override {
        return protocol_;
    }

private:
    const FrameProtocol* protocol_;
};

// A HAL's binding: describe_channels; every output line takes its value
// whole; the scan reads every input point each cycle, so a device has no
// planned requests (13.1).
class HalBinding final : public Binding {
public:
    explicit HalBinding(const Hal& hal) noexcept : hal_(&hal) {}
    [[nodiscard]] Status configure(
        const DriverConfig& config, CompiledConfig& out,
        ConfigErrors& errors) const noexcept override {
        return hal_->describe_channels(config, out, errors);
    }
    [[nodiscard]] bool writable_shape(
        const CompiledPoint& /*point*/) const noexcept override {
        return true;
    }
    [[nodiscard]] Status plan(const CompiledDevice& /*device*/,
                              const ReadRules& /*rules*/,
                              ReadPlan& /*out*/) const noexcept override {
        return {};
    }
    [[nodiscard]] bool outputs_need_at_start() const noexcept override {
        return true;
    }
    [[nodiscard]] const FrameProtocol* frame_protocol()
        const noexcept override {
        return nullptr;
    }

private:
    const Hal* hal_;
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_BINDING_H
