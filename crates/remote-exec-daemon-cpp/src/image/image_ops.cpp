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

using remote_exec::contract::RpcErrorCode;

namespace {

ImageFailure missing_image_failure(const std::string& path, int code) {
    return ImageFailure(
               RpcErrorCode::ImageMissing,
               "unable to locate image at `" + path + "`: No such file or directory",
               path,
               code
    )
        .with_fact("phase", "metadata");
}

ImageFailure not_file_image_failure(const std::string& path) {
    return ImageFailure(RpcErrorCode::ImageNotFile, "image path `" + path + "` is not a file", path)
        .with_fact("phase", "metadata");
}

ImageFailure decode_failed_image(
    const std::string& path,
    const std::string& message,
    const std::string& reason
) {
    return ImageFailure(RpcErrorCode::ImageDecodeFailed, message, path, 0, reason)
        .with_fact("phase", "decode");
}

[[noreturn]] void image_io_failed(const char* operation, const std::string& path) {
    const int code = errno;
    const auto context = std::string(operation) + " image `" + path + "`";
    throw ImageFailure(
        RpcErrorCode::Internal,
        code
            ? errno_error::operation_failed(context, code) + " (errno " + std::to_string(code) + ")"
            : context + " failed without an errno value",
        path,
        code
    )
        .with_fact("phase", "read");
}

void check_image_bytes(const std::string& path, std::uint64_t size) {
    if (size > MAX_IMAGE_BYTES)
        throw ImageFailure(
            RpcErrorCode::ImageLimitExceeded,
            "image `" + path + "` exceeds the 20 MiB image limit",
            path
        )
            .with_fact("phase", "read")
            .with_fact("limit_resource", "source_bytes")
            .with_fact("actual_bytes", size)
            .with_fact("limit_bytes", MAX_IMAGE_BYTES);
}

// The image path passes its original file through. Dimension checks use only
// small headers and seeks over metadata; pixel data is read by response jobs.
class ImageHeader {
public:
    ImageHeader(FILE* file, std::uint64_t size, const std::string& path)
        : file_(file), size_(size), path_(path) {}
    std::uint64_t size() const { return size_; }
    bool read(std::uint64_t offset, std::uint8_t* bytes, std::size_t count) {
        if (offset > size_ || count > size_ - offset)
            return false;
        if (position_ != offset && std::fseek(file_, static_cast<long>(offset), SEEK_SET) != 0)
            image_io_failed("fseek image header", path_);
        errno = 0;
        const auto received = stdio_retry::fread_some(file_, reinterpret_cast<char*>(bytes), count);
        if (std::ferror(file_))
            image_io_failed("fread image header", path_);
        position_ = offset + received;
        if (received != count)
            throw ImageFailure(
                RpcErrorCode::ImageDecodeFailed,
                "unexpected EOF reading image header `" + path_ + "` at offset "
                    + std::to_string(offset) + " (read " + std::to_string(received) + "/"
                    + std::to_string(count) + " bytes)",
                path_,
                0,
                "truncated_header",
                offset + received,
                true
            )
                .with_fact("phase", "decode");
        return true;
    }

private:
    FILE* file_;
    std::uint64_t size_;
    const std::string& path_;
    std::uint64_t position_ = 0U;
};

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
        throw missing_image_failure(path, error_code);
    }

    throw ImageFailure(
        RpcErrorCode::Internal,
        "unable to access image at `" + path + "`: " + errno_error::message_from_errno(error_code)
            + " (errno " + std::to_string(error_code) + ")",
        path,
        error_code
    )
        .with_fact("phase", "metadata");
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
        throw decode_failed_image(
            path,
            "invalid image dimensions at `" + path + "`",
            "invalid_dimensions"
        );
    const bool dimension_limit = width > MAX_IMAGE_DIMENSION || height > MAX_IMAGE_DIMENSION;
    const std::uint64_t pixels = static_cast<std::uint64_t>(width) * height;
    const bool pixel_limit = pixels > MAX_IMAGE_PIXELS;
    if (dimension_limit || pixel_limit) {
        const char* resource = dimension_limit ? "max_dimension" : "max_pixels";
        const std::uint64_t limit = dimension_limit ? MAX_IMAGE_DIMENSION : MAX_IMAGE_PIXELS;
        throw ImageFailure(
            RpcErrorCode::ImageLimitExceeded,
            "image `" + path + "` exceeds image dimension/pixel limits",
            path
        )
            .with_fact("phase", "decode")
            .with_fact("limit_resource", resource)
            .with_fact("limit", limit)
            .with_fact("width", width)
            .with_fact("height", height);
    }
}

