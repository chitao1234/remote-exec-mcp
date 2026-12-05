#include "core/text_file.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <deque>
#include <limits>
#include <utility>

#include "core/encoding_detect.h"
#include "core/stdio_retry.h"
#include "core/utf8_text.h"
#include "platform/platform.h"

namespace {

const std::size_t BLOCK_BYTES = 32U * 1024U;
const std::size_t MAX_ISO2022_JP_ROUNDTRIP_PENDING = 8U;

void decode_failed(const char* message) {
    throw TextFileError(TextFileError::DECODE_FAILED, message);
}

[[noreturn]] void read_failed(const char* operation) {
    const int code = errno;
    throw TextFileError(
        TextFileError::READ_FAILED,
        code ? errno_error::operation_failed(operation, code) + " (errno " + std::to_string(code)
                   + ")"
             : std::string(operation) + " failed without an errno value"
    );
}

void rewind_file(FILE* file) {
    std::clearerr(file);
    if (std::fseek(file, 0L, SEEK_SET) != 0)
        read_failed("fseek text file");
}

std::size_t sequence_size(
    const DetectedTextEncoding& encoding,
    const char* bytes,
    std::size_t size
) {
    const auto first = static_cast<unsigned char>(bytes[0]);
    switch (encoding.kind_id) {
    case 0U: {
        const auto length = utf8_text::sequence_length(first);
        if (!length)
            decode_failed("target file is not valid utf-8 text");
        for (std::size_t i = 1U; i < length && i < size; ++i)
            if (!utf8_text::is_valid_sequence_byte(first, i, static_cast<unsigned char>(bytes[i])))
                decode_failed("target file is not valid utf-8 text");
        return length;
    }
    case 1U:
    case 2U: {
        if (size < 2U)
            return 2U;
        const auto second = static_cast<unsigned char>(bytes[1]);
        const auto unit = static_cast<unsigned>(
            encoding.kind_id == 1U ? first | (second << 8U) : (first << 8U) | second
        );
        return unit >= 0xd800U && unit <= 0xdbffU ? 4U : 2U;
    }
    case 3U:
        if (first < 0x80U || encoding.legacy.id >= LEGACY_ENCODING_SINGLE_BYTE_BASE)
            return 1U;
        switch (encoding.legacy.id) {
        case LEGACY_ENCODING_SHIFT_JIS:
            return first == 0x80U || (first >= 0xa1U && first <= 0xdfU) ? 1U : 2U;
        case LEGACY_ENCODING_EUC_JP:
            return first == 0x8fU ? 3U : 2U;
        case LEGACY_ENCODING_GB18030:
            if (first == 0x80U)
                return 1U;
            if (size < 2U)
                return 2U;
            return bytes[1] >= '0' && bytes[1] <= '9' ? 4U : 2U;
        case LEGACY_ENCODING_BIG5:
        case LEGACY_ENCODING_EUC_KR:
            return 2U;
        default:
            decode_failed("target file encoding is unsupported");
        }
        break;
    default:
        decode_failed("target file encoding is unsupported");
    }
    return 0U;
}

struct Utf8Probe {
    unsigned char lead = 0U;
    std::size_t offset = 0U;
    std::size_t length = 0U;
    bool valid = true;
    void feed(const char* bytes, std::size_t size) {
        for (std::size_t i = 0U; valid && i < size; ++i) {
            const auto byte = static_cast<unsigned char>(bytes[i]);
            if (!offset) {
                length = utf8_text::sequence_length(byte);
                if (!length) {
                    valid = false;
                    break;
                }
                lead = byte;
                if (length > 1U)
                    offset = 1U;
            } else if (!utf8_text::is_valid_sequence_byte(lead, offset, byte))
                valid = false;
            else if (++offset == length)
                offset = 0U;
        }
    }
};

struct TextProbe {
    std::uint64_t controls = 0U;
    std::uint64_t characters = 0U;
    bool nul = false;
    void feed(const char* bytes, std::size_t size) {
        for (std::size_t at = 0U; at < size;) {
            const auto byte = static_cast<unsigned char>(bytes[at]);
            nul |= byte == 0U;
            if (byte < 0x20U && byte != '\n' && byte != '\r' && byte != '\t' && byte != '\f')
                ++controls;
            ++characters;
            at += utf8_text::sequence_length(byte);
        }
    }
    bool valid() const { return !nul && (!controls || controls <= characters / 20U); }
};

template <typename Visitor>
std::uint64_t scan(FILE* file, std::uint64_t max_bytes, const Visitor& visitor) {
    std::array<char, BLOCK_BYTES> buffer;
    std::uint64_t read = 0U;
    for (;;) {
        const auto remaining = max_bytes - read;
        const auto wanted = static_cast<std::size_t>(std::min<std::uint64_t>(
            buffer.size(),
            remaining + (remaining != std::numeric_limits<std::uint64_t>::max())
        ));
        errno = 0;
        const auto received = stdio_retry::fread_some(file, buffer.data(), wanted);
        if (std::ferror(file))
            read_failed("fread text file");
        if (received > remaining)
            throw TextFileError(TextFileError::TOO_LARGE, "text file exceeds the read byte limit");
        read += received;
        visitor(buffer.data(), received, received < wanted);
        if (received < wanted) {
            return read;
        }
    }
}

std::string read_encoding_sample(FILE* file) {
    rewind_file(file);
    std::array<char, BLOCK_BYTES> buffer;
    std::string sample;
    while (sample.size() < MAX_ENCODING_SAMPLE_BYTES) {
        const auto wanted = std::min(buffer.size(), MAX_ENCODING_SAMPLE_BYTES - sample.size());
        errno = 0;
        const auto count = stdio_retry::fread_some(file, buffer.data(), wanted);
        if (std::ferror(file))
            read_failed("fread text file");
        sample.append(buffer.data(), count);
        if (count < wanted)
            break;
    }
    return sample;
}

DetectedTextEncoding classify_prefix(const char* bytes, std::size_t size, bool eof) {
    DetectedTextEncoding encoding;
    if (size >= 3U && std::memcmp(bytes, "\xef\xbb\xbf", 3U) == 0)
        return encoding;
    if (size >= 2U
        && (std::memcmp(bytes, "\xff\xfe", 2U) == 0 || std::memcmp(bytes, "\xfe\xff", 2U) == 0)) {
        encoding.kind_id = static_cast<unsigned char>(bytes[0]) == 0xffU ? 1U : 2U;
        encoding.bom.assign(bytes, 2U);
        encoding.bom_length = 2U;
        return encoding;
    }

    // ISO-2022-JP is ASCII-compatible, so try a sample with a JIS escape
    // before taking the UTF-8 path.
    const char jis[] = "\x1b$";
    const auto end = bytes + size;
    for (auto at = std::search(bytes, end, jis, jis + 2U); at != end;
         at = std::search(at + 2U, end, jis, jis + 2U)) {
        if (end - at < 3 || (at[2] != '@' && at[2] != 'B'))
            continue;
        DetectedTextEncoding iso;
        iso.kind_id = 3U;
        iso.legacy.id = LEGACY_ENCODING_ISO_2022_JP;
        try {
            TextDecoder decoder(iso, true);
            TextProbe text;
            for (std::size_t offset = 0U; offset < size;) {
                const auto count = std::min(BLOCK_BYTES, size - offset);
                decoder.feed(
                    bytes + offset,
                    count,
                    eof && offset + count == size,
                    [&](const char* decoded, std::size_t length) { text.feed(decoded, length); }
                );
                offset += count;
            }
            if (text.valid())
                return iso;
        } catch (const TextFileError&) {
            // Ordinary UTF-8 text can contain the same escape.
        }
        break;
    }

    Utf8Probe utf8;
    utf8.feed(bytes, size);
    if (utf8.valid && (!eof || !utf8.offset))
        return encoding;

    std::size_t odd = 0U, even = 0U;
    const auto pairs = std::min(size, static_cast<std::size_t>(1024U)) / 2U;
    for (std::size_t i = 0U; i < pairs; ++i) {
        even += bytes[i * 2U] == '\0';
        odd += bytes[i * 2U + 1U] == '\0';
    }
    if (size >= 4U && (!eof || size % 2U == 0U)) {
        if (odd * 4U >= pairs * 3U && !even) {
            encoding.kind_id = 1U;
            return encoding;
        }
        if (even * 4U >= pairs * 3U && !odd) {
            encoding.kind_id = 2U;
            return encoding;
        }
    }
    LegacyEncodingDetector detector;
    detector.feed(bytes, size);
    if (!detector.finish(&encoding.legacy))
        decode_failed("target file encoding could not be detected");
    encoding.kind_id = 3U;
    return encoding;
}

template <typename Scan, typename Sink>
void decode_checked(const DetectedTextEncoding& encoding, Scan scan_source, Sink sink) {
    TextDecoder decoder(encoding, true);
    TextProbe text;
    scan_source([&](const char* bytes, std::size_t count, bool final) {
        decoder.feed(bytes, count, final, [&](const char* decoded, std::size_t length) {
            text.feed(decoded, length);
            sink(decoded, length);
        });
    });
    if (!text.valid())
        throw TextFileError(TextFileError::BINARY, "detected content does not look like text");
}

template <typename Visitor>
void visit_text_bytes(const char* bytes, std::size_t size, bool eof, const Visitor& visitor) {
    for (std::size_t offset = 0U; offset < size;) {
        const auto count = std::min(BLOCK_BYTES, size - offset);
        visitor(bytes + offset, count, false);
        offset += count;
    }
    if (eof)
        visitor(nullptr, 0U, true);
}

} // namespace

