#include "image/image_ops.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

#include "core/stdio_retry.h"
#include "platform/path_utils.h"
#include "platform/platform.h"
#include "platform/scoped_file.h"
#include "policy/path_authority.h"
#include "rpc/rpc_failures.h"

namespace {

ImageFailure missing_image_failure(const std::string& path) {
    return ImageFailure(
        ImageRpcCode::Missing,
        "unable to locate image at `" + path + "`: No such file or directory"
    );
}

ImageFailure not_file_image_failure(const std::string& path) {
    return ImageFailure(ImageRpcCode::NotFile, "image path `" + path + "` is not a file");
}

ImageFailure decode_failed_image(const std::string& message) {
    return ImageFailure(ImageRpcCode::DecodeFailed, message);
}

ImageFailure internal_image_failure(const std::string& message) {
    return ImageFailure(ImageRpcCode::Internal, message);
}

void check_image_bytes(const std::string& path, std::uint64_t size) {
    if (size > MAX_IMAGE_BYTES)
        throw ImageFailure(
            ImageRpcCode::LimitExceeded,
            "image `" + path + "` exceeds the 20 MiB image limit"
        );
}

std::vector<std::uint8_t> read_binary_file_bytes(
    const PathAuthority& authority,
    const std::string& path,
    std::uint64_t expected_size
) {
    errno = 0;
    ScopedFile input = authority.open_read(path);
    if (!input.valid()) {
        const int error_code = errno;
        if (error_code != 0) {
            throw internal_image_failure(
                "unable to read image at `" + path
                + "`: " + errno_error::message_from_errno(error_code)
            );
        }
        throw internal_image_failure("unable to read image at `" + path + "`");
    }
    std::vector<std::uint8_t> bytes;
    bytes.reserve(static_cast<std::size_t>(expected_size));
    for (;;) {
        if (bytes.size() == MAX_IMAGE_BYTES) {
            char extra;
            if (stdio_retry::fread_some(input.get(), &extra, 1U))
                check_image_bytes(path, MAX_IMAGE_BYTES + 1U);
            if (std::ferror(input.get()))
                throw internal_image_failure("unable to read image at `" + path + "`");
            break;
        }
        const auto before = bytes.size();
        const auto wanted =
            static_cast<std::size_t>(std::min<std::uint64_t>(8192U, MAX_IMAGE_BYTES - before));
        bytes.resize(before + wanted);
        const auto received = stdio_retry::fread_some(
            input.get(),
            reinterpret_cast<char*>(bytes.data() + before),
            wanted
        );
        bytes.resize(before + received);
        check_image_bytes(path, bytes.size());
        if (received < wanted) {
            if (std::ferror(input.get()) != 0)
                throw internal_image_failure("unable to read image at `" + path + "`");
            break;
        }
    }
    // Preserve ordinary allocations. Only a source that grew after stat can
    // carry more than the image budget in spare capacity into the sender.
    if (bytes.capacity() > MAX_IMAGE_BYTES)
        bytes.shrink_to_fit();
    return bytes;
}

std::uint64_t require_regular_image_file(const PathAuthority& authority, const std::string& path) {
    path_utils::PathMetadata metadata;
    if (authority.stat(path, &metadata)) {
        if (!metadata.is_regular_file) {
            throw not_file_image_failure(path);
        }
        check_image_bytes(path, metadata.size);
        return metadata.size;
    }

    const int error_code = errno;
    if (error_code == ENOENT || error_code == ENOTDIR) {
        throw missing_image_failure(path);
    }

    throw internal_image_failure(
        "unable to access image at `" + path + "`: " + errno_error::message_from_errno(error_code)
    );
}

std::uint32_t be16(const std::uint8_t* data) {
    return (static_cast<std::uint32_t>(data[0]) << 8U) | data[1];
}
std::uint32_t be32(const std::uint8_t* data) {
    return (static_cast<std::uint32_t>(data[0]) << 24U)
           | (static_cast<std::uint32_t>(data[1]) << 16U)
           | (static_cast<std::uint32_t>(data[2]) << 8U) | data[3];
}
std::uint32_t le24(const std::uint8_t* data) {
    return data[0] | (static_cast<std::uint32_t>(data[1]) << 8U)
           | (static_cast<std::uint32_t>(data[2]) << 16U);
}
std::uint32_t le32(const std::uint8_t* data) {
    return le24(data) | (static_cast<std::uint32_t>(data[3]) << 24U);
}

void check_dimensions(const std::string& path, std::uint32_t width, std::uint32_t height) {
    if (!width || !height)
        throw decode_failed_image("invalid image dimensions at `" + path + "`");
    if (width > MAX_IMAGE_DIMENSION || height > MAX_IMAGE_DIMENSION
        || static_cast<std::uint64_t>(width) * height > MAX_IMAGE_PIXELS)
        throw ImageFailure(
            ImageRpcCode::LimitExceeded,
            "image `" + path + "` exceeds image dimension/pixel limits"
        );
}

void check_image_dimensions(
    const std::string& path,
    const std::string& mime,
    const std::vector<std::uint8_t>& bytes
) {
    if (mime == "image/png") {
        if (bytes.size() >= 33U && be32(bytes.data() + 8U) == 13U
            && std::memcmp(bytes.data() + 12U, "IHDR", 4U) == 0) {
            check_dimensions(path, be32(bytes.data() + 16U), be32(bytes.data() + 20U));
            return;
        }
    } else if (mime == "image/jpeg") {
        std::size_t offset = 2U;
        while (offset < bytes.size()) {
            if (bytes[offset++] != 0xffU)
                break;
            while (offset < bytes.size() && bytes[offset] == 0xffU)
                ++offset;
            if (offset == bytes.size())
                break;
            const auto marker = bytes[offset++];
            if (marker == 0xd9U || marker == 0xdaU)
                break;
            if (marker == 0x01U || (marker >= 0xd0U && marker <= 0xd7U))
                continue;
            if (bytes.size() - offset < 2U)
                break;
            const auto length = be16(bytes.data() + offset);
            if (length < 2U || length > bytes.size() - offset)
                break;
            if (marker >= 0xc0U && marker <= 0xcfU && marker != 0xc4U && marker != 0xc8U
                && marker != 0xccU) {
                if (length < 8U)
                    break;
                check_dimensions(
                    path,
                    be16(bytes.data() + offset + 5U),
                    be16(bytes.data() + offset + 3U)
                );
                return;
            }
            offset += length;
        }
    } else if (mime == "image/webp") {
        if (le32(bytes.data() + 4U) > bytes.size() - 8U)
            throw decode_failed_image("truncated WebP at `" + path + "`");
        std::size_t offset = 12U;
        while (bytes.size() - offset >= 8U) {
            const auto size = le32(bytes.data() + offset + 4U);
            if (size > bytes.size() - offset - 8U)
                break;
            const auto data = bytes.data() + offset + 8U;
            if (std::memcmp(bytes.data() + offset, "VP8X", 4U) == 0 && size >= 10U) {
                check_dimensions(path, le24(data + 4U) + 1U, le24(data + 7U) + 1U);
                return;
            }
            if (std::memcmp(bytes.data() + offset, "VP8L", 4U) == 0 && size >= 5U
                && data[0] == 0x2fU) {
                const auto packed = le32(data + 1U);
                check_dimensions(path, (packed & 0x3fffU) + 1U, ((packed >> 14U) & 0x3fffU) + 1U);
                return;
            }
            if (std::memcmp(bytes.data() + offset, "VP8 ", 4U) == 0 && size >= 10U
                && std::memcmp(data + 3U, "\x9d\x01\x2a", 3U) == 0) {
                check_dimensions(
                    path,
                    (data[6] | (data[7] << 8U)) & 0x3fffU,
                    (data[8] | (data[9] << 8U)) & 0x3fffU
                );
                return;
            }
            const auto advance = 8ULL + size + (size & 1U);
            if (advance > bytes.size() - offset)
                break;
            offset += static_cast<std::size_t>(advance);
        }
    }
    throw decode_failed_image("unable to read image dimensions at `" + path + "`");
}

std::string image_mime_type(const std::string& path, const std::vector<std::uint8_t>& bytes) {
    if (bytes.size() >= 8 && std::memcmp(bytes.data(), "\x89PNG\r\n\x1A\n", 8) == 0) {
        return "image/png";
    }
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xFF
        && static_cast<unsigned char>(bytes[1]) == 0xD8
        && static_cast<unsigned char>(bytes[2]) == 0xFF) {
        return "image/jpeg";
    }
    if (bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0
        && std::memcmp(bytes.data() + 8, "WEBP", 4) == 0) {
        return "image/webp";
    }
    throw decode_failed_image(
        "unable to process image at `" + path + "`: unsupported image format"
    );
}

} // namespace

ImageReadResult read_image_original(const PathAuthority& authority, const std::string& path) {
    const auto size = require_regular_image_file(authority, path);
    auto bytes = read_binary_file_bytes(authority, path, size);
    ImageReadResult result;
    result.mime_type = image_mime_type(path, bytes);
    check_image_dimensions(path, result.mime_type, bytes);
    result.bytes = std::move(bytes);
    return result;
}
