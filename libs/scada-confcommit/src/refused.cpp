// The refusal record of `scada-tagd` (configuration schemas 13.5, "G2
// refused with no generation"; decision D-210).

#include "scada/confcommit/refused.h"

#include "scada/common/fd.h"
#include "scada/common/json_strings.h"
#include "scada/common/result.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <functional>
#include <map>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace scada::confcommit {

namespace {

constexpr std::string_view FORMAT = "scada-tagd-refused";
constexpr std::string_view FORMAT_VERSION = "1";
constexpr std::size_t HASH_DIGITS = 64;
// A boot id is a UUID: 36 characters, then a line break.
constexpr std::size_t MAX_BOOT_ID_BYTES = 64;
// `time_ms`: at most the digits of a 64-bit number.
constexpr std::size_t MAX_TIME_DIGITS = 19;
constexpr mode_t PERMISSION_BITS = 07777;

// Reads all of `file`, refusing more than `limit` bytes. Nothing on error.
std::optional<std::string> read_bounded(int file, std::size_t limit) {
    std::string text;
    std::array<char, MAX_REFUSED_BYTES + 1> buffer{};
    while (true) {
        const ssize_t got = ::read(file, buffer.data(), buffer.size());
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            return std::nullopt;
        }
        if (got == 0) {
            return text;
        }
        const auto count = static_cast<std::size_t>(got);
        if (text.size() + count > limit) {
            return std::nullopt;
        }
        text.append(buffer.data(), count);
    }
}

// This boot's id, from `path`, without its line break; empty if unreadable.
std::string boot_id(const std::string& path) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
    const Fd file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOCTTY));
    if (!file.valid()) {
        return {};
    }
    std::optional<std::string> text =
        read_bounded(file.get(), MAX_BOOT_ID_BYTES);
    if (!text.has_value()) {
        return {};
    }
    while (!text->empty() && text->back() == '\n') {
        text->pop_back();
    }
    return std::move(text).value();
}

bool is_hash(std::string_view text) {
    return text.size() == HASH_DIGITS &&
           std::ranges::all_of(text, [](char chr) {
               return (chr >= '0' && chr <= '9') || (chr >= 'a' && chr <= 'f');
           });
}

bool is_decimal(std::string_view text) {
    return !text.empty() && text.size() <= MAX_TIME_DIGITS &&
           std::ranges::all_of(
               text, [](char chr) { return chr >= '0' && chr <= '9'; });
}

// The members of a flat object of strings, each key once; nothing if the
// text is anything else.
std::optional<std::map<std::string, std::string, std::less<>>> members_of(
    std::string_view text) {
    json::ReaderLimits limits;
    limits.bytes = MAX_REFUSED_BYTES;
    limits.depth = 1;
    limits.string_bytes = MAX_REFUSED_BYTES;
    json::Reader reader(text, limits);
    Result<json::Token> token = reader.next();
    if (!token.ok() || token.value() != json::Token::BEGIN_OBJECT) {
        return std::nullopt;
    }
    std::map<std::string, std::string, std::less<>> members;
    while (true) {
        token = reader.next();
        if (!token.ok()) {
            return std::nullopt;
        }
        if (token.value() == json::Token::END_OBJECT) {
            break;
        }
        if (token.value() != json::Token::KEY) {
            return std::nullopt;
        }
        std::string key(reader.text());
        token = reader.next();
        if (!token.ok() || token.value() != json::Token::STRING) {
            return std::nullopt;
        }
        // A key given twice is no record, never one of the two kept.
        if (!members.emplace(std::move(key), std::string(reader.text()))
                 .second) {
            return std::nullopt;
        }
    }
    token = reader.next();
    if (!token.ok() || token.value() != json::Token::END) {
        return std::nullopt;
    }
    return members;
}

RefusalReading ignored(std::string why) {
    RefusalReading reading;
    reading.ignored = std::move(why);
    return reading;
}

// The checks of the opened file and its bytes.
RefusalReading check_file(int file, const RefusedRecordPlace& place,
                          std::string_view active_config_hash) {
    struct stat info {};
    if (::fstat(file, &info) != 0) {
        return ignored("it cannot be read");
    }
    if (!S_ISREG(info.st_mode)) {
        return ignored("it is not a regular file");
    }
    if (info.st_uid != place.tagd_uid) {
        return ignored("it is not owned by scada-tagd");
    }
    if ((info.st_mode & PERMISSION_BITS) != REFUSED_MODE) {
        return ignored("its mode is not 0640");
    }
    if (static_cast<std::size_t>(info.st_size) > MAX_REFUSED_BYTES) {
        return ignored("it is larger than 4 KiB");
    }
    const std::optional<std::string> text =
        read_bounded(file, MAX_REFUSED_BYTES);
    if (!text.has_value()) {
        return ignored("it does not read whole within 4 KiB");
    }
    const auto members = members_of(text.value());
    constexpr std::size_t KEYS = 6;
    if (!members.has_value() || members->size() != KEYS) {
        return ignored("it is not a refusal record");
    }
    const auto field = [&members](std::string_view key) -> std::string_view {
        const auto found = members->find(key);
        return found == members->end() ? std::string_view()
                                       : std::string_view(found->second);
    };
    if (field("format") != FORMAT ||
        field("format_version") != FORMAT_VERSION ||
        !is_hash(field("config_hash")) || !is_decimal(field("time_ms")) ||
        field("reason").size() > MAX_REFUSED_REASON_BYTES ||
        !members->contains("boot_id") || !members->contains("reason")) {
        return ignored("it is not a refusal record");
    }
    if (field("config_hash") != active_config_hash) {
        return ignored("it refuses another tag set than that of active");
    }
    const std::string boot = boot_id(place.boot_id_path);
    if (boot.empty() || field("boot_id") != boot) {
        return ignored("it is not of this boot");
    }
    RefusalReading reading;
    reading.record =
        RefusedRecord{.config_hash = std::string(field("config_hash")),
                      .boot_id = std::string(field("boot_id")),
                      .time_ms = std::string(field("time_ms")),
                      .reason = std::string(field("reason"))};
    return reading;
}

}  // namespace

RefusalReading read_tagd_refusal(const RefusedRecordPlace& place,
                                 std::string_view active_config_hash) {
    try {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open has no other form
        const Fd file(::open(place.path.c_str(), O_RDONLY | O_NOFOLLOW |
                                                     O_NONBLOCK | O_CLOEXEC |
                                                     O_NOCTTY));
        if (!file.valid()) {
            return errno == ENOENT ? RefusalReading{}
                                   : ignored("it cannot be opened");
        }
        return check_file(file.get(), place, active_config_hash);
    } catch (const std::bad_alloc&) {
        // Saying why would allocate too: no record, as for any doubt.
        return {};
    }
}

}  // namespace scada::confcommit
