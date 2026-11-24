#include "core/text_file.h"

#include "core/encoding_detect.h"
#include "core/legacy_encoding.h"
#include "core/utf8_text.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace {

// Encoding identifiers. utf-8 is the implicit encoding for the fast path;
// the remaining values are produced by detection.
const std::uint32_t ENCODING_UTF8 = 0U;
const std::uint32_t ENCODING_UTF16LE = 1U;
const std::uint32_t ENCODING_UTF16BE = 2U;
// A legacy encoding detected statistically. The concrete encoding is carried
// in DetectedTextEncoding::legacy.
const std::uint32_t ENCODING_LEGACY = 3U;

const char UTF8_BOM[] = "\xEF\xBB\xBF";
const std::size_t UTF8_BOM_LEN = 3U;
const std::size_t UTF16_BOM_LEN = 2U;

void append_utf8_code_point(std::uint32_t code_point, std::string* out) {
    if (code_point <= 0x7FU) {
        out->push_back(static_cast<char>(code_point));
        return;
    }
    if (code_point <= 0x7FFU) {
        out->push_back(static_cast<char>(0xC0U | (code_point >> 6)));
        out->push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        return;
    }
    if (code_point <= 0xFFFFU) {
        out->push_back(static_cast<char>(0xE0U | (code_point >> 12)));
        out->push_back(static_cast<char>(0x80U | ((code_point >> 6) & 0x3FU)));
        out->push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
        return;
    }
    out->push_back(static_cast<char>(0xF0U | (code_point >> 18)));
    out->push_back(static_cast<char>(0x80U | ((code_point >> 12) & 0x3FU)));
    out->push_back(static_cast<char>(0x80U | ((code_point >> 6) & 0x3FU)));
    out->push_back(static_cast<char>(0x80U | (code_point & 0x3FU)));
}

void encode_utf16(const std::string& text, bool little_endian, std::string* out) {
    out->clear();
    out->reserve(text.size() * 2U);

    std::size_t i = 0U;
    while (i < text.size()) {
        std::uint32_t code_point = 0U;
        const unsigned char first = static_cast<unsigned char>(text[i]);
        std::size_t width = 1U;
        if (first < 0x80U) {
            code_point = first;
        } else if ((first & 0xE0U) == 0xC0U) {
            width = 2U;
            code_point = first & 0x1FU;
        } else if ((first & 0xF0U) == 0xE0U) {
            width = 3U;
            code_point = first & 0x0FU;
        } else if ((first & 0xF8U) == 0xF0U) {
            width = 4U;
            code_point = first & 0x07U;
        } else {
            throw TextFileError(TextFileError::ENCODE_FAILED, "updated text is not valid UTF-8");
        }
        if (i + width > text.size()) {
            throw TextFileError(TextFileError::ENCODE_FAILED, "updated text is not valid UTF-8");
        }
        for (std::size_t k = 1U; k < width; ++k) {
            code_point = (code_point << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3FU);
        }
        i += width;

        std::uint32_t units[2] = {0U, 0U};
        std::size_t unit_count = 1U;
        if (code_point <= 0xFFFFU) {
            units[0] = code_point;
        } else {
            const std::uint32_t adjusted = code_point - 0x10000U;
            units[0] = 0xD800U + (adjusted >> 10);
            units[1] = 0xDC00U + (adjusted & 0x3FFU);
            unit_count = 2U;
        }

        for (std::size_t u = 0U; u < unit_count; ++u) {
            const std::uint16_t unit = static_cast<std::uint16_t>(units[u]);
            if (little_endian) {
                out->push_back(static_cast<char>(unit & 0xFFU));
                out->push_back(static_cast<char>((unit >> 8) & 0xFFU));
            } else {
                out->push_back(static_cast<char>((unit >> 8) & 0xFFU));
                out->push_back(static_cast<char>(unit & 0xFFU));
            }
        }
    }
}

