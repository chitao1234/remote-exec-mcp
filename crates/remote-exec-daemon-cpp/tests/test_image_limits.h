#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "generated/wire_tlv.h"
#include "image/image_ops.h"
#include "mux/envelope.h"
#include "platform/scoped_file.h"
#include "policy/path_authority.h"
#include "rpc/rpc_failures.h"
#include "runtime/route_context.h"
#include "test_assert.h"
#include "test_filesystem.h"

namespace image_limit_tests {

inline void put_be32(std::vector<std::uint8_t>* bytes, std::size_t at, std::uint32_t value) {
    for (unsigned index = 0U; index < 4U; ++index)
        (*bytes)[at + index] = static_cast<std::uint8_t>(value >> ((3U - index) * 8U));
}

inline void put_le32(std::vector<std::uint8_t>* bytes, std::size_t at, std::uint32_t value) {
    for (unsigned index = 0U; index < 4U; ++index)
        (*bytes)[at + index] = static_cast<std::uint8_t>(value >> (index * 8U));
}

// Only the dimension-bearing format headers are needed: the C++ image path
// passes supported images through and does not decode or regenerate pixels.
inline std::vector<std::uint8_t> png(std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> bytes = {
        137U, 80U, 78U, 71U, 13U, 10U, 26U, 10U, 0U, 0U, 0U, 13U, 'I', 'H', 'D', 'R', 0U,
        0U,   0U,  0U,  0U,  0U,  0U,  0U,  8U,  2U, 0U, 0U, 0U,  0U,  0U,  0U,  0U,
    };
    put_be32(&bytes, 16U, width);
    put_be32(&bytes, 20U, height);
    return bytes;
}

inline std::vector<std::uint8_t> jpeg(std::uint32_t width, std::uint32_t height) {
    return {
        0xffU,
        0xd8U,
        0xffU,
        0xffU,
        0xe1U,
        0U,
        6U,
        'E',
        'x',
        'i',
        'f',
        0xffU,
        0x01U, // Standalone TEM marker has no length.
        0xffU,
        0xd0U, // Restart markers also have no length.
        0xffU,
        0xc2U,
        0U,
        17U,
        8U,
        static_cast<std::uint8_t>(height >> 8U),
        static_cast<std::uint8_t>(height),
        static_cast<std::uint8_t>(width >> 8U),
        static_cast<std::uint8_t>(width),
        3U,
        1U,
        0x11U,
        0U,
        2U,
        0x11U,
        1U,
        3U,
        0x11U,
        1U,
        0xffU,
        0xd9U,
    };
}

inline std::vector<std::uint8_t> webp(
    const std::string& fourcc,
    const std::vector<std::uint8_t>& payload,
    bool metadata = false
) {
    std::vector<std::uint8_t> bytes = {'R', 'I', 'F', 'F', 0U, 0U, 0U, 0U, 'W', 'E', 'B', 'P'};
    if (metadata) {
        const std::uint8_t extra[] = {'J', 'U', 'N', 'K', 1U, 0U, 0U, 0U, 0x55U, 0U};
        bytes.insert(bytes.end(), extra, extra + sizeof(extra));
    }
    const auto offset = bytes.size();
    bytes.insert(bytes.end(), fourcc.begin(), fourcc.end());
    bytes.resize(bytes.size() + 4U);
    put_le32(&bytes, offset + 4U, static_cast<std::uint32_t>(payload.size()));
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    if (payload.size() & 1U)
        bytes.push_back(0U);
    put_le32(&bytes, 4U, static_cast<std::uint32_t>(bytes.size() - 8U));
    return bytes;
}

inline std::vector<std::uint8_t> webp_extended(std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> payload(10U);
    for (unsigned index = 0U; index < 3U; ++index) {
        payload[4U + index] = static_cast<std::uint8_t>((width - 1U) >> (index * 8U));
        payload[7U + index] = static_cast<std::uint8_t>((height - 1U) >> (index * 8U));
    }
    return webp("VP8X", payload, true);
}

inline std::vector<std::uint8_t> webp_lossless(std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> payload(5U);
    payload[0] = 0x2fU;
    put_le32(&payload, 1U, (width - 1U) | ((height - 1U) << 14U));
    return webp("VP8L", payload);
}

inline std::vector<std::uint8_t> webp_lossy(std::uint32_t width, std::uint32_t height) {
    return webp(
        "VP8 ",
        {
            0U,
            0U,
            0U,
            0x9dU,
            0x01U,
            0x2aU,
            static_cast<std::uint8_t>(width),
            static_cast<std::uint8_t>(width >> 8U),
            static_cast<std::uint8_t>(height),
            static_cast<std::uint8_t>(height >> 8U),
        }
    );
}

inline void write(const test_fs::path& path, const std::vector<std::uint8_t>& bytes) {
    ScopedFile file(test_fs::open_file(path, "wb"));
    TEST_ASSERT(file.valid());
    TEST_ASSERT_EQ((std::fwrite(bytes.data(), 1U, bytes.size(), file.get())), (bytes.size()));
    TEST_ASSERT_EQ((file.close()), (0));
}

// Large pass-through images need a real file, but neither its construction nor
// its expected contents need another image-sized allocation in the test.
class PaddedPng {
public:
    explicit PaddedPng(std::size_t size, std::uint8_t fill)
        : prefix_(png(1U, 1U)), size_(size), fill_(fill) {
        TEST_ASSERT(size_ >= prefix_.size());
    }

