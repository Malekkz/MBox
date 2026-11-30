// What follows a write (driver interface contract 8.10; decision D-183):
// the tag of a write-only target. Review by a person: command handling.
//
// OK means only that the device accepted the write (8.10). A `wo` point is
// never polled, so its tag shows the value last written, UNCERTAIN and
// LOCAL_TIME: written, not confirmed. It is never GOOD, and never confirms
// the driver's own write (the committee on 6b-3, Q5).

#include "scada/driver/channel_engine.h"

#include "scada/driver/compiled.h"
#include "scada/driver/sample_processing.h"
#include "scada/driver/write_outcome.h"
#include "scada/tag/scada_tag.h"
#include "scada/tag/types.h"

#include <cstdint>

namespace scada::driver {

void ChannelEngine::written_end(const EngineOrder& order,
                                const Answer& answer) noexcept {
    if (answer.status != SCADA_RESULT_OK ||
        order.device >= channel_->devices.size()) {
        return;
    }
    const CompiledDevice& device = channel_->devices[order.device];
    if (order.output >= device.outputs.size()) {
        return;
    }
    const std::uint32_t point = device.outputs[order.output].point;
    if (point >= device.points.size() ||
        device.points[point].access != Access::WO ||
        !device.points[point].rules.has_tag) {
        return;
    }
    // The source time is the time of the OK (8.10), set by the owner.
    processed_ = ProcessedSample{
        .write_tag = true,
        .tag = TagWrite{.value = order.written,
                        .quality = tag::Quality::UNCERTAIN,
                        .flags = SCADA_FLAG_LOCAL_TIME,
                        .source_time_ns = clock_->realtime_ns()}};
    tags_->write_point(order.device, point, processed_);
}

}  // namespace scada::driver