// Decode UTF-16 into UTF-8. `bytes` excludes any byte-order mark.
bool decode_utf16(const char* bytes, std::size_t size, bool little_endian, std::string* out) {
    if (size % 2U != 0U) {
        return false;
    }

    out->clear();
    out->reserve(size);
    for (std::size_t i = 0U; i < size; i += 2U) {
        const unsigned char low_byte = static_cast<unsigned char>(bytes[i]);
        const unsigned char high_byte = static_cast<unsigned char>(bytes[i + 1U]);
        std::uint32_t unit = 0U;
        if (little_endian) {
            unit =
                static_cast<std::uint32_t>(low_byte) | (static_cast<std::uint32_t>(high_byte) << 8);
        } else {
            unit =
                (static_cast<std::uint32_t>(low_byte) << 8) | static_cast<std::uint32_t>(high_byte);
        }

        if (unit >= 0xD800U && unit <= 0xDBFFU) {
            if (i + 3U >= size) {
                return false;
            }
            const unsigned char next_low = static_cast<unsigned char>(bytes[i + 2U]);
            const unsigned char next_high = static_cast<unsigned char>(bytes[i + 3U]);
            std::uint32_t trail = 0U;
            if (little_endian) {
                trail = static_cast<std::uint32_t>(next_low)
                        | (static_cast<std::uint32_t>(next_high) << 8);
            } else {
                trail = (static_cast<std::uint32_t>(next_low) << 8)
                        | static_cast<std::uint32_t>(next_high);
            }
            if (trail < 0xDC00U || trail > 0xDFFFU) {
                return false;
            }
            const std::uint32_t code_point =
                0x10000U + ((unit - 0xD800U) << 10) + (trail - 0xDC00U);
            append_utf8_code_point(code_point, out);
            i += 2U;
            continue;
        }
        if (unit >= 0xDC00U && unit <= 0xDFFFU) {
            return false;
        }

        append_utf8_code_point(unit, out);
    }
    return true;
}

// Guesses UTF-16 for BOM-less content. NUL padding is the only signal strong
// enough to act on without a full statistical detector; plain text never
// carries NUL bytes in either byte position.
bool looks_like_utf16_without_bom(const std::string& bytes, bool* little_endian) {
    if (bytes.size() < 4U || bytes.size() % 2U != 0U) {
        return false;
    }

    std::size_t odd_nuls = 0U;
    std::size_t even_nuls = 0U;
    const std::size_t limit = bytes.size() < 1024U ? bytes.size() : 1024U;
    for (std::size_t i = 0U; i + 1U < limit; i += 2U) {
        if (bytes[i] == '\0') {
            even_nuls += 1U;
        }
        if (bytes[i + 1U] == '\0') {
            odd_nuls += 1U;
        }
    }

    const std::size_t pairs = limit / 2U;
    if (pairs == 0U) {
        return false;
    }
    // Latin and CJK text in UTF-16LE leaves every odd byte clear; UTF-16BE
    // leaves every even byte clear.
    if (odd_nuls * 4U >= pairs * 3U && even_nuls == 0U) {
        *little_endian = true;
        return true;
    }
    if (even_nuls * 4U >= pairs * 3U && odd_nuls == 0U) {
        *little_endian = false;
        return true;
    }
    return false;
}

