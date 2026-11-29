#ifndef SCADA_CONF_TAG_SET_H
#define SCADA_CONF_TAG_SET_H

// Stage 6 of validation: the tag set of a tree and its `config_hash`
// (configuration schemas contract 12; issue #101). The users of the services
// are an input: their uids are in the tag set (12.2), so a tree's
// `config_hash` depends on the unit as well as the tree (12.8).

#include "scada/common/result.h"
#include "scada/tag/tag_set.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace scada::conf {

// Finds the uid of a user. Not copied: a `Users` refers to one.
class UidLookup {
public:
    UidLookup() = default;
    UidLookup(const UidLookup&) = delete;
    UidLookup& operator=(const UidLookup&) = delete;
    UidLookup(UidLookup&&) = delete;
    UidLookup& operator=(UidLookup&&) = delete;
    virtual ~UidLookup() = default;

    // The uid of `user`; nothing when there is no such user (CF-1005); an
    // error when the lookup itself failed, which fails the validation: it
    // says nothing about the tree.
    [[nodiscard]] virtual Result<std::optional<std::uint32_t>> uid_of(
        std::string_view user) const = 0;
};

// The users of this machine, from its user database (`getpwnam_r`).
//
// "No such user" is the answer for none found, and for ENOENT, ESRCH,
// EBADF and EPERM, which the C library may give for a name it does not know.
// EIO, EMFILE, ENFILE, ENOMEM and any other error fail the lookup. The
// buffer starts at `sysconf(_SC_GETPW_R_SIZE_MAX)`, 16 KiB when that gives
// no size, and doubles on ERANGE up to 1 MiB (decision D-161).
class SystemUidLookup final : public UidLookup {
public:
    [[nodiscard]] Result<std::optional<std::uint32_t>> uid_of(
        std::string_view user) const override;
};

// A fixed table of users and uids: the unit of a test, so that a tree's
// `config_hash` can be pinned (12.2).
class FixedUidLookup final : public UidLookup {
public:
    explicit FixedUidLookup(
        std::map<std::string, std::uint32_t, std::less<>> users)
        : users_(std::move(users)) {}

    [[nodiscard]] Result<std::optional<std::uint32_t>> uid_of(
        std::string_view user) const override;

private:
    std::map<std::string, std::uint32_t, std::less<>> users_;
};

// Where stage 6 gets the uids of the service users: a unit, or none
// (`scadactl config validate --offline`, 12.2). Chosen explicitly: there is
// no default.
class Users {
public:
    // The users of a unit, found with `lookup`, which outlives every
    // validation given this value.
    [[nodiscard]] static Users on_unit(const UidLookup& lookup) noexcept {
        return Users(&lookup);
    }
    // A temporary lookup would be gone before the validation used it.
    static Users on_unit(const UidLookup&& lookup) = delete;

    // No unit: every check of stage 6 runs but the uid lookup (CF-1005). The
    // processes get placeholder uids, distinct, never 0 and at most
    // `scada::tag::MAX_UID`, and there is no `config_hash`.
    [[nodiscard]] static Users offline() noexcept { return Users(nullptr); }

    // The lookup of a unit; nullptr offline.
    [[nodiscard]] const UidLookup* lookup() const noexcept { return lookup_; }

    [[nodiscard]] bool is_offline() const noexcept {
        return lookup_ == nullptr;
    }

private:
    explicit Users(const UidLookup* lookup) noexcept : lookup_(lookup) {}

    const UidLookup* lookup_;
};

// What a generated owner or queue name stands for (12.3).
enum class GeneratedKind : std::uint8_t {
    PROCESS,
    CHANNEL,
    TASK,
    SCAN,  // the scan thread of `scada-io`
};

// A generated owner or queue name: what it stands for, `of` the name of
// that process, channel or task as written (`io` for the scan), and the
// protocol of a channel's owner and of a `cmd.` or `result.` queue, empty
// for any other name.
struct GeneratedName {
    GeneratedKind kind = GeneratedKind::PROCESS;
    std::string of;
    std::string protocol;
};

// What stage 6 gives for a tree it accepts.
struct BuiltTagSet {
    scada::tag::TagSet tag_set;
    // The hash `scada::tag::config_hash` gives the tag set; nothing offline,
    // where the uids are placeholders. A tag set without one is never
    // written for the data plane.
    std::optional<scada::tag::ConfigHash> config_hash;
    // The map of generated names (12.3): every owner and queue name of
    // `tag_set`, sorted, with what it stands for. It owns its strings.
    std::map<std::string, GeneratedName, std::less<>> names;
};

// The text of `tag-set.json` (configuration schemas contract 13.2) for
// `built`: `scada::tag::write_tag_set_json` of its tag set. Fails with
// FAILED_PRECONDITION for a tag set built offline, which has placeholder
// uids and no `config_hash`, so that no such file reaches the data plane;
// and as the writer does, with `detail` filled.
[[nodiscard]] Result<std::string> tag_set_file(const BuiltTagSet& built,
                                               std::string& detail);

}  // namespace scada::conf

#endif  // SCADA_CONF_TAG_SET_H
