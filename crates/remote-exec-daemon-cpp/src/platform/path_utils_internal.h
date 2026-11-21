#pragma once

#include <algorithm>

#include "platform/path_utils.h"

namespace path_utils {

inline void sort_directory_entries(std::vector<DirectoryEntryInfo>& entries) {
    std::sort(
        entries.begin(),
        entries.end(),
        [](const DirectoryEntryInfo& left, const DirectoryEntryInfo& right) {
            return left.name < right.name;
        }
    );
}

} // namespace path_utils