    std::size_t size() const { return size_; }

    void write(const test_fs::path& path) const {
        ScopedFile file(test_fs::open_file(path, "wb"));
        TEST_ASSERT(file.valid());
        TEST_ASSERT_EQ(
            (std::fwrite(prefix_.data(), 1U, prefix_.size(), file.get())),
            (prefix_.size())
        );
        std::uint8_t block[16U * 1024U];
        std::fill(block, block + sizeof(block), fill_);
        for (std::size_t offset = prefix_.size(); offset < size_;) {
            const auto count = std::min<std::size_t>(sizeof(block), size_ - offset);
            TEST_ASSERT_EQ((std::fwrite(block, 1U, count, file.get())), (count));
            offset += count;
        }
        TEST_ASSERT_EQ((file.close()), (0));
    }

    void check(std::size_t offset, ByteView bytes) const {
        TEST_ASSERT(offset <= size_ && bytes.size <= size_ - offset);
        if (!bytes.size)
            return;
        const auto prefix_bytes =
            offset < prefix_.size() ? std::min(bytes.size, prefix_.size() - offset) : 0U;
        if (prefix_bytes)
            TEST_ASSERT(std::equal(bytes.data, bytes.data + prefix_bytes, prefix_.data() + offset));
        TEST_ASSERT(
            std::all_of(bytes.data + prefix_bytes, bytes.data + bytes.size, [&](std::uint8_t byte) {
                return byte == fill_;
            })
        );
    }

    void check_source(const std::shared_ptr<RpcFileSource>& source) const {
        TEST_ASSERT_EQ((source->length), (size_));
        std::uint8_t block[16U * 1024U];
        for (std::size_t offset = 0U; offset < size_;) {
            const auto count = std::min<std::size_t>(sizeof(block), size_ - offset);
            TEST_ASSERT_EQ((std::fread(block, 1U, count, source->file.get())), (count));
            check(offset, ByteView(block, count));
            offset += count;
        }
        TEST_ASSERT_EQ((std::fgetc(source->file.get())), (EOF));
        TEST_ASSERT(!std::ferror(source->file.get()));
    }

private:
    std::vector<std::uint8_t> prefix_;
    std::size_t size_;
    std::uint8_t fill_;
};

inline std::vector<std::uint8_t> read_source(const std::shared_ptr<RpcFileSource>& source) {
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(source->length));
    TEST_ASSERT_EQ(
        (std::fread(bytes.data(), 1U, bytes.size(), source->file.get())),
        (bytes.size())
    );
    return bytes;
}

inline void expect_failure(
    const PathAuthority& authority,
    const test_fs::path& path,
    remote_exec::contract::RpcErrorCode expected
) {
    bool failed = false;
    try {
        read_image_original(authority, path.string());
    } catch (const ImageFailure& error) {
        failed = true;
        TEST_ASSERT_EQ((error.code), (expected));
        TEST_ASSERT(!error.path.empty());
        const auto* phase_value = error.details.get("phase");
        std::string phase;
        TEST_ASSERT(phase_value);
        TEST_ASSERT(phase_value->get(remote_exec::id_tlv::ExtensionKind::String, &phase));
        if (expected == remote_exec::contract::RpcErrorCode::ImageLimitExceeded) {
            TEST_ASSERT(error.details.get("limit_resource"));
            const auto* resource_value = error.details.get("limit_resource");
            std::string resource;
            TEST_ASSERT(resource_value->get(remote_exec::id_tlv::ExtensionKind::String, &resource));
            if (resource == "max_dimension" || resource == "max_pixels") {
                TEST_ASSERT(error.details.get("limit"));
                TEST_ASSERT(error.details.get("width"));
                TEST_ASSERT(error.details.get("height"));
            } else {
                TEST_ASSERT(error.details.get("limit_bytes"));
            }
        }
    }
    TEST_ASSERT(failed);
}

inline void expect_failure(
    const PathAuthority& authority,
    const test_fs::path& path,
    const std::vector<std::uint8_t>& bytes,
    remote_exec::contract::RpcErrorCode expected
) {
    write(path, bytes);
    expect_failure(authority, path, expected);
}

