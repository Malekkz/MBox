#ifndef SCADA_CONFCTL_BOOT_H
#define SCADA_CONFCTL_BOOT_H

// The boot oneshots of configuration schemas 13 (0.16; decision D-215):
// `scada-conf --recover`, before every service, and `scada-conf --observe`,
// after `scada-tagd`. Each runs as root under the store lock and logs every
// step; `services/scada-conf` only parses its option and calls one of them.

#include "scada/common/log.h"
#include "scada/common/result.h"
#include "scada/conf/tag_set.h"
#include "scada/confctl/context.h"
#include "scada/tag/tag_set.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace scada::confctl {

// The exit statuses of the oneshots (13). `--recover` gives 0 or 1.
// `--observe` gives all six; 2 to 5 are in its unit's
// `RestartPreventExitStatus=`, so the unit shows failed without a restart
// loop.
inline constexpr int BOOT_OK = 0;
// The oneshot's own failure: the store, the lock, memory. Restarted.
inline constexpr int BOOT_FAILED = 1;
// The check after a driver update refused the active version (13.1).
inline constexpr int BOOT_CHECK_REFUSED = 2;
// A version `scada-tagd` refused at boot, and no version to go back to
// (13.5).
inline constexpr int BOOT_NO_TARGET = 3;
// An automatic commit was refused: `active` stays (13.2, 13.3).
inline constexpr int BOOT_AUTOMATIC_REFUSED = 4;
// The switch back at boot could not write its history entry: nothing moved
// (13.5, the owner's ruling of 2026-12-03).
inline constexpr int BOOT_NOT_RECORDED = 5;

// The journal `MESSAGE_ID` of each record a query must find (13: each of
// the statuses 2 to 5 logs one), listed in services/scada-conf/README.md.
inline constexpr std::string_view MESSAGE_CHECK_REFUSED =
    "a16d6d33329840be98b5f8ec075a89e5";
inline constexpr std::string_view MESSAGE_NO_TARGET =
    "5a5208374bdf4d59914ce9f859a25ef5";
inline constexpr std::string_view MESSAGE_AUTOMATIC_REFUSED =
    "718cd677c17e4f8b873e1410afe74b1a";
inline constexpr std::string_view MESSAGE_NOT_RECORDED =
    "20d125a5651447138527d907a8f59ac5";
// The switch back at boot, done (NOTICE).
inline constexpr std::string_view MESSAGE_SWITCHED_BACK =
    "851bbf980c9a4abdb267f7bf61d5bf51";
// The automatic commit for changed generated tags refused, or the active
// tree refused by this build when looked at for them (ERROR, status 4;
// D-271).
inline constexpr std::string_view MESSAGE_GENERATED_REFUSED =
    "4cb197dc273d4ce4ac1d28088cc2eb1d";
// An automatic commit of a changed uid, format or generated tags, made
// (NOTICE).
inline constexpr std::string_view MESSAGE_AUTOMATIC_COMMIT =
    "740672cba29e4319899d2f9e53f78864";
// The first commit, refused (`--recover` exits 1).
inline constexpr std::string_view MESSAGE_FIRST_COMMIT_REFUSED =
    "814b9548b7254c62b404d948816d609f";

// The processes of `tag_set` whose service user (`scada-<process>`) now has
// another uid than the tag set holds, each as "<process>: <old> -> <new>"
// for the log, in the tag set's order; empty if none (13.2, 0.16). A
// missing user, uid 0, a uid past `scada::tag::MAX_UID` and a uid shared
// with another process of the tag set count as changed, with the checks of
// stage 6 (12.2), so this finds what building the tag set again would. An
// error when the lookup itself fails.
[[nodiscard]] Result<std::vector<std::string>> changed_uids(
    const conf::UidLookup& users, const scada::tag::TagSet& tag_set);

// `scada-conf --recover` (13): under the store lock, `confcommit::recover`
// after a boot (it completes a `reverting` or `reverting_at_boot`), then,
// in a store that never held a version, the first commit of
// `context.initial_tree` (origin `initial`, comment "first start"),
// validated through stage 7 and not observed. Returns BOOT_OK or
// BOOT_FAILED (a store it cannot read, a first-start tree refused); logs
// each step to `log`.
[[nodiscard]] int run_recover(const Context& context, Logger& log);

// `scada-conf --observe` (13): under the store lock, recovery as a command
// does it, then
// 1. an apply left `started` observed again for 30 s and recorded "after
//    restart" (13.4, 13.5);
// 2. the switch back at boot (13.5, 0.16): a valid refusal record of
//    `scada-tagd` for the tag set of `active`, with no generation (the
//    report source's own reader), switches `active` back to the newest
//    `applied` or `late` version, once per boot;
// 3. the automatic commit (13.2, 13.3, 0.16): when a service uid changed
//    (`changed_uids`) or `meta.json`'s `expanded_format` is not this
//    build's, the active tree is copied into `rechecked.tmp/`, validated
//    through stage 7 and committed again (origin `uid`, else `format`),
//    with the explicit flag past "nothing to commit", and its apply
//    observed; a refusal leaves `active` and is BOOT_AUTOMATIC_REFUSED;
// 4. the check after a driver update (13.1): each protocol whose installed
//    checker's build differs from `meta.json`'s `checked` is checked again
//    on the active version; a refusal is BOOT_CHECK_REFUSED.
// The first step that ends with a status other than BOOT_OK ends it, and
// that status is returned. Logs each step to `log`.
[[nodiscard]] int run_observe(const Context& context, Logger& log);

// The start timeouts of the oneshots' units, in seconds, from the limits of
// this build as `lock_times` computes them (13, 0.16; decision D-219).
// `deploy/systemd/scada-conf-*.service` carry these numbers, and a unit test
// holds each file to them.
struct BootTimes {
    // The copy of a tree, its syncs and the start of the process, which no
    // limit bounds: a fixed allowance on top of each sum.
    std::uint64_t allowance = 0;
    // The wait for the host lock of the checks (13.1), before each run of
    // the validation child or of the checks.
    std::uint64_t host_lock_wait = 0;
    // `--recover`: the store lock, then a first commit validated through
    // stage 7 (the host lock, the validation child and each protocol's
    // check) and not observed.
    std::uint64_t recover = 0;
    // `--observe`: the store lock, an apply left `started` observed again,
    // an automatic commit (the host lock, the child, the checks and its own
    // observation), then the checks after a driver update (the host lock
    // again, and the checks).
    std::uint64_t observe = 0;
};
[[nodiscard]] BootTimes boot_times();

// The oneshots on the unit: C-1 on the process's own credentials first
// (root, not set-user-id), then the unit's context (`UnitContext`), then
// `run_recover` or `run_observe`. BOOT_FAILED, logged, when the context
// cannot be loaded.
[[nodiscard]] int run_recover_on_unit(Logger& log);
[[nodiscard]] int run_observe_on_unit(Logger& log);

}  // namespace scada::confctl

#endif  // SCADA_CONFCTL_BOOT_H
