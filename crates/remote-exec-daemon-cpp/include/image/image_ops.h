#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "rpc/file_source.h"

class PathAuthority;

const std::uint64_t MAX_IMAGE_BYTES = 20ULL * 1024ULL * 1024ULL;
const std::uint32_t MAX_IMAGE_DIMENSION = 8000U;
const std::uint64_t MAX_IMAGE_PIXELS = 16ULL * 1024ULL * 1024ULL;

struct ImageReadResult {
    std::string mime_type;
    std::shared_ptr<RpcFileSource> source;
};

ImageReadResult read_image_original(const PathAuthority& authority, const std::string& path);
