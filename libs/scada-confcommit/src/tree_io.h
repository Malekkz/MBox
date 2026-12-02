#ifndef SCADA_CONFCOMMIT_SRC_TREE_IO_H
#define SCADA_CONFCOMMIT_SRC_TREE_IO_H

// Helpers of the writer: files and directories written with their owner and
// mode, a directory removed with its contents, a directory listed. Internal
// to the library.

#include "scada/common/fd.h"
#include "scada/common/result.h"
#include "scada/common/static_string.h"
#include "scada/common/status.h"
#include "scada/confcommit/file_ops.h"
#include "scada/confcommit/writer.h"
#include "scada/confstore/records.h"
#include "scada/confstore/store.h"

#include <string>
#include <string_view>
#include <vector>

namespace scada::confcommit::detail {

// The status of a failed call, from its errno.
[[nodiscard]] Status status_of(int error, StaticString what) noexcept;

// Creates the file `name` in `dir` exclusively, gives it `owner` and
// FILE_MODE, writes `bytes` and `fsync`s it.
[[nodiscard]] Status write_new_file(FileOps& ops, int dir,
                                    const std::string& name,
                                    std::string_view bytes,
                                    const StoreOwner& owner);

// Creates the directory `name` in `dir` with `owner` and DIRECTORY_MODE and
// opens it.
[[nodiscard]] Result<Fd> make_owned_directory(FileOps& ops, int dir,
                                              const std::string& name,
                                              const StoreOwner& owner);

// Opens the directory `name` in `dir`, no link followed.
[[nodiscard]] Result<Fd> open_directory(FileOps& ops, int dir,
                                        const std::string& name);

// The names in `dir` but `.` and `..`, at most `limit` (OUT_OF_RANGE past
// it).
[[nodiscard]] Result<std::vector<std::string>> list_names(int dir,
                                                          std::size_t limit);

// Removes the directory `name` of `dir` with everything in it, at most
// 1,000,000 entries however deep, holding two descriptors at a time: it
// goes down one directory at a time and back up through `..`, which must be
// the directory it came down from (device and inode), or the removal stops
// with FAILED_PRECONDITION. A link or another kind is removed as a name,
// never followed.
[[nodiscard]] Status remove_tree(FileOps& ops, int dir,
                                 const std::string& name);

// Every entry of `history.1` and `history`, in that order
// (history_writer.cpp).
[[nodiscard]] Result<std::vector<confstore::HistoryEntry>> history_entries(
    const confstore::Store& store);

// The version an entry is about.
[[nodiscard]] VersionNumber entry_version(
    const confstore::HistoryEntry& entry) noexcept;

// True if `name` is one component of a tree path: 1 to MAX_NAME_BYTES of
// `[A-Za-z0-9._-]`, not starting with `.`.
[[nodiscard]] bool is_tree_name(std::string_view name) noexcept;

// The components of `path`, or nothing if it is not a tree path: at most
// MAX_TREE_PATH_BYTES and MAX_TREE_DEPTH components, each a tree name.
[[nodiscard]] bool split_tree_path(std::string_view path,
                                   std::vector<std::string>& parts);

}  // namespace scada::confcommit::detail

#endif  // SCADA_CONFCOMMIT_SRC_TREE_IO_H
