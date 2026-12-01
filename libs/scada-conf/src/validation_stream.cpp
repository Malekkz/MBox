#include "scada/conf/validation_stream.h"

#include "scada/common/fd.h"
#include "scada/common/status.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace scada::conf {

namespace {

constexpr std::string_view PART = "part ";
constexpr std::string_view CONFIG_ID = "config_id\t";
constexpr std::string_view CONFIG_HASH = "config_hash\t";
constexpr std::size_t HASH_DIGITS = 64;
constexpr std::size_t MAX_SIZE_DIGITS = 20;
constexpr unsigned DECIMAL = 10;
constexpr mode_t FILE_MODE = 0600;
constexpr mode_t DIRECTORY_MODE = 0700;

struct KindName {
    PartKind kind;
    std::string_view name;
    std::size_t bound;
};
constexpr std::array<KindName, 5> KINDS{{
    {.kind = PartKind::REPORT, .name = "report", .bound = MAX_REPORT_PART},
    {.kind = PartKind::IDS, .name = "ids", .bound = MAX_IDS_PART},
    {.kind = PartKind::TAG_SET, .name = "tag-set", .bound = MAX_TAG_SET_PART},
    {.kind = PartKind::NAMES, .name = "names", .bound = MAX_NAMES_PART},
    {.kind = PartKind::EXPANDED,
     .name = "expanded",
     .bound = MAX_EXPANDED_PART},
}};

const KindName& kind_name(PartKind kind) noexcept {
    for (const KindName& entry : KINDS) {
        if (entry.kind == kind) {
            return entry;
        }
    }
    return KINDS.front();
}

// `text` with every byte that is not printable ASCII, and a backslash,
// written `\xHH`: the child's bytes in a reason.
std::string escaped(std::string_view text) {
    constexpr std::string_view DIGITS = "0123456789abcdef";
    constexpr unsigned char FIRST_PRINTABLE = 0x20;
    constexpr unsigned char LAST_PRINTABLE = 0x7E;
    constexpr unsigned HEX = 16;
    std::string out;
    for (const char chr : text) {
        const auto byte = static_cast<unsigned char>(chr);
        if (byte >= FIRST_PRINTABLE && byte <= LAST_PRINTABLE && chr != '\\') {
            out.push_back(chr);
        } else {
            out += "\\x";
            out.push_back(DIGITS[byte / HEX]);
            out.push_back(DIGITS[byte % HEX]);
        }
    }
    return out;
}

// A size field: `0`, or digits without a leading zero, at most `bound`.
std::optional<std::size_t> size_of(std::string_view text, std::size_t bound) {
    if (text.empty() || text.size() > MAX_SIZE_DIGITS ||
        (text.size() > 1 && text.front() == '0') ||
        !std::ranges::all_of(
            text, [](char chr) { return chr >= '0' && chr <= '9'; })) {
        return std::nullopt;
    }
    std::size_t value = 0;
    for (const char chr : text) {
        const auto digit = static_cast<std::size_t>(chr - '0');
        if (value > (bound - digit) / DECIMAL) {
            return std::nullopt;
        }
        value = value * DECIMAL + digit;
    }
    return value;
}

bool is_hash(std::string_view text) noexcept {
    return text.size() == HASH_DIGITS &&
           std::ranges::all_of(text, [](char chr) {
               return (chr >= '0' && chr <= '9') || (chr >= 'a' && chr <= 'f');
           });
}

Fd open_new(int dir, const std::string& name) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    return Fd(::openat(dir, name.c_str(),
                       O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                       FILE_MODE));
}

Fd open_expanded(int dir) {
    constexpr int FLAGS = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat has no other form
    return Fd(::openat(dir, "expanded", FLAGS));
}

Status write_failure(int error) {
    return error == EEXIST
               ? Status(StatusCode::ALREADY_EXISTS,
                        "a file of the validation is already there")
               : Status(StatusCode::IO_ERROR,
                        "a file of the validation could not be written");
}

}  // namespace

std::size_t max_stream_bytes(std::size_t processes) noexcept {
    return MAX_PART_HEADER + MAX_REPORT_PART + MAX_PART_HEADER + MAX_IDS_PART +
           MAX_PART_HEADER + MAX_TAG_SET_PART + MAX_PART_HEADER +
           MAX_NAMES_PART + processes * (MAX_PART_HEADER + MAX_EXPANDED_PART) +
           END_MARK.size();
}

