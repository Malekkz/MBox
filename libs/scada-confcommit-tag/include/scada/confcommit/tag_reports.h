#ifndef SCADA_CONFCOMMIT_TAG_REPORTS_H
#define SCADA_CONFCOMMIT_TAG_REPORTS_H

// The reports of an apply as the tag database holds them (configuration
// schemas contract 12.5, 13.5; tag database contract 11.4): the source the
// observer of `libscada-confcommit` reads on a unit, over
// `scada_tag_observe`. Its own small library so that recovery and the unit
// tests of `libscada-confcommit` need no tag library (decision D-210).

#include "scada/common/result.h"
#include "scada/confcommit/observe.h"
#include "scada/confstore/layout.h"
#include "scada/confstore/store.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

struct scada_ctx;

namespace scada::confcommit {

// Where the tag database is: on a unit its defaults, in a test its own.
struct TagDatabasePlace {
    // Empty: the tag library's default, /dev/shm/scada.
    std::string base_dir;
    // -1: the uid of the user `scada-tagd`.
    std::int64_t tagd_uid = -1;
};

// Observes the generation now current, read-only: it creates no file,
// takes no lock and writes nothing to shared memory, as any observer
// (tag database contract 11.4). A generation change (`current` naming
// another generation, or the old one retiring) is followed at the next
// call: the context is detached, observed again and its handles resolved
// again. With no generation there is nothing to read. A value counts only
// if it reads without error, with the tag's type, and not BAD (a dead
// owner's last value is no report). A process's id and state are taken
// together only as `consistent_reading` allows (#289, decision D-232).
class TagReportSource final : public ReportSource {
public:
    explicit TagReportSource(TagDatabasePlace place = {});
    ~TagReportSource() override;
    TagReportSource(const TagReportSource&) = delete;
    TagReportSource& operator=(const TagReportSource&) = delete;
    TagReportSource(TagReportSource&&) = delete;
    TagReportSource& operator=(TagReportSource&&) = delete;

    // The process names of `versions/<version>/tag-set.json`, read as
    // outside input with the tag library's parser and bounds.
    [[nodiscard]] Result<std::vector<std::string>> processes(
        const confstore::Store& store, VersionNumber version) override;
    [[nodiscard]] std::optional<std::string> generation_hash() override;
    [[nodiscard]] ProcessReading read(const std::string& process) override;

private:
    // Observes the current generation if not yet, or again after a change.
    // False if there is none.
    bool ensure_observed();
    void detach() noexcept;
    // The handle of `name` in this context, resolved once; none if the
    // generation does not hold it.
    std::optional<std::uint32_t> handle_of(const std::string& name);

    TagDatabasePlace place_;
    scada_ctx* ctx_ = nullptr;
    // Handles resolved in this context, by tag name; none for a name the
    // generation does not hold.
    std::map<std::string, std::optional<std::uint32_t>, std::less<>> handles_;
};

}  // namespace scada::confcommit

#endif  // SCADA_CONFCOMMIT_TAG_REPORTS_H