struct TextDecoder::Impl {
    DetectedTextEncoding encoding;
    std::string carry;
    std::string joined;
    std::string decoded;
    std::string encoded;
    Iso2022JpDecoder iso2022_jp_decoder;
    Iso2022JpEncoder iso2022_jp_encoder;
    std::deque<char> originals;
    std::size_t bom_offset = 0U;
    bool verify;
    Impl(DetectedTextEncoding value, bool roundtrip)
        : encoding(std::move(value)), verify(roundtrip) {}
    void block(
        const char* bytes,
        std::size_t size,
        const std::function<void(const char*, std::size_t)>& sink
    ) {
        if (!size)
            return;
        if (encoding.kind_id == 0U) {
            sink(bytes, size);
            return;
        }
        decode_text_block(encoding, bytes, size, &decoded);
        if (verify) {
            encode_text_block(encoding, decoded, &encoded);
            if (encoded.size() != size || std::memcmp(bytes, encoded.data(), size) != 0)
                decode_failed("detected content did not round-trip cleanly");
        }
        sink(decoded.data(), decoded.size());
    }
    void feed(
        const char* bytes,
        std::size_t size,
        bool final,
        const std::function<void(const char*, std::size_t)>& sink
    ) {
        if (encoding.kind_id == 3U && encoding.legacy.id == LEGACY_ENCODING_ISO_2022_JP) {
            if (!iso2022_jp_decoder.feed(bytes, size, final, &decoded))
                decode_failed("target file is not valid ISO-2022-JP text");
            if (verify) {
                if (size)
                    originals.insert(originals.end(), bytes, bytes + size);
                if (!iso2022_jp_encoder.feed(decoded.data(), decoded.size(), final, &encoded))
                    decode_failed("detected content did not round-trip cleanly");
                for (const char byte : encoded) {
                    if (originals.empty() || originals.front() != byte)
                        decode_failed("detected content did not round-trip cleanly");
                    originals.pop_front();
                }
                if (originals.size() > MAX_ISO2022_JP_ROUNDTRIP_PENDING)
                    decode_failed("detected content did not round-trip cleanly");
                if (final && !originals.empty())
                    decode_failed("detected content did not round-trip cleanly");
            }
            if (!decoded.empty())
                sink(decoded.data(), decoded.size());
            return;
        }
        while (bom_offset < encoding.bom.size() && size) {
            if (*bytes != encoding.bom[bom_offset])
                decode_failed("text file byte-order mark changed");
            ++bom_offset;
            ++bytes;
            --size;
        }
        while (size) {
            const auto incoming = std::min(size, BLOCK_BYTES);
            auto data = bytes;
            auto count = incoming;
            if (!carry.empty()) {
                joined.assign(carry);
                joined.append(data, count);
                data = joined.data();
                count = joined.size();
                carry.clear();
            }
            std::size_t through = 0U;
            while (through < count) {
                const auto length = sequence_size(encoding, data + through, count - through);
                if (length > count - through)
                    break;
                through += length;
            }
            block(data, through, sink);
            carry.assign(data + through, count - through);
            bytes += incoming;
            size -= incoming;
        }
        if (final && (bom_offset != encoding.bom.size() || !carry.empty()))
            decode_failed("target file ends in an incomplete encoded character");
    }
};

