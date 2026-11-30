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
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace scada::confstore {

// The most entries `versions/` may hold for `list_versions`:
// `conf.keep_versions` (at most 1,000), the versions kept beside them
// (13.2) and the `.tmp` and `.del` of a power cut, with room to spare.
inline constexpr std::size_t MAX_VERSION_ENTRIES = 10'000;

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
    // version does not exist; DATA_CORRUPT if its `meta.json` is refused or
    // names another version.
    [[nodiscard]] Result<Version> open_version(VersionNumber number) const;

    // The version `active` names, opened as by `open_version`. A switch of
    // `active` between reading the link and opening the directory gives the
    // version the link named when it was read, whole.
    [[nodiscard]] Result<Version> open_active() const;

    // Every entry of `versions/`, classified, in no particular order.
    // OUT_OF_RANGE over MAX_VERSION_ENTRIES.
    [[nodiscard]] Result<std::vector<VersionEntry>> list_versions() const;

    // The version whose expanded files belong to the generation of
    // `config_hash` (13.5, "the expanded file of a generation"): the active
    // one if its `config_hash` matches, else the newest version not newer
    // than the active one whose `meta.json` carries it. A version whose
    // `meta.json` is refused is passed over, so a damaged version never
    // hides an older match. NOT_FOUND if none matches (13.5, "no matching
    // version"); the errors of `open_active` for the active one.
    [[nodiscard]] Result<Version> version_for_generation(
        std::string_view config_hash) const;

private:
    explicit Store(Fd dir) noexcept : dir_(std::move(dir)) {}

    Fd dir_;
};

// Reads the regular file `name` in the directory `dir` whole, at most
// `max_bytes`. A link is not followed. NOT_FOUND if it does not exist;
// FAILED_PRECONDITION if it is not a regular file; OUT_OF_RANGE over
// `max_bytes`, before reading; IO_ERROR if it changes size while read.
[[nodiscard]] Result<std::string> read_file_at(int dir, const std::string& name,
                                               std::size_t max_bytes);

}  // namespace scada::confstore

#endif  // SCADA_CONFSTORE_STORE_H
