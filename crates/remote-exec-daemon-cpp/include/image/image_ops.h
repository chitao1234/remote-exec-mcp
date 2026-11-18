#pragma once

#include <cstdint>
#include <string>
#include <vector>

class PathAuthority;

const std::uint64_t MAX_IMAGE_BYTES = 20ULL * 1024ULL * 1024ULL;
const std::uint32_t MAX_IMAGE_DIMENSION = 8000U;
const std::uint64_t MAX_IMAGE_PIXELS = 16ULL * 1024ULL * 1024ULL;

struct ImageReadResult {
    std::string mime_type;
    std::vector<std::uint8_t> bytes;
};

ImageReadResult read_image_original(const PathAuthority& authority, const std::string& path);
