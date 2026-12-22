// How a driver waits at its start (see start_wait.h).

#include "start_wait.h"

#include "scada/common/log.h"
#include "scada/common/status.h"
#include "scada/tag/scada_tag.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <new>
#include <string_view>

namespace scada::driver::detail {

std::int64_t next_backoff_ns(std::int64_t current_ns) noexcept {
    if (current_ns >= MAX_BACKOFF_NS / 2) {
        return MAX_BACKOFF_NS;
    }
    return std::clamp<std::int64_t>(current_ns * 2, FIRST_BACKOFF_NS,
                                    MAX_BACKOFF_NS);
}

AttachVerdict attach_verdict(int code, int error_number) noexcept {
    switch (code) {
        case SCADA_OK:
            return AttachVerdict::ATTACHED;
        case SCADA_E_NOT_FOUND:
            return AttachVerdict::IDLE;
        case SCADA_E_RETIRING:
        // SCADA_E_TAGD_DOWN is a guard: attach never returns it today (TD
        // 11.2 lists its codes). A stopped scada-tagd's generation stays
        // attachable (TD 10.1), and only `scada_tag_status` reports it down
        // (#281).
        case SCADA_E_TAGD_DOWN:
            return AttachVerdict::WAIT;
        case SCADA_E_IO:
            // ENOENT: no base directory or no `current`; EAGAIN: the
            // generation is not running yet (TD 11.2).
            return error_number == ENOENT || error_number == EAGAIN
                       ? AttachVerdict::WAIT
                       : AttachVerdict::FAULT;
        default:
            return AttachVerdict::FAULT;
    }
}

LogLevel retained_log_level(const scada_retain_status_t& status) noexcept {
    return status.final_waits_expired > 0 || status.files_rejected > 0 ||
                   status.directory_unusable > 0 ||
                   status.ambiguous_restores > 0
               ? LogLevel::WARNING
               : LogLevel::INFO;
}

bool reload_failure_passes(const Status& status) noexcept {
    return status.code() == StatusCode::RESOURCE_EXHAUSTED;
}

HoldVerdict hold_verdict(const Status& store, const Status& file,
                         bool same_config_id) noexcept {
    if (!store.ok()) {
        // The owner's ruling Q14 on #301, narrowing 10A: as the load's
        // passing(), only an I/O error or exhaustion passes; a store denied,
        // missing or not a directory is a deployment fault a retry does
        // not mend.
        const bool passes = store.code() == StatusCode::IO_ERROR ||
                            store.code() == StatusCode::RESOURCE_EXHAUSTED;
        return {.held = false,
                .passes = passes,
                .reason = passes ? "the store cannot be opened"
                                 : "the store cannot be opened, and a retry "
                                   "will not open it"};
    }
    if (!file.ok()) {
        if (file.code() == StatusCode::RESOURCE_EXHAUSTED) {
            // Memory or a descriptor; the message is a literal.
            return {.held = false, .passes = true, .reason = file.message()};
        }
        if (file.code() == StatusCode::IO_ERROR) {
            // The owner's ruling 12A on #301: as the load's I/O errors.
            return {.held = false,
                    .passes = true,
                    .reason =
                        "the running configuration's file cannot be "
                        "read now"};
        }
        return {.held = false,
                .passes = false,
                .reason = "the running configuration cannot be held"};
    }
    if (!same_config_id) {
        return {.held = false,
                .passes = false,
                .reason =
                    "the running configuration's file is of another "
                    "config_id"};
    }
    return {.held = true, .passes = false, .reason = {}};
}

StoreOpenVerdict store_open_verdict(StatusCode code) noexcept {
    switch (code) {
        case StatusCode::FAILED_PRECONDITION:
        case StatusCode::PERMISSION_DENIED:
            return StoreOpenVerdict::REFUSE_UNUSABLE;
        case StatusCode::IO_ERROR:
        case StatusCode::RESOURCE_EXHAUSTED:
            return StoreOpenVerdict::IDLE_PASSING;
        default:
            return StoreOpenVerdict::IDLE;
    }
}

namespace {

std::int64_t saturating_add(std::int64_t base, std::int64_t delta) noexcept {
    if (delta > 0 && base > std::numeric_limits<std::int64_t>::max() - delta) {
        return std::numeric_limits<std::int64_t>::max();
    }
    return base + delta;
}

}  // namespace

FailingEpisode::FailingEpisode(std::int64_t period_ns,
                               std::int64_t first_delay_ns) noexcept
    : period_ns_(period_ns),
      first_delay_ns_(std::clamp<std::int64_t>(
          first_delay_ns, 0, std::max<std::int64_t>(period_ns, 0))) {}

bool FailingEpisode::failed(std::string_view reason, std::string_view config_id,
                            std::int64_t now_ns,
                            std::int64_t wall_ns) noexcept {
    const bool begins = count_ == 0;
    if (begins) {
        first_wall_ns_ = wall_ns;
        first_ns_ = now_ns;
        due_ns_ = saturating_add(now_ns, first_delay_ns_);
        if (last_warning_ns_.has_value()) {
            // At most one WARNING a period across episodes (D-327).
            due_ns_ = std::max(due_ns_,
                               saturating_add(*last_warning_ns_, period_ns_));
        }
        warned_ = false;
    }
    if (count_ < std::numeric_limits<std::uint64_t>::max()) {
        ++count_;
    }
    try {
        reason_.assign(reason);
        config_id_.assign(config_id);
    } catch (const std::bad_alloc&) {
        // None without the memory: the record is for a person.
        reason_.clear();
        config_id_.clear();
    }
    return begins;
}

std::int64_t FailingEpisode::due_ns() const noexcept {
    return active() ? due_ns_ : std::numeric_limits<std::int64_t>::max();
}

bool FailingEpisode::warning_due(std::int64_t now_ns) noexcept {
    if (!active() || now_ns < due_ns_) {
        return false;
    }
    // From now, not from the time missed: no burst after a long wait.
    due_ns_ = saturating_add(now_ns, period_ns_);
    last_warning_ns_ = now_ns;
    warned_ = true;
    return true;
}

bool FailingEpisode::end() noexcept {
    const bool warned = active() && warned_;
    count_ = 0;
    warned_ = false;
    first_wall_ns_ = 0;
    first_ns_ = 0;
    due_ns_ = 0;
    return warned;
}

std::array<char, UTC_TEXT_SIZE> utc_text(std::int64_t realtime_ns) noexcept {
    using std::chrono::days;
    using std::chrono::floor;
    using std::chrono::seconds;
    using Ns = std::chrono::nanoseconds;
    // The years four digits hold; a time outside them is clamped.
    constexpr std::chrono::year FIRST_YEAR{0};
    constexpr std::chrono::year LAST_YEAR{9999};
    const std::chrono::sys_seconds first{
        std::chrono::sys_days{FIRST_YEAR / std::chrono::January / 1}};
    const std::chrono::sys_seconds last =
        std::chrono::sys_days{LAST_YEAR / std::chrono::December / 31} +
        days{1} - seconds{1};
    const std::chrono::sys_seconds instant =
        std::clamp(floor<seconds>(std::chrono::sys_time<Ns>(Ns(realtime_ns))),
                   first, last);
    const std::chrono::sys_days day = floor<days>(instant);
    const std::chrono::year_month_day date{day};
    const std::chrono::hh_mm_ss<seconds> time{instant - day};
    std::array<char, UTC_TEXT_SIZE> text{};
    std::size_t next = 0;
    // `value` in `width` decimal digits, the last digit first.
    const auto put = [&](unsigned value, std::size_t width, char after) {
        constexpr unsigned BASE = 10;
        for (std::size_t digit = width; digit > 0; --digit) {
            text.at(next + digit - 1) = static_cast<char>('0' + value % BASE);
            value /= BASE;
        }
        next += width;
        text.at(next) = after;
        ++next;
    };
    constexpr std::size_t YEAR_DIGITS = 4;
    constexpr std::size_t FIELD_DIGITS = 2;
    put(static_cast<unsigned>(static_cast<int>(date.year())), YEAR_DIGITS, '-');
    put(static_cast<unsigned>(date.month()), FIELD_DIGITS, '-');
    put(static_cast<unsigned>(date.day()), FIELD_DIGITS, 'T');
    put(static_cast<unsigned>(time.hours().count()), FIELD_DIGITS, ':');
    put(static_cast<unsigned>(time.minutes().count()), FIELD_DIGITS, ':');
    put(static_cast<unsigned>(time.seconds().count()), FIELD_DIGITS, 'Z');
    return text;
}

}  // namespace scada::driver::detail