std::string part_header(PartKind kind, std::string_view name,
                        std::size_t size) {
    std::string out(PART);
    out += kind_name(kind).name;
    out += ' ';
    if (kind == PartKind::EXPANDED) {
        out += name;
        out += ' ';
    }
    out += std::to_string(size);
    out += '\n';
    return out;
}

std::string ids_part(std::string_view config_id, std::string_view config_hash) {
    std::string out(CONFIG_ID);
    out += config_id;
    out += '\n';
    out += CONFIG_HASH;
    out += config_hash;
    out += '\n';
    return out;
}

StreamReceiver::StreamReceiver(int out_dir,
                               std::span<const std::string> processes)
    : out_dir_(out_dir), processes_(processes) {}

bool StreamReceiver::take(std::string_view chunk) {
    while (!chunk.empty()) {
        switch (state_) {
            case State::STOPPED:
                return false;
            case State::ENDED:
                return refuse("bytes after the end mark");
            case State::BODY:
                if (!body(chunk)) {
                    return false;
                }
                break;
            case State::HEADER: {
                const std::size_t line_end = chunk.find('\n');
                const std::size_t take = line_end == std::string_view::npos
                                             ? chunk.size()
                                             : line_end + 1;
                if (header_.size() + take > MAX_PART_HEADER) {
                    return refuse("a header longer than " +
                                  std::to_string(MAX_PART_HEADER) + " bytes");
                }
                header_ += chunk.substr(0, take);
                chunk.remove_prefix(take);
                if (line_end != std::string_view::npos) {
                    std::string line = std::move(header_);
                    header_.clear();
                    line.pop_back();
                    if (!header_line(line)) {
                        return false;
                    }
                }
                break;
            }
        }
    }
    return state_ != State::STOPPED;
}

bool StreamReceiver::complete() const noexcept {
    return state_ == State::ENDED;
}

bool StreamReceiver::header_line(std::string_view line) {
    if (line == END_MARK.substr(0, END_MARK.size() - 1)) {
        if (!seen_report_) {
            return refuse("the end mark before the report");
        }
        state_ = State::ENDED;
        return true;
    }
    if (!line.starts_with(PART)) {
        return refuse("a header that is not a part: " + escaped(line));
    }
    std::string_view rest = line.substr(PART.size());
    const std::size_t space = rest.find(' ');
    if (space == std::string_view::npos) {
        return refuse("a header without a size: " + escaped(line));
    }
    const std::string_view kind_text = rest.substr(0, space);
    rest.remove_prefix(space + 1);
    const KindName* kind = nullptr;
    for (const KindName& entry : KINDS) {
        if (entry.name == kind_text) {
            kind = &entry;
        }
    }
    if (kind == nullptr) {
        return refuse("a part of an unknown kind: " + escaped(kind_text));
    }
    std::string_view name;
    if (kind->kind == PartKind::EXPANDED) {
        const std::size_t name_end = rest.find(' ');
        if (name_end == std::string_view::npos) {
            return refuse("an expanded part without a process");
        }
        name = rest.substr(0, name_end);
        rest.remove_prefix(name_end + 1);
    }
    const std::optional<std::size_t> size = size_of(rest, kind->bound);
    if (!size) {
        return refuse("a part " + std::string(kind->name) +
                      " with a size that is not a number up to its bound "
                      "of " +
                      std::to_string(kind->bound) + " bytes: " + escaped(rest));
    }
    return start_part(kind->kind, name, *size);
}

