#include "tag_host.h"

#include "fail_safe.h"
#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/tag/scada_tag.h"
#include "scan_engine.h"
#include "tag_writer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace scada::driver::detail {

namespace {

constexpr std::int64_t NS_PER_MS = 1'000'000;

}  // namespace

TagHost::TagHost(scada_ctx* ctx, const CompiledChannel& channel,
                 TagWriter& tags, ChannelWatch watch,
                 const RefusalHandover& refusals)
    : ctx_(ctx),
      channel_(&channel),
      tags_(&tags),
      watch_(std::move(watch)),
      refusals_(&refusals) {
    for (const OutputWatch& output : watch_.outputs) {
        if (output.controller.has_value() &&
            std::ranges::find(controllers_, *output.controller,
                              &Controller::process) == controllers_.end()) {
            controllers_.push_back(Controller{.process = *output.controller});
        }
    }
}

SCADA_RT bool TagHost::auto_allowed(std::uint32_t device,
                                    std::uint32_t output) noexcept {
    return auto_allowed_now(*channel_, *tags_, device, output);
}

SCADA_RT const OutputWatch* TagHost::watch_of(
    std::uint32_t device, std::uint32_t output) const noexcept {
    if (device >= watch_.first.size()) {
        return nullptr;
    }
    const std::size_t index = watch_.first[device] + output;
    const std::size_t end = device + 1 < watch_.first.size()
                                ? watch_.first[device + 1]
                                : watch_.outputs.size();
    return index < end ? &watch_.outputs[index] : nullptr;
}

SCADA_RT void TagHost::fail_safe_read(std::uint32_t device,
                                      std::uint32_t output, std::int64_t now,
                                      FailSafeRead& out) noexcept {
    out = FailSafeRead{};
    const OutputWatch* const watch = watch_of(device, output);
    if (watch == nullptr) {
        return;
    }
    if (watch->mode != SCADA_INVALID_HANDLE) {
        out.mode.code = scada_tag_read(ctx_, watch->mode, &out.mode.value);
    }
    if (!watch->controller.has_value()) {
        return;
    }
    for (Controller& each : controllers_) {
        if (each.process != *watch->controller) {
            continue;
        }
        if (each.read_ns != now) {
            scada_proc_status_t status{};
            const int code = scada_proc_status(ctx_, each.process, &status);
            each.read = read_control(code, status, *refusals_, now);
            each.heartbeat_timeout_ns =
                static_cast<std::int64_t>(status.heartbeat_timeout_ms) *
                NS_PER_MS;
            each.read_ns = now;
        }
        out.control = each.read;
        out.heartbeat_timeout_ns = each.heartbeat_timeout_ns;
        return;
    }
}

}  // namespace scada::driver::detail