inline void test_format_headers_and_limits() {
    const auto root = test_fs::unique_test_root("cpp-image-limits");
    test_fs::create_directories(root);
    const std::string workdir = root.string();
    const std::string windows_posix_root;
    const PathResolutionContext paths(workdir, windows_posix_root, nullptr);
    const PathAuthority authority(paths);
    const auto file = root / "image";

    for (const auto& bytes :
         {png(8000U, 1U),
          png(4096U, 4096U),
          jpeg(123U, 456U),
          webp_extended(123U, 456U),
          webp_lossless(123U, 456U),
          webp_lossy(123U, 456U)}) {
        write(file, bytes);
        TEST_ASSERT_EQ(
            (read_source(read_image_original(authority, file.string()).source)),
            (bytes)
        );
    }
    for (const auto& bytes :
         {png(8001U, 1U),
          jpeg(1U, 8001U),
          webp_extended(8001U, 1U),
          webp_lossless(1U, 8001U),
          webp_lossy(8001U, 1U),
          png(4097U, 4096U)})
        expect_failure(
            authority,
            file,
            bytes,
            remote_exec::contract::RpcErrorCode::ImageLimitExceeded
        );

    auto truncated_png = png(1U, 1U);
    truncated_png.pop_back();
    auto malformed_png = png(1U, 1U);
    malformed_png[11U] = 12U;
    auto truncated_jpeg = jpeg(1U, 1U);
    truncated_jpeg.resize(8U); // APP length promises more metadata than remains.
    auto malformed_jpeg = jpeg(1U, 1U);
    malformed_jpeg[6U] = 1U; // A segment length cannot omit its own two bytes.
    auto truncated_webp = webp_extended(1U, 1U);
    truncated_webp.pop_back();
    auto malformed_webp = webp("VP8L", {0x30U, 0U, 0U, 0U, 0U});
    for (const auto& bytes :
         {truncated_png,
          malformed_png,
          png(0U, 1U),
          jpeg(1U, 0U),
          truncated_jpeg,
          malformed_jpeg,
          truncated_webp,
          malformed_webp,
          webp_lossy(0U, 1U)})
        expect_failure(
            authority,
            file,
            bytes,
            remote_exec::contract::RpcErrorCode::ImageDecodeFailed
        );

    if (test_assert::reduced_mux_profile_enabled()) {
        std::fprintf(stderr, "[ SKIPPED ] exact 20 MiB image boundary in mux REDUCED profile\n");
    } else {
        const PaddedPng exact(static_cast<std::size_t>(MAX_IMAGE_BYTES), 0x55U);
        exact.write(file);
        {
            const auto image = read_image_original(authority, file.string());
            TEST_ASSERT_EQ((image.mime_type), ("image/png"));
            exact.check_source(image.source);
        }
        {
            ScopedFile append(test_fs::open_file(file, "ab"));
            TEST_ASSERT(append.valid());
            TEST_ASSERT_NE((std::fputc(0, append.get())), (EOF));
            TEST_ASSERT_EQ((append.close()), (0));
        }
        expect_failure(authority, file, remote_exec::contract::RpcErrorCode::ImageLimitExceeded);
    }
    test_fs::remove_all(root);
}

inline void test_image_envelope_keeps_ordinary_limits_and_partial_headers() {
    using remote_exec::contract::MessageKind;
    using remote_exec::mux::Envelope;
    using remote_exec::mux::EnvelopeReader;
    using remote_exec::mux::EnvelopeStatus;

    const auto body = png(1U, 1U);
    const auto header = remote_exec::mux::encode_envelope_prefix(MessageKind::RawData, body.size());
    EnvelopeReader reader;
    Envelope envelope;
    for (const auto byte : header) {
        TEST_ASSERT(reader.append(OwnedBytes(std::vector<std::uint8_t>{byte})));
        TEST_ASSERT_EQ((reader.next(0U, &envelope)), (EnvelopeStatus::Truncated));
    }
    TEST_ASSERT(reader.append(OwnedBytes(std::vector<std::uint8_t>(body))));
    TEST_ASSERT_EQ((reader.next(0U, &envelope)), (EnvelopeStatus::Ok));
    TEST_ASSERT_EQ((envelope.kind), (MessageKind::RawData));
    TEST_ASSERT_EQ((envelope.body.flatten()), (body));
    TEST_ASSERT(reader.empty());
    for (const auto kind : {MessageKind::RawData, MessageKind::ImageReadComplete})
        TEST_ASSERT(remote_exec::mux::encode_envelope_prefix(kind, 20U * 1024U * 1024U).empty());
    const std::vector<std::uint8_t> retired{1U, 41U};
    MessageKind kind;
    std::vector<std::uint8_t> decoded;
    std::size_t consumed;
    TEST_ASSERT_EQ(
        (remote_exec::mux::decode_envelope_status(retired, &kind, &decoded, &consumed)),
        (EnvelopeStatus::Invalid)
    );
}

} // namespace image_limit_tests

inline void run_image_limit_tests() {
    image_limit_tests::test_format_headers_and_limits();
    image_limit_tests::test_image_envelope_keeps_ordinary_limits_and_partial_headers();
}
