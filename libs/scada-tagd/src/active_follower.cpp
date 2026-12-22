#include "active_follower.h"

#include "scada/common/result.h"
#include "scada/common/status.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace scada::tagd {

namespace {

// The digits of `config_id` that make the tag (12.5).
constexpr std::size_t ID_TAG_DIGITS = 16;
constexpr unsigned HEX_BASE = 16;
constexpr unsigned DECIMAL_DIGITS = 10;

}  // namespace

std::optional<std::uint64_t> config_id_tag(
    std::string_view config_id) noexcept {
    if (config_id.size() != confstore::DIGEST_TEXT_BYTES) {
        return std::nullopt;
    }
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < config_id.size(); ++i) {
        const char chr = config_id[i];
        unsigned digit = 0;
        if (chr >= '0' && chr <= '9') {
            digit = static_cast<unsigned>(chr - '0');
        } else if (chr >= 'a' && chr <= 'f') {
            digit = static_cast<unsigned>(chr - 'a') + DECIMAL_DIGITS;
        } else {
            return std::nullopt;
        }
        if (i < ID_TAG_DIGITS) {
            value = (value * HEX_BASE) + digit;
        }
    }
    return value;
}

ActiveDecision decide_change(const confstore::Meta& meta,
                             std::string_view generation_hash) {
    if (meta.config_hash != generation_hash) {
        return {.change = ActiveChange::GENERATION_CHANGE};
    }
    const std::optional<std::uint64_t> tag = config_id_tag(meta.config_id);
    if (!tag.has_value()) {
        return {.change = ActiveChange::BAD_CONFIG_ID};
    }
    return {.change = ActiveChange::RELOAD, .config_id = *tag};
}

Result<ActiveFollower> ActiveFollower::open(const std::string& store_dir,
                                            std::string& watch_detail,
                                            FollowWatch watch) {
    Result<confstore::Store> store = confstore::Store::open(store_dir);
    if (!store.ok()) {
        return store.status();
    }
    if (watch == FollowWatch::NO_WATCH) {
        return ActiveFollower(std::move(store).value(), ActiveWatch(),
                              store_dir, watch);
    }
    Result<ActiveWatch> opened = ActiveWatch::open(store_dir);
    if (!opened.ok()) {
        watch_detail = std::string(opened.status().message());
        return ActiveFollower(std::move(store).value(), ActiveWatch(),
                              store_dir, watch);
    }
    return ActiveFollower(std::move(store).value(), std::move(opened).value(),
                          store_dir, watch);
}

WatchNews ActiveFollower::take_watch_news() noexcept {
    const bool now = watching();
    if (now == reported_watching_) {
        return WatchNews::NONE;
    }
    reported_watching_ = now;
    return now ? WatchNews::RESTORED : WatchNews::LOST;
}

Result<std::optional<confstore::Version>> ActiveFollower::poll(
    std::int64_t now_ns, std::string& detail) {
    saw_no_active_ = false;
    const ActiveWatch::Taken taken = watch_.take();
    const bool due = !next_look_ns_.has_value() || now_ns >= *next_look_ns_;
    if (!taken.look && !due) {
        return std::optional<confstore::Version>();
    }
    if (due) {
        next_look_ns_ = now_ns + ACTIVE_LOOK_PERIOD_NS;
        if (mode_ == FollowWatch::WATCH && !watching()) {
            // A watch lost (the store moved, removed or unmounted when it
            // could not be set up again) or never set up: tried again at
            // each look, which looks at `active` anyway.
            Result<ActiveWatch> again = ActiveWatch::open(store_dir_);
            if (again.ok()) {
                watch_ = std::move(again).value();
            }
        }
    }
    const Result<confstore::VersionNumber> number = store_.active_number();
    if (!number.ok() && number.status().code() == StatusCode::NOT_FOUND) {
        saw_no_active_ = true;
        return std::optional<confstore::Version>();  // no `active` yet
    }
    if (!number.ok()) {
        detail = "active: " + std::string(number.status().message());
        return number.status();
    }
    if (handled_ == number.value()) {
        return std::optional<confstore::Version>();
    }
    Result<confstore::Version> version = store_.open_version(number.value());
    if (!version.ok() && version.status().code() == StatusCode::NOT_FOUND) {
        // `active` moved on and retention removed the version meanwhile:
        // the move is an event, and the next round looks again.
        return std::optional<confstore::Version>();
    }
    if (!version.ok()) {
        detail = confstore::version_name(number.value()) + ": " +
                 std::string(version.status().message());
        return version.status();
    }
    return std::optional<confstore::Version>(std::move(version).value());
}

}  // namespace scada::tagd
