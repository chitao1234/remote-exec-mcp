#pragma once

#include <string>

class PathAuthority;

struct ImageReadResult {
    std::string mime_type;
    std::string bytes;
};

ImageReadResult read_image_original(const PathAuthority& authority, const std::string& path);