// Full detection stage. Handles the byte-order marks and BOM-less UTF-16; the
// statistical legacy-encoding stage is layered on top of this.
bool detect_and_decode(const std::string& bytes, std::string* text, DetectedTextEncoding* out) {
    if (bytes.size() >= UTF8_BOM_LEN
        && bytes.compare(0U, UTF8_BOM_LEN, UTF8_BOM, UTF8_BOM_LEN) == 0)
        return false;

    if (bytes.size() >= UTF16_BOM_LEN) {
        const unsigned char first = static_cast<unsigned char>(bytes[0]);
        const unsigned char second = static_cast<unsigned char>(bytes[1]);
        bool little_endian = false;
        bool has_bom = false;
        if (first == 0xFFU && second == 0xFEU) {
            little_endian = true;
            has_bom = true;
            out->kind_id = ENCODING_UTF16LE;
        } else if (first == 0xFEU && second == 0xFFU) {
            little_endian = false;
            has_bom = true;
            out->kind_id = ENCODING_UTF16BE;
        }

        if (has_bom) {
            if (!decode_utf16(
                    bytes.data() + UTF16_BOM_LEN,
                    bytes.size() - UTF16_BOM_LEN,
                    little_endian,
                    text
                )) {
                return false;
            }
            out->bom.assign(bytes, 0U, UTF16_BOM_LEN);
            out->bom_length = UTF16_BOM_LEN;
            return true;
        }
    }

    bool little_endian = false;
    if (looks_like_utf16_without_bom(bytes, &little_endian)) {
        if (!decode_utf16(bytes.data(), bytes.size(), little_endian, text)) {
            return false;
        }
        out->kind_id = little_endian ? ENCODING_UTF16LE : ENCODING_UTF16BE;
        // A BOM-less file stays BOM-less; only the byte order is remembered.
        out->bom.clear();
        out->bom_length = 0U;
        return true;
    }

    // Statistical detection for legacy encodings. The caller verifies the
    // result re-encodes to exactly these bytes, so a wrong guess is rejected
    // rather than silently applied.
    LegacyEncoding legacy;
    if (detect_legacy_encoding(bytes, &legacy)) {
        if (!legacy_encoding_decode(legacy, bytes, text)) {
            return false;
        }
        out->kind_id = ENCODING_LEGACY;
        out->legacy = legacy;
        out->bom.clear();
        out->bom_length = 0U;
        return true;
    }

    return false;
}

} // namespace

bool looks_like_text(const std::string& text) {
    if (text.find('\0') != std::string::npos) {
        return false;
    }

    std::size_t suspicious_controls = 0U;
    std::size_t char_count = 0U;
    std::size_t i = 0U;
    while (i < text.size()) {
        const unsigned char byte = static_cast<unsigned char>(text[i]);
        std::size_t width = 1U;
        if (byte < 0x80U) {
            if (byte < 0x20U && byte != '\n' && byte != '\r' && byte != '\t' && byte != '\f') {
                suspicious_controls += 1U;
            }
        } else if ((byte & 0xE0U) == 0xC0U) {
            width = 2U;
        } else if ((byte & 0xF0U) == 0xE0U) {
            width = 3U;
        } else if ((byte & 0xF8U) == 0xF0U) {
            width = 4U;
        }
        if (i + width > text.size()) {
            width = 1U;
        }
        char_count += 1U;
        i += width;
    }

    // All-clean text passes, and up to one suspicious control byte in twenty
    // is tolerated.
    return suspicious_controls == 0U
           || suspicious_controls * 20U <= (char_count == 0U ? 1U : char_count);
}