bool StreamReceiver::start_part(PartKind kind, std::string_view name,
                                std::size_t size) {
    // Each part in its place: the report alone, for a refused tree; or ids,
    // tag-set, names, the expanded files in byte order of their process, and
    // the report last, for an accepted one. The end mark follows the report.
    bool in_place = false;
    switch (kind) {
        case PartKind::REPORT:
            in_place = !seen_report_ &&
                       (!received_.has_ids || received_.has_names);
            break;
        case PartKind::IDS:
            in_place = !seen_report_ && !received_.has_ids;
            break;
        case PartKind::TAG_SET:
            in_place = !seen_report_ && received_.has_ids &&
                       !received_.has_tag_set;
            break;
        case PartKind::NAMES:
            in_place = !seen_report_ && received_.has_tag_set &&
                       !received_.has_names;
            break;
        case PartKind::EXPANDED:
            in_place = !seen_report_ && received_.has_names &&
                       (received_.expanded.empty() ||
                        received_.expanded.back() < name);
            break;
    }
    if (!in_place) {
        return refuse("a part " + std::string(kind_name(kind).name) +
                      " out of its place");
    }
    kind_ = kind;
    left_ = size;
    text_.clear();
    switch (kind) {
        case PartKind::REPORT:
            seen_report_ = true;
            break;
        case PartKind::IDS:
            received_.has_ids = true;
            break;
        case PartKind::TAG_SET:
            received_.has_tag_set = true;
            file_ = open_new(out_dir_, "tag-set.json");
            break;
        case PartKind::NAMES:
            received_.has_names = true;
            file_ = open_new(out_dir_, "tag-set-names.json");
            break;
        case PartKind::EXPANDED: {
            if (std::ranges::find(processes_, name) == processes_.end()) {
                return refuse(
                    "an expanded part of a process that is not one "
                    "of the unit's: " +
                    escaped(name));
            }
            if (!expanded_dir_.valid()) {
                if (::mkdirat(out_dir_, "expanded", DIRECTORY_MODE) != 0) {
                    return fail(write_failure(errno));
                }
                expanded_dir_ = open_expanded(out_dir_);
                if (!expanded_dir_.valid()) {
                    return fail(write_failure(errno));
                }
            }
            received_.expanded.emplace_back(name);
            file_ = open_new(expanded_dir_.get(), std::string(name) + ".json");
            break;
        }
    }
    if ((kind == PartKind::TAG_SET || kind == PartKind::NAMES ||
         kind == PartKind::EXPANDED) &&
        !file_.valid()) {
        return fail(write_failure(errno));
    }
    state_ = State::BODY;
    if (left_ == 0) {
        return finish_part();
    }
    return true;
}

bool StreamReceiver::body(std::string_view& chunk) {
    const std::string_view bytes = chunk.substr(0, left_);
    chunk.remove_prefix(bytes.size());
    left_ -= bytes.size();
    if (file_.valid()) {
        std::string_view rest = bytes;
        while (!rest.empty()) {
            const ssize_t wrote =
                ::write(file_.get(), rest.data(), rest.size());
            if (wrote < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return fail(write_failure(errno));
            }
            rest.remove_prefix(static_cast<std::size_t>(wrote));
        }
    } else {
        text_ += bytes;
    }
    return left_ == 0 ? finish_part() : true;
}

bool StreamReceiver::finish_part() {
    state_ = State::HEADER;
    switch (kind_) {
        case PartKind::REPORT:
            received_.report = std::move(text_);
            break;
        case PartKind::IDS: {
            const std::string_view text = text_;
            const std::size_t id_end = text.find('\n');
            const std::string_view first = text.substr(0, id_end);
            const std::string_view second = id_end == std::string_view::npos
                                                ? std::string_view{}
                                                : text.substr(id_end + 1);
            if (!first.starts_with(CONFIG_ID) ||
                !second.starts_with(CONFIG_HASH) || !second.ends_with('\n') ||
                !is_hash(first.substr(CONFIG_ID.size())) ||
                !is_hash(
                    second.substr(CONFIG_HASH.size(),
                                  second.size() - CONFIG_HASH.size() - 1))) {
                return refuse("an ids part outside its form");
            }
            received_.config_id = std::string(first.substr(CONFIG_ID.size()));
            received_.config_hash = std::string(second.substr(
                CONFIG_HASH.size(), second.size() - CONFIG_HASH.size() - 1));
            break;
        }
        case PartKind::TAG_SET:
        case PartKind::NAMES:
        case PartKind::EXPANDED:
            // Written; the commit `fsync`s what it keeps (13.4).
            file_.reset();
            break;
    }
    text_.clear();
    return true;
}

bool StreamReceiver::refuse(std::string reason) {
    if (state_ != State::STOPPED) {
        refusal_ = std::move(reason);
        state_ = State::STOPPED;
    }
    file_.reset();
    return false;
}

bool StreamReceiver::fail(Status status) {
    if (state_ != State::STOPPED) {
        failure_ = status;
        state_ = State::STOPPED;
    }
    file_.reset();
    return false;
}

}  // namespace scada::conf