std::string inspect_image(const std::string& path, ImageHeader& input) {
    std::uint8_t header[33] = {};
    const auto count =
        static_cast<std::size_t>(std::min<std::uint64_t>(sizeof(header), input.size()));
    if (!input.read(0U, header, count))
        throw decode_failed_image(
            path,
            "unable to read image header at `" + path + "`",
            "truncated_header"
        );
    if (count >= 8U && std::memcmp(header, "\x89PNG\r\n\x1A\n", 8U) == 0) {
        if (count < 33U || be32(header + 8U) != 13U || std::memcmp(header + 12U, "IHDR", 4U) != 0)
            throw decode_failed_image(
                path,
                "invalid PNG dimensions at `" + path + "`",
                "invalid_dimensions"
            );
        check_dimensions(path, be32(header + 16U), be32(header + 20U));
        return "image/png";
    }
    if (count >= 3U && header[0] == 0xffU && header[1] == 0xd8U && header[2] == 0xffU) {
        std::uint64_t offset = 2U;
        while (offset < input.size()) {
            std::uint8_t marker;
            if (!input.read(offset++, &marker, 1U) || marker != 0xffU)
                break;
            do {
                if (!input.read(offset++, &marker, 1U))
                    throw decode_failed_image(
                        path,
                        "truncated JPEG at `" + path + "`",
                        "truncated_header"
                    );
            } while (marker == 0xffU);
            if (marker == 0xd9U || marker == 0xdaU)
                break;
            if (marker == 0x01U || (marker >= 0xd0U && marker <= 0xd7U))
                continue;
            std::uint8_t segment[8];
            if (!input.read(offset, segment, 2U))
                break;
            const auto length = be16(segment);
            if (length < 2U || length > input.size() - offset)
                break;
            if (marker >= 0xc0U && marker <= 0xcfU && marker != 0xc4U && marker != 0xc8U
                && marker != 0xccU) {
                if (length < sizeof(segment) || !input.read(offset, segment, sizeof(segment)))
                    break;
                check_dimensions(path, be16(segment + 5U), be16(segment + 3U));
                return "image/jpeg";
            }
            offset += length;
        }
    } else if (count >= 12U && std::memcmp(header, "RIFF", 4U) == 0
               && std::memcmp(header + 8U, "WEBP", 4U) == 0) {
        if (le32(header + 4U) > input.size() - 8U)
            throw decode_failed_image(path, "truncated WebP at `" + path + "`", "truncated_header");
        std::uint64_t offset = 12U;
        while (input.size() - offset >= 8U) {
            std::uint8_t chunk[18];
            if (!input.read(offset, chunk, 8U))
                break;
            const auto size = le32(chunk + 4U);
            if (size > input.size() - offset - 8U)
                break;
            const auto wanted = std::min<std::size_t>(size, 10U);
            if (!input.read(offset + 8U, chunk + 8U, wanted))
                break;
            const auto data = chunk + 8U;
            if (std::memcmp(chunk, "VP8X", 4U) == 0 && size >= 10U) {
                check_dimensions(path, le24(data + 4U) + 1U, le24(data + 7U) + 1U);
                return "image/webp";
            }
            if (std::memcmp(chunk, "VP8L", 4U) == 0 && size >= 5U && data[0] == 0x2fU) {
                const auto packed = le32(data + 1U);
                check_dimensions(path, (packed & 0x3fffU) + 1U, ((packed >> 14U) & 0x3fffU) + 1U);
                return "image/webp";
            }
            if (std::memcmp(chunk, "VP8 ", 4U) == 0 && size >= 10U
                && std::memcmp(data + 3U, "\x9d\x01\x2a", 3U) == 0) {
                check_dimensions(
                    path,
                    (data[6] | (data[7] << 8U)) & 0x3fffU,
                    (data[8] | (data[9] << 8U)) & 0x3fffU
                );
                return "image/webp";
            }
            const auto advance = 8ULL + size + (size & 1U);
            if (advance > input.size() - offset)
                break;
            offset += advance;
        }
    }
    throw decode_failed_image(
        path,
        "unable to read image dimensions at `" + path + "`",
        "invalid_header"
    );
}

} // namespace

ImageReadResult read_image_original(const PathAuthority& authority, const std::string& path) {
    (void)require_regular_image_file(authority, path);
    ScopedFile input = authority.open_read(path);
    if (!input.valid())
        image_io_failed("open for read", path);
    // Determine the length of the opened descriptor. Do not reopen the path or
    // scan the entire file before sending its declared byte range.
    if (std::fseek(input.get(), 0L, SEEK_END) != 0)
        image_io_failed("fseek for size", path);
    const auto length = std::ftell(input.get());
    if (length < 0)
        image_io_failed("ftell for size", path);
    if (std::fseek(input.get(), 0L, SEEK_SET) != 0)
        image_io_failed("fseek before image header", path);
    check_image_bytes(path, static_cast<std::uint64_t>(length));
    ImageHeader header(input.get(), static_cast<std::uint64_t>(length), path);
    ImageReadResult result;
    result.mime_type = inspect_image(path, header);
    if (std::fseek(input.get(), 0L, SEEK_SET) != 0)
        image_io_failed("fseek after image header", path);
    result.source =
        std::make_shared<RpcFileSource>(std::move(input), static_cast<std::uint64_t>(length));
    return result;
}
