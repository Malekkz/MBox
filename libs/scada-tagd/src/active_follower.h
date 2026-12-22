#ifndef SCADA_TAGD_ACTIVE_FOLLOWER_H
#define SCADA_TAGD_ACTIVE_FOLLOWER_H

// How scada-tagd follows the version store's `active` link (configuration
// schemas 13.5; decision D-227): the inotify watch of the store directory,
// the look at the link every 5 s, and the number of the version it last
// handled, so that neither a repeated event nor the 5 s look acts twice on
// one version. Main thread only; not real-time.

#include "active_watch.h"

#include "scada/common/result.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/store.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace scada::tagd {

// The store of a unit (13.2).
inline constexpr std::string_view DEFAULT_STORE_DIR = "/var/lib/scada/conf";

// The look at `active` that does not wait for an event (13.5).
inline constexpr std::int64_t ACTIVE_LOOK_PERIOD_NS = 5'000'000'000;

// The value of `sys.proc.tagd.config_id` for a `config_id` (12.5): its
// first 64 bits, the first 16 hexadecimal digits read most significant
// first. Nothing for a text that is not 64 lower-case hexadecimal digits.
// The same rule as libscada-confcommit's and libscada-driver's
// `config_id_tag`, which this library does not link (D-227).
[[nodiscard]] std::optional<std::uint64_t> config_id_tag(
    std::string_view config_id) noexcept;

// What scada-tagd does with a version `active` names, while a generation
// runs (13.5).
enum class ActiveChange : std::uint8_t {
    // The same `config_hash` as the generation: a reload, or a switch back
    // to the version it runs. scada-tagd has nothing to apply (it has no
    // expanded file, 12.2), so R1 and R2 are one report: the version's
    // `config_id` with `config_state` 1.
    RELOAD,
    // Another `config_hash`: a generation change (G2), built while
    // scada-tagd runs, or refused with the old generation kept (D-228).
    GENERATION_CHANGE,
    // `meta.json`'s `config_id` is not a digest: nothing is written.
    BAD_CONFIG_ID,
};

// What to do with `meta` while the generation of `generation_hash` (64
// lower-case hexadecimal digits) runs. `config_id` is set for RELOAD.
struct ActiveDecision {
    ActiveChange change = ActiveChange::BAD_CONFIG_ID;
    std::uint64_t config_id = 0;
};
[[nodiscard]] ActiveDecision decide_change(const confstore::Meta& meta,
                                           std::string_view generation_hash);

// Whether a follower watches the store directory.
enum class FollowWatch : std::uint8_t {
    WATCH,
    // Only the 5 s look, as when the watch cannot be set up; for the tests
    // of that look.
    NO_WATCH,
};

// A change of the watch since the last `take_watch_news`.
enum class WatchNews : std::uint8_t {
    NONE,
    // The watch ended and could not be set up again: only the 5 s look
    // finds the changes until it is.
    LOST,
    // A new watch was set up at a 5 s look.
    RESTORED,
};

// Follows `active` in a store.
class ActiveFollower {
public:
    // Opens the store at `store_dir` and, with WATCH, watches its
    // directory. NOT_FOUND and the other errors of `confstore::Store::open`
    // if the store cannot be opened. A watch that cannot be set up is not
    // an error: `watching()` is false, the 5 s look finds the changes and
    // tries the watch again (D-227); `watch_detail` then says why.
    [[nodiscard]] static Result<ActiveFollower> open(
        const std::string& store_dir, std::string& watch_detail,
        FollowWatch watch = FollowWatch::WATCH);

    // Whether the store directory is watched now.
    [[nodiscard]] bool watching() const noexcept { return watch_.fd() >= 0; }

    // Whether the watch was lost or set up again since the last call; for
    // the log, once per change.
    [[nodiscard]] WatchNews take_watch_news() noexcept;

    // Looks at `active` if an event came, the watch was set up again, or
    // `now_ns` reached the next 5 s look (the first call always looks).
    // With WATCH, a 5 s look first sets up a watch that was lost or never
    // set up, as libscada-driver does (D-222, D-227).
    // Gives the version `active` names when it is another one than the one
    // last `handled`; nothing when there was nothing to look at, `active`
    // names the version handled, there is no `active` yet (13.5, the first
    // start), or the version went while it was opened (the next round
    // looks again). An error, with `detail`, when `active` or the version
    // is damaged; the next look tries again.
    [[nodiscard]] Result<std::optional<confstore::Version>> poll(
        std::int64_t now_ns, std::string& detail);

    // Whether the last `poll` looked at the store and found no `active`
    // (13.5, the first start): not after a round with nothing to look at,
    // an error or a version. scada-tagd ends a failing wait on it (D-321).
    [[nodiscard]] bool saw_no_active() const noexcept { return saw_no_active_; }

    // Records that the version `number` was handled: `poll` gives it no
    // more, until `active` names another one and then this one again.
    void handled(confstore::VersionNumber number) noexcept {
        handled_ = number;
    }

    // The version last handled; none before the first.
    [[nodiscard]] std::optional<confstore::VersionNumber> last_handled()
        const noexcept {
        return handled_;
    }

private:
    ActiveFollower(confstore::Store store, ActiveWatch watch,
                   std::string store_dir, FollowWatch mode) noexcept
        : store_(std::move(store)),
          watch_(std::move(watch)),
          store_dir_(std::move(store_dir)),
          mode_(mode),
          reported_watching_(watching()) {}

    confstore::Store store_;
    ActiveWatch watch_;
    std::string store_dir_;
    FollowWatch mode_;
    // `watching()` when its change was last taken.
    bool reported_watching_;
    std::optional<confstore::VersionNumber> handled_;
    // Set by the first `poll`.
    std::optional<std::int64_t> next_look_ns_;
    // What the last `poll` found (`saw_no_active`).
    bool saw_no_active_ = false;
};

}  // namespace scada::tagd

#endif  // SCADA_TAGD_ACTIVE_FOLLOWER_H
