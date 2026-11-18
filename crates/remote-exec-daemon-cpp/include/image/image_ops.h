#pragma once

#include <cstdint>
#include <string>
#include <vector>

class PathAuthority;

struct ImageReadResult {
    std::string mime_type;
    std::vector<std::uint8_t> bytes;
};

ImageReadResult read_image_original(const PathAuthority& authority, const std::string& path);
