#ifndef SCADA_CONFSTORE_STORE_H
#define SCADA_CONFSTORE_STORE_H

// Reading the version store (configuration schemas contract 13.2, 13.5):
// which version `active` names, a version opened once so that two reads
// never mix versions, and the version whose expanded files belong to a
// generation. Nothing here writes the store.

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/records.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confstore {

// The most versions, `.tmp` and `.del` entries `versions/` may hold for
// `list_versions`: `conf.keep_versions` (at most 1,000), the versions kept
// beside them (13.2) and those of a power cut, with room to spare. Other
// entries do not count, so that junk in the directory cannot stop a
// service at start.
inline constexpr std::size_t MAX_VERSION_ENTRIES = 10'000;

// How many names of ignored entries a listing keeps for the log.
inline constexpr std::size_t MAX_IGNORED_NAMES = 16;

// The entries of `versions/`.
struct VersionListing {
    // Versions, `.tmp` and `.del` entries, in no particular order.
    std::vector<VersionEntry> entries;
    // Entries of any other name: not read, to be logged by the caller.
    std::size_t ignored = 0;
    // The first MAX_IGNORED_NAMES of them.
    std::vector<std::string> ignored_names;
};

// What `version_for_generation` saw, for the caller's log.
struct ChoiceReport {
    // Versions passed over because they were gone when opened (removed by
    // retention since the listing), newest first.
    std::vector<VersionNumber> passed_over;
    // The version whose error was returned; 0 if none, or if the error was
    // not about one version.
    VersionNumber failed = 0;
};

// A version directory opened once (13.5): its files are read through `dir`,
// never through `active` again.
struct Version {
    VersionNumber number = 0;
    // The directory `versions/<n>`, opened read-only.
    Fd dir;
    // Its `meta.json`; `meta.version` equals `number`.
    Meta meta;
};

// The store's root directory, opened once. Moves; does not copy.
class Store {
public:
    // Opens `root` (DEFAULT_STORE_ROOT on a unit). NOT_FOUND if it does not
    // exist; FAILED_PRECONDITION if it is not a directory; IO_ERROR or
    // PERMISSION_DENIED as the system reports.
    [[nodiscard]] static Result<Store> open(const std::string& root);

    // The descriptor of the root, for the code that writes the store.
    [[nodiscard]] int descriptor() const noexcept { return dir_.get(); }

    // The version `active` names. NOT_FOUND if there is no `active` (the
    // first start, 13.5); DATA_CORRUPT if it is not a link of the form
    // `versions/<n>`.
    [[nodiscard]] Result<VersionNumber> active_number() const;

    // Opens `versions/<number>` and reads its `meta.json`. NOT_FOUND if the
    // version does not exist, also if it went while it was read (retention
    // renamed it to `<n>.del` and is emptying it: its meta.json is missing,
    // and `versions/<n>` is no longer there); DATA_CORRUPT if its
    // `meta.json` is refused or names another version while the version is
    // still in its place.
    [[nodiscard]] Result<Version> open_version(VersionNumber number) const;

    // The version `active` names, opened as by `open_version`. A switch of
    // `active` between reading the link and opening the directory gives the
    // version the link named when it was read, whole. NOT_FOUND only when
    // there is no `active` (the first start); UNAVAILABLE when the version
    // the link named is gone by the time it is opened (`active` moved on
    // and retention removed it): read the link again.
    [[nodiscard]] Result<Version> open_active() const;

    // The entries of `versions/`. OUT_OF_RANGE over MAX_VERSION_ENTRIES
    // versions, `.tmp` and `.del` entries.
    [[nodiscard]] Result<VersionListing> list_versions() const;

    // The version whose expanded files belong to the generation of
    // `config_hash` (13.5, "the expanded file of a generation"): the active
    // one if its `config_hash` matches, else the newest version not newer
    // than the active one whose `meta.json` carries it. Only a version that
    // is gone when opened is passed over (listed in `report`). Any other
    // error, a damaged version included, is returned and names the version
    // in `report.failed`: the store fails closed, as 13.5 does for a
    // damaged store, rather than give an older version with the same hash
    // and other addresses or fail-safe actions. NOT_FOUND if none matches
    // (13.5, "no matching version"); the errors of `open_active` for the
    // active one.
    [[nodiscard]] Result<Version> version_for_generation(
        std::string_view config_hash, ChoiceReport& report) const;

    // The points where another process can change the store under a
    // reader: before a listed version is opened, and between opening its
    // directory and reading its `meta.json`.
    enum class ReadStep : std::uint8_t { BEFORE_OPEN, BEFORE_META };

    // For tests only: `hook` runs at each ReadStep with the version's
    // number, so that a test can remove a version there as retention would.
    // Nothing else sets it.
    void set_step_hook_for_test(
        std::function<void(ReadStep, VersionNumber)> hook) {
        step_hook_ = std::move(hook);
    }

private:
    explicit Store(Fd dir) noexcept : dir_(std::move(dir)) {}

    void step(ReadStep where, VersionNumber number) const {
        if (step_hook_) {
            step_hook_(where, number);
        }
    }

    Fd dir_;
    std::function<void(ReadStep, VersionNumber)> step_hook_;
};

// Reads the regular file `name` in the directory `dir` whole, at most
// `max_bytes`. A link is not followed. NOT_FOUND if it does not exist;
// FAILED_PRECONDITION if it is not a regular file; OUT_OF_RANGE over
// `max_bytes`, before reading; IO_ERROR if it changes size while read.
[[nodiscard]] Result<std::string> read_file_at(int dir, const std::string& name,
                                               std::size_t max_bytes);

}  // namespace scada::confstore

#endif  // SCADA_CONFSTORE_STORE_H