TextDecoder::TextDecoder(DetectedTextEncoding encoding, bool verify_roundtrip)
    : impl_(new Impl(std::move(encoding), verify_roundtrip)) {
}
TextDecoder::~TextDecoder() = default;
TextDecoder::TextDecoder(TextDecoder&& other) noexcept = default;
TextDecoder& TextDecoder::operator=(TextDecoder&& other) noexcept = default;
void TextDecoder::feed(
    const char* bytes,
    std::size_t size,
    bool final,
    const std::function<void(const char*, std::size_t)>& sink
) {
    impl_->feed(bytes, size, final, sink);
}

DetectedTextEncoding detect_file_encoding(FILE* file) {
    const auto sample = read_encoding_sample(file);
    rewind_file(file);
    return classify_prefix(sample.data(), sample.size(), sample.size() < MAX_ENCODING_SAMPLE_BYTES);
}

DetectedTextEncoding probe_file_encoding(
    FILE* file,
    bool allow_autodetect,
    std::uint64_t max_bytes
) {
    try {
        DetectedTextEncoding encoding;
        if (allow_autodetect) {
            const auto sample = read_encoding_sample(file);
            const bool eof = sample.size() < MAX_ENCODING_SAMPLE_BYTES;
            encoding = classify_prefix(sample.data(), sample.size(), eof);
            if (encoding.kind_id == 0U) {
                Utf8Probe utf8;
                utf8.feed(sample.data(), sample.size());
                if (!utf8.valid || (eof && utf8.offset))
                    decode_failed("target file is not valid utf-8 text");
            } else {
                decode_checked(
                    encoding,
                    [&](const std::function<void(const char*, std::size_t, bool)>& visitor) {
                        visit_text_bytes(sample.data(), sample.size(), eof, visitor);
                    },
                    [](const char*, std::size_t) {}
                );
            }
        } else {
            rewind_file(file);
            Utf8Probe utf8;
            scan(file, max_bytes, [&](const char* data, std::size_t size, bool) {
                utf8.feed(data, size);
            });
            if (!utf8.valid || utf8.offset)
                decode_failed("target file is not valid utf-8 text");
        }
        rewind_file(file);
        return encoding;
    } catch (...) {
        std::clearerr(file);
        (void)std::fseek(file, 0L, SEEK_SET);
        throw;
    }
}