TextFile TextFile::from_bytes(std::string bytes, bool allow_autodetect) {
    TextFile file;
    std::string decoded;
    if (allow_autodetect
        && !(
            bytes.size() >= UTF8_BOM_LEN
            && bytes.compare(0U, UTF8_BOM_LEN, UTF8_BOM, UTF8_BOM_LEN) == 0
        )) {
        bool has_jis_escape = false;
        for (std::size_t i = 0U; i + 2U < bytes.size(); ++i) {
            has_jis_escape |= bytes[i] == '\x1b' && bytes[i + 1U] == '$'
                              && (bytes[i + 2U] == '@' || bytes[i + 2U] == 'B');
        }
        if (has_jis_escape) {
            DetectedTextEncoding iso2022_jp;
            iso2022_jp.kind_id = ENCODING_LEGACY;
            iso2022_jp.legacy.id = LEGACY_ENCODING_ISO_2022_JP;
            std::string iso_text;
            std::string reproduced;
            if (legacy_encoding_decode(iso2022_jp.legacy, bytes, &iso_text)
                && legacy_encoding_encode(iso2022_jp.legacy, iso_text, &reproduced)
                && reproduced == bytes) {
                if (!looks_like_text(iso_text))
                    throw TextFileError(
                        TextFileError::BINARY,
                        "detected content does not look like text"
                    );
                file.encoding_ = iso2022_jp;
                file.text_ = std::move(iso_text);
                return file;
            }
        }
    }
    if (utf8_text::valid(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size())) {
        // Deliberately not routed through detection: valid UTF-8 wins over a
        // byte-order mark guess; detection runs only after strict UTF-8
        // validation fails.
        file.text_ = std::move(bytes);
        file.encoding_.kind_id = ENCODING_UTF8;
        file.encoding_.bom.clear();
        file.encoding_.bom_length = 0U;
        return file;
    }

    if (!allow_autodetect) {
        throw TextFileError(
            TextFileError::DECODE_FAILED,
            "target file is not valid utf-8 text; enable "
            "experimental_apply_patch_target_encoding_autodetect to decode other encodings"
        );
    }

    DetectedTextEncoding detected;
    if (!detect_and_decode(bytes, &decoded, &detected)) {
        throw TextFileError(
            TextFileError::DECODE_FAILED,
            "target file encoding could not be detected"
        );
    }

    if (!looks_like_text(decoded)) {
        throw TextFileError(TextFileError::BINARY, "detected content does not look like text");
    }

    // Round-trip check. A decoding that cannot be reproduced byte for byte
    // would silently rewrite the file on an edit, so it is rejected here.
    std::size_t compared = detected.bom.size();
    bool equal = bytes.size() >= compared && bytes.compare(0U, compared, detected.bom) == 0;
    encode_text_span(
        detected,
        decoded.data(),
        decoded.size(),
        [&](const char* data, std::size_t size) {
            if (compared > bytes.size() || size > bytes.size() - compared
                || std::memcmp(bytes.data() + compared, data, size) != 0) {
                equal = false;
            } else {
                compared += size;
            }
        }
    );
    if (!equal || compared != bytes.size()) {
        throw TextFileError(
            TextFileError::DECODE_FAILED,
            "detected content did not round-trip cleanly"
        );
    }
    TextFile candidate;
    candidate.encoding_ = detected;
    candidate.text_ = std::move(decoded);
    return candidate;
}

void decode_text_block(
    const DetectedTextEncoding& encoding,
    const char* bytes,
    std::size_t size,
    std::string* decoded
) {
    decoded->clear();
    if (encoding.kind_id == ENCODING_UTF8) {
        if (!utf8_text::valid(reinterpret_cast<const std::uint8_t*>(bytes), size))
            throw TextFileError(
                TextFileError::DECODE_FAILED,
                "target file is not valid utf-8 text"
            );
        decoded->assign(bytes, size);
    } else if (encoding.kind_id == ENCODING_UTF16LE || encoding.kind_id == ENCODING_UTF16BE) {
        if (!decode_utf16(bytes, size, encoding.kind_id == ENCODING_UTF16LE, decoded))
            throw TextFileError(
                TextFileError::DECODE_FAILED,
                "target file is not valid UTF-16 text"
            );
    } else if (encoding.kind_id == ENCODING_LEGACY) {
        if (!legacy_encoding_decode(encoding.legacy, bytes, size, decoded))
            throw TextFileError(
                TextFileError::DECODE_FAILED,
                "target file contains invalid encoded text"
            );
    } else {
        throw TextFileError(TextFileError::DECODE_FAILED, "target file encoding is unsupported");
    }
}

void encode_text_block(
    const DetectedTextEncoding& encoding,
    const std::string& text,
    std::string* encoded
) {
    encoded->clear();
    switch (encoding.kind_id) {
    case ENCODING_UTF8:
        *encoded = text;
        break;
    case ENCODING_UTF16LE:
        encode_utf16(text, true, encoded);
        break;
    case ENCODING_UTF16BE:
        encode_utf16(text, false, encoded);
        break;
    case ENCODING_LEGACY:
        if (!legacy_encoding_encode(encoding.legacy, text, encoded)) {
            throw TextFileError(
                TextFileError::ENCODE_FAILED,
                std::string("updated text cannot be represented in detected ")
                    + legacy_encoding_name(encoding.legacy) + " encoding"
            );
        }
        break;
    default:
        throw TextFileError(TextFileError::ENCODE_FAILED, "detected encoding cannot be re-encoded");
    }
}

