#ifndef SCADA_CONF_VALIDATION_STREAM_H
#define SCADA_CONF_VALIDATION_STREAM_H

// The stream the validation child writes to root through one pipe
// (configuration schemas 13.1, "The validation child"; decision D-205):
// framed parts, each with its own bound, then an end mark. An accepted
// tree:
//
//   part ids <n>\n<n bytes>           config_id and config_hash
//   part tag-set <n>\n<n bytes>       tag-set.json
//   part names <n>\n<n bytes>         tag-set-names.json
//   part expanded <process> <n>\n<n bytes>   each expanded file, in byte
//                                     order of the process
//   part report <n>\n<n bytes>        the report's lines
//   end\n
//
// The report comes last so that the child holds at most one expanded file:
// each is sent as it is written. A refused tree, or one the child could not
// validate, has the report and the end mark only.
//
// `<n>` is decimal, `0` or without a leading zero. Root
// takes the stream as outside input: `StreamReceiver` refuses it at the
// first byte out of this form, and writes each file part to a file of its
// own as it arrives, so that no part is held whole.

#include "scada/common/fd.h"
#include "scada/common/status.h"
#include "scada/conf/check_output.h"
#include "scada/conf/expanded_config.h"
#include "scada/conf/tag_set_names.h"
#include "scada/tag/tag_set_json.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace scada::conf {

enum class PartKind : std::uint8_t {
    REPORT,
    IDS,
    TAG_SET,
    NAMES,
    EXPANDED,
};

// The bound of each part (D-205): the report has the bound of a check's
// output (13.1), an expanded file the bound of its loader (13.3), the two
// tag set files the bounds of their readers.
inline constexpr std::size_t MAX_REPORT_PART = CHECK_OUTPUT_MAX_BYTES;
inline constexpr std::size_t MAX_IDS_PART = 256;
inline constexpr std::size_t MAX_TAG_SET_PART =
    scada::tag::MAX_TAG_SET_JSON_BYTES;
inline constexpr std::size_t MAX_NAMES_PART = MAX_TAG_SET_NAMES_BYTES;
inline constexpr std::size_t MAX_EXPANDED_PART = EXPANDED_MAX_BYTES;
// A header line, its line feed included.
inline constexpr std::size_t MAX_PART_HEADER = 64;

inline constexpr std::string_view END_MARK = "end\n";

// The bound of the whole stream for `processes` expanded files at most:
// every part at its bound, with its header, and the end mark.
[[nodiscard]] std::size_t max_stream_bytes(std::size_t processes) noexcept;

// The header of a part: `part <kind> [<name> ]<size>\n`. `name` is a process
// name for EXPANDED, empty for any other kind.
[[nodiscard]] std::string part_header(PartKind kind, std::string_view name,
                                      std::size_t size);

// The text of the ids part: `config_id\t<hex>\nconfig_hash\t<hex>\n`, each
// 64 lower-case hex digits.
[[nodiscard]] std::string ids_part(std::string_view config_id,
                                   std::string_view config_hash);

// What a stream held, once it was received whole.
struct ReceivedStream {
    // The report part's text (at most MAX_REPORT_PART bytes).
    std::string report;
    // The ids part, if the stream had one: each 64 lower-case hex digits.
    bool has_ids = false;
    std::string config_id;
    std::string config_hash;
    // The file parts written: tag-set.json, tag-set-names.json, and the
    // processes of `expanded/<process>.json`, in the order received.
    bool has_tag_set = false;
    bool has_names = false;
    std::vector<std::string> expanded;
};

// Root's side: takes the stream a chunk at a time (`ChildSpec::output_sink`)
// and writes its file parts below the directory `out_dir`, a version's
// `<n>.tmp` (13.2): `tag-set.json`, `tag-set-names.json` and
// `expanded/<process>.json`, the directory made 0700 and each file opened
// with openat(O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC), mode
// 0600, so that it is root's alone and nothing already there is followed or
// written over. The name of an expanded part is never used as a file name
// unless it is one of `processes`, root's own list (the review of 102c-5,
// B2). Not copied or moved: the sink holds a pointer to it.
class StreamReceiver {
public:
    StreamReceiver(int out_dir, std::span<const std::string> processes);
    StreamReceiver(const StreamReceiver&) = delete;
    StreamReceiver& operator=(const StreamReceiver&) = delete;
    StreamReceiver(StreamReceiver&&) = delete;
    StreamReceiver& operator=(StreamReceiver&&) = delete;
    ~StreamReceiver() = default;

    // Takes the next bytes of the stream. False, and false for every later
    // call, once the stream is refused (`refusal`) or a file could not be
    // written (`failure`).
    bool take(std::string_view chunk);

    // After the child ended: OK if the stream was whole, its end mark
    // included; otherwise the refusal, "the stream ended early" if it was
    // cut short.
    [[nodiscard]] bool complete() const noexcept;

    // Why the stream was refused, for CF-1012: "a part over its bound of
    // 1048576 bytes", "an expanded part of a process that is not one of the
    // unit's: <process, escaped>", ... Empty if it was not.
    [[nodiscard]] const std::string& refusal() const noexcept {
        return refusal_;
    }
    // A file root could not write: root's own failure, not the child's
    // (IO_ERROR, or ALREADY_EXISTS for a file already there).
    [[nodiscard]] const Status& failure() const noexcept { return failure_; }

    [[nodiscard]] const ReceivedStream& received() const noexcept {
        return received_;
    }

private:
    enum class State : std::uint8_t { HEADER, BODY, ENDED, STOPPED };

    bool header_line(std::string_view line);
    bool start_part(PartKind kind, std::string_view name, std::size_t size);
    bool body(std::string_view& chunk);
    bool finish_part();
    bool refuse(std::string reason);
    bool fail(Status status);

    int out_dir_;
    std::span<const std::string> processes_;
    State state_ = State::HEADER;
    std::string header_;
    PartKind kind_ = PartKind::REPORT;
    // The parts seen, so that each comes in its place and once.
    bool seen_report_ = false;
    std::size_t left_ = 0;
    std::string text_;
    Fd file_;
    Fd expanded_dir_;
    ReceivedStream received_;
    std::string refusal_;
    Status failure_;
};

}  // namespace scada::conf

#endif  // SCADA_CONF_VALIDATION_STREAM_H