TextFile TextFile::from_bytes(std::string bytes, bool allow_autodetect) {
    TextFile result;
    if (allow_autodetect) {
        const auto size = std::min(bytes.size(), MAX_ENCODING_SAMPLE_BYTES);
        result.encoding_ = classify_prefix(bytes.data(), size, size == bytes.size());
    }
    if (result.encoding_.kind_id == 0U) {
        if (!utf8_text::valid(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()))
            decode_failed("target file is not valid utf-8 text");
        result.text_ = std::move(bytes);
        return result;
    }
    decode_checked(
        result.encoding_,
        [&](const std::function<void(const char*, std::size_t, bool)>& visitor) {
            visit_text_bytes(bytes.data(), bytes.size(), true, visitor);
        },
        [&](const char* text, std::size_t size) { result.text_.append(text, size); }
    );
    return result;
}

TextFile TextFile::from_bytes_with_encoding(
    std::string bytes,
    const DetectedTextEncoding* explicit_encoding
) {
    TextFile result;
    if (explicit_encoding)
        result.encoding_ = *explicit_encoding;
    if (result.encoding_.kind_id == 0U) {
        if (!utf8_text::valid(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()))
            decode_failed("target file is not valid UTF-8 text");
        result.text_ = std::move(bytes);
        return result;
    }
    decode_checked(
        result.encoding_,
        [&](const std::function<void(const char*, std::size_t, bool)>& visitor) {
            visit_text_bytes(bytes.data(), bytes.size(), true, visitor);
        },
        [&](const char* text, std::size_t size) { result.text_.append(text, size); }
    );
    return result;
}