std::string encode_text(const DetectedTextEncoding& encoding, const std::string& text) {
    std::string encoded;
    encode_text_block(encoding, text, &encoded);
    if (!encoding.bom.empty())
        encoded.insert(0U, encoding.bom);
    return encoded;
}

struct TextEncoder::Impl {
    DetectedTextEncoding encoding;
    Iso2022JpEncoder iso2022_jp;
    bool finished = false;
    explicit Impl(DetectedTextEncoding value) : encoding(std::move(value)) {}
};

TextEncoder::TextEncoder(DetectedTextEncoding encoding) : impl_(new Impl(std::move(encoding))) {
}
TextEncoder::~TextEncoder() = default;
TextEncoder::TextEncoder(TextEncoder&& other) noexcept = default;
TextEncoder& TextEncoder::operator=(TextEncoder&& other) noexcept = default;

void TextEncoder::feed(
    const char* text,
    std::size_t size,
    const std::function<void(const char*, std::size_t)>& sink
) {
    if (impl_->finished)
        throw TextFileError(TextFileError::ENCODE_FAILED, "text encoder is already finished");
    if (!utf8_text::valid(reinterpret_cast<const std::uint8_t*>(text), size))
        throw TextFileError(TextFileError::ENCODE_FAILED, "updated text is not valid UTF-8");
    if (impl_->encoding.kind_id == ENCODING_LEGACY
        && impl_->encoding.legacy.id == LEGACY_ENCODING_ISO_2022_JP) {
        std::string encoded;
        if (!impl_->iso2022_jp.feed(text, size, false, &encoded))
            throw TextFileError(
                TextFileError::ENCODE_FAILED,
                "updated text cannot be represented in detected ISO-2022-JP encoding"
            );
        if (!encoded.empty())
            sink(encoded.data(), encoded.size());
        return;
    }
    encode_text_span(impl_->encoding, text, size, sink);
}

void TextEncoder::finish(const std::function<void(const char*, std::size_t)>& sink) {
    if (impl_->finished)
        throw TextFileError(TextFileError::ENCODE_FAILED, "text encoder is already finished");
    impl_->finished = true;
    if (impl_->encoding.kind_id == ENCODING_LEGACY
        && impl_->encoding.legacy.id == LEGACY_ENCODING_ISO_2022_JP) {
        std::string encoded;
        if (!impl_->iso2022_jp.feed(nullptr, 0U, true, &encoded))
            throw TextFileError(
                TextFileError::ENCODE_FAILED,
                "unable to finish ISO-2022-JP encoding"
            );
        if (!encoded.empty())
            sink(encoded.data(), encoded.size());
    }
}

void encode_text_span(
    const DetectedTextEncoding& encoding,
    const char* text,
    std::size_t size,
    const std::function<void(const char*, std::size_t)>& sink
) {
    if (!utf8_text::valid(reinterpret_cast<const std::uint8_t*>(text), size)) {
        throw TextFileError(TextFileError::ENCODE_FAILED, "updated text is not valid UTF-8");
    }
    if (encoding.kind_id == ENCODING_UTF8) {
        if (size)
            sink(text, size);
        return;
    }
    DetectedTextEncoding chunk_encoding = encoding;
    chunk_encoding.bom.clear();
    chunk_encoding.bom_length = 0U;
    std::size_t offset = 0U;
    while (offset < size) {
        auto end = std::min(size, offset + 32U * 1024U);
        while (end < size && (static_cast<unsigned char>(text[end]) & 0xc0U) == 0x80U)
            --end;
        const auto encoded = encode_text(chunk_encoding, std::string(text + offset, end - offset));
        if (!encoded.empty())
            sink(encoded.data(), encoded.size());
        offset = end;
    }
}

void validate_new_text(const DetectedTextEncoding& encoding, const char* text, std::size_t size) {
    if (!utf8_text::valid(reinterpret_cast<const std::uint8_t*>(text), size))
        throw TextFileError(TextFileError::ENCODE_FAILED, "updated text is not valid UTF-8");
    if (encoding.kind_id == ENCODING_LEGACY)
        encode_text_span(encoding, text, size, [](const char*, std::size_t) {});
}
