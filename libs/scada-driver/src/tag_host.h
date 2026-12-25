#ifndef SCADA_DRIVER_SRC_TAG_HOST_H
#define SCADA_DRIVER_SRC_TAG_HOST_H

// What the scan asks for one local channel's outputs, answered from the tags
// (driver interface contract 8.2, 8.13.2; #107, D-335, D-353). Review by a
// person: check 6 of a command, and when a fail-safe action starts.
//
//   - Check 6 again for an AUTO order (R-21): its area's panel input, read
//     now; it fails closed.
//   - Rules 1 and 2 of control lost, for the fail-safe table: the output's
//     mode tag, and how the process that owns `<output>.req_auto` reads.
//
// Everything is resolved by the main thread before the scan begins; on the
// scan thread it is tag reads and scada_proc_status, with no system call and
// no allocation.

#include "fail_safe.h"
#include "scada/common/realtime.h"
#include "scada/driver/compiled.h"
#include "scada/tag/scada_tag.h"
#include "scan_engine.h"
#include "tag_writer.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace scada::driver::detail {

// Where one output's control lost is read.
struct OutputWatch {
    // `<output>.mode`. SCADA_INVALID_HANDLE reads as no AUTO, so control is
    // never lost (8.13.2 rule 1: any other read of the mode is not AUTO).
    std::uint32_t mode = SCADA_INVALID_HANDLE;
    // The process that owns `<output>.req_auto`, resolved in the context.
    // Nothing reads DOWN, the safe side (rule 2).
    std::optional<std::uint16_t> controller;
};

// The same for a channel: `outputs[first[device] + output]`.
struct ChannelWatch {
    std::vector<std::size_t> first;  // one per device of the channel
    std::vector<OutputWatch> outputs;
};

class TagHost final : public ScanOrderHost {
public:
    // `ctx`, `channel`, `tags` and `refusals` are borrowed and outlive the
    // host. Allocates.
    TagHost(scada_ctx* ctx, const CompiledChannel& channel, TagWriter& tags,
            ChannelWatch watch, const RefusalHandover& refusals);

    SCADA_RT [[nodiscard]] bool auto_allowed(
        std::uint32_t device, std::uint32_t output) noexcept override;

    // One scada_proc_status per controller and `now`: the outputs of a
    // cycle that share a controller see one read of it.
    SCADA_RT void fail_safe_read(std::uint32_t device, std::uint32_t output,
                                 std::int64_t now,
                                 FailSafeRead& out) noexcept override;

private:
    // A controller and its read at `read_ns`.
    struct Controller {
        std::uint16_t process = 0;
        ControlRead read = ControlRead::DOWN;
        std::int64_t read_ns = std::numeric_limits<std::int64_t>::min();
        std::int64_t heartbeat_timeout_ns = 0;
    };

    SCADA_RT [[nodiscard]] const OutputWatch* watch_of(
        std::uint32_t device, std::uint32_t output) const noexcept;

    scada_ctx* ctx_;
    const CompiledChannel* channel_;
    TagWriter* tags_;
    ChannelWatch watch_;
    const RefusalHandover* refusals_;
    std::vector<Controller> controllers_;  // each once
};

}  // namespace scada::driver::detail

#endif  // SCADA_DRIVER_SRC_TAG_HOST_H