TextFile TextFile::load(
    FILE* file,
    bool allow_autodetect,
    std::uint64_t max_bytes,
    std::size_t size_hint,
    const DetectedTextEncoding* explicit_encoding
) {
    TextFile result;
    if (explicit_encoding)
        result.encoding_ = *explicit_encoding;
    else if (allow_autodetect)
        result.encoding_ = detect_file_encoding(file);
    else
        rewind_file(file);
    if (result.encoding_.kind_id == 0U) {
        result.text_.reserve(
            static_cast<std::size_t>(std::min<std::uint64_t>(size_hint, max_bytes))
        );
        scan(file, max_bytes, [&](const char* bytes, std::size_t size, bool) {
            result.text_.append(bytes, size);
        });
        if (!utf8_text::valid(
                reinterpret_cast<const std::uint8_t*>(result.text_.data()),
                result.text_.size()
            ))
            decode_failed("target file is not valid utf-8 text");
        return result;
    }
    decode_checked(
        result.encoding_,
        [&](const std::function<void(const char*, std::size_t, bool)>& visitor) {
            scan(file, max_bytes, visitor);
        },
        [&](const char* text, std::size_t size) { result.text_.append(text, size); }
    );
    return result;
}

bool text_encoding_from_label(const std::string& label, DetectedTextEncoding* encoding) {
    std::size_t begin = 0U;
    std::size_t end = label.size();
    while (begin < end && static_cast<unsigned char>(label[begin]) <= 0x20U)
        ++begin;
    while (end > begin && static_cast<unsigned char>(label[end - 1U]) <= 0x20U)
        --end;
    std::string canonical;
    canonical.reserve(end - begin);
    for (std::size_t i = begin; i < end; ++i) {
        const auto byte = label[i];
        const auto value = static_cast<unsigned char>(byte);
        if (value < 0x21U || value >= 0x7fU)
            return false;
        canonical.push_back(static_cast<char>(std::toupper(value)));
    }
    *encoding = DetectedTextEncoding();
    if (canonical == "UTF-8" || canonical == "UTF8" || canonical == "ASCII"
        || canonical == "US-ASCII")
        return true;
    if (canonical == "UTF-16" || canonical == "UTF-16LE" || canonical == "UTF16LE") {
        encoding->kind_id = 1U;
        return true;
    }
    if (canonical == "UTF-16BE" || canonical == "UTF16BE") {
        encoding->kind_id = 2U;
        return true;
    }
    if (!legacy_encoding_from_label(canonical, &encoding->legacy))
        return false;
    encoding->kind_id = 3U;
    return true;
}
