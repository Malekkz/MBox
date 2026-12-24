#ifndef SCADA_TESTS_SUPPORT_REMOVE_TREE_H
#define SCADA_TESTS_SUPPORT_REMOVE_TREE_H

// How a temporary directory is removed: shared by TempDirectory and its
// cleaner, which must remove it the same way.

#include "scada/test/temp_directory.h"

#include <filesystem>

namespace scada::test::detail {

// Removes `directory` and everything in it as `removal` says (see
// TempDirectory::Removal). True when it is gone afterwards; never throws.
bool remove_tree(const std::filesystem::path& directory,
                 TempDirectory::Removal removal) noexcept;

}  // namespace scada::test::detail

#endif  // SCADA_TESTS_SUPPORT_REMOVE_TREE_H
