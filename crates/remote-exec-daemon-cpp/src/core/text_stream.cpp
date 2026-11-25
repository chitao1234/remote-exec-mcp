#include "core/text_file.h"

#include <algorithm>
#include <array>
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
std::uint64_t scan(FILE* file, std::uint64_t max_bytes, Visitor visitor) {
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

class EncodingProbe {
public:
    explicit EncodingProbe(bool allow_autodetect)
        : allow_autodetect_(allow_autodetect), iso_valid_(allow_autodetect) {
        prefix_.reserve(1024U);
    }
    void feed(const char* data, std::size_t count, bool final) {
        size_ += count;
        utf8_.feed(data, count);
        if (count && prefix_.size() < 1024U)
            prefix_.append(data, std::min(count, 1024U - prefix_.size()));
        if (!allow_autodetect_)
            return;
        detector_.feed(data, count);
        if (!iso_valid_)
            return;
        if (count)
            iso_originals_.insert(iso_originals_.end(), data, data + count);
        iso_valid_ = iso_decoder_.feed(data, count, final, &decoded_)
                     && iso_encoder_.feed(decoded_.data(), decoded_.size(), final, &encoded_);
        if (!iso_valid_)
            return;
        for (const char byte : encoded_) {
            if (iso_originals_.empty() || iso_originals_.front() != byte) {
                iso_valid_ = false;
                return;
            }
            iso_originals_.pop_front();
        }
        if (iso_originals_.size() > MAX_ISO2022_JP_ROUNDTRIP_PENDING)
            iso_valid_ = false;
        iso_text_.feed(decoded_.data(), decoded_.size());
        iso_decoded_bytes_ += decoded_.size();
    }
    std::size_t iso_decoded_bytes() const { return iso_decoded_bytes_; }
    // Owning source decoding rejected a canonical ISO binary candidate; the
    // descriptor-only overwrite probe historically retained its UTF-8 fallback.
    DetectedTextEncoding finish(bool reject_binary_iso) {
        DetectedTextEncoding encoding;
        const bool utf8_bom =
            prefix_.size() >= 3U && prefix_.compare(0U, 3U, "\xef\xbb\xbf", 3U) == 0;
        if (allow_autodetect_ && iso_valid_ && iso_decoder_.saw_jis0208() && iso_originals_.empty()
            && !utf8_bom) {
            if (!iso_text_.valid() && reject_binary_iso)
                throw TextFileError(
                    TextFileError::BINARY,
                    "detected content does not look like text"
                );
            if (iso_text_.valid()) {
                encoding.kind_id = 3U;
                encoding.legacy.id = LEGACY_ENCODING_ISO_2022_JP;
                return encoding;
            }
        }
        if (utf8_.valid && !utf8_.offset)
            return encoding;
        if (!allow_autodetect_)
            decode_failed(
                "target file is not valid utf-8 text; enable "
                "experimental_apply_patch_target_encoding_autodetect to decode other encodings"
            );
        if (utf8_bom)
            decode_failed("target file encoding could not be detected");
        if (prefix_.size() >= 2U
            && (prefix_.compare(0U, 2U, "\xff\xfe", 2U) == 0
                || prefix_.compare(0U, 2U, "\xfe\xff", 2U) == 0)) {
            encoding.kind_id = static_cast<unsigned char>(prefix_[0]) == 0xffU ? 1U : 2U;
            encoding.bom.assign(prefix_, 0U, 2U);
            encoding.bom_length = 2U;
        } else {
            std::size_t odd = 0U, even = 0U;
            for (std::size_t i = 0U; i + 1U < prefix_.size(); i += 2U) {
                even += prefix_[i] == '\0';
                odd += prefix_[i + 1U] == '\0';
            }
            const auto pairs = prefix_.size() / 2U;
            if (size_ >= 4U && size_ % 2U == 0U && pairs && odd * 4U >= pairs * 3U && !even)
                encoding.kind_id = 1U;
            else if (size_ >= 4U && size_ % 2U == 0U && pairs && even * 4U >= pairs * 3U && !odd)
                encoding.kind_id = 2U;
            else if (detector_.finish(&encoding.legacy))
                encoding.kind_id = 3U;
            else
                decode_failed("target file encoding could not be detected");
        }
        return encoding;
    }

private:
    bool allow_autodetect_;
    bool iso_valid_;
    std::uint64_t size_ = 0U;
    std::size_t iso_decoded_bytes_ = 0U;
    Utf8Probe utf8_;
    LegacyEncodingDetector detector_;
    Iso2022JpDecoder iso_decoder_;
    Iso2022JpEncoder iso_encoder_;
    std::deque<char> iso_originals_;
    TextProbe iso_text_;
    std::string prefix_;
    std::string decoded_;
    std::string encoded_;
};

DetectedTextEncoding classify_bytes(
    const std::string& bytes,
    bool allow_autodetect,
    std::size_t* iso_decoded_bytes = nullptr
) {
    // The ordinary UTF-8 path avoids detector work. ISO-2022-JP's JIS escape
    // takes precedence only when automatic detection was explicitly enabled.
    const bool utf8_bom = bytes.size() >= 3U && bytes.compare(0U, 3U, "\xef\xbb\xbf", 3U) == 0;
    bool jis_escape = false;
    if (allow_autodetect && !utf8_bom) {
        auto at = bytes.find('\x1b');
        while (at != std::string::npos && at + 2U < bytes.size()) {
            if (bytes[at + 1U] == '$' && (bytes[at + 2U] == '@' || bytes[at + 2U] == 'B')) {
                jis_escape = true;
                break;
            }
            at = bytes.find('\x1b', at + 1U);
        }
    }
    if (!jis_escape
        && utf8_text::valid(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()))
        return DetectedTextEncoding();
    EncodingProbe probe(allow_autodetect);
    for (std::size_t offset = 0U; offset < bytes.size();) {
        const auto count = std::min(BLOCK_BYTES, bytes.size() - offset);
        probe.feed(bytes.data() + offset, count, false);
        offset += count;
    }
    probe.feed(nullptr, 0U, true);
    if (iso_decoded_bytes)
        *iso_decoded_bytes = probe.iso_decoded_bytes();
    return probe.finish(true);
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

DetectedTextEncoding detect_impl(FILE* file, bool allow_autodetect, std::uint64_t max_bytes) {
    rewind_file(file);
    EncodingProbe probe(allow_autodetect);
    scan(file, max_bytes, [&](const char* bytes, std::size_t count, bool final) {
        probe.feed(bytes, count, final);
    });
    const auto encoding = probe.finish(false);
    if (encoding.kind_id == 0U
        || (encoding.kind_id == 3U && encoding.legacy.id == LEGACY_ENCODING_ISO_2022_JP))
        return encoding;
    rewind_file(file);
    decode_checked(
        encoding,
        [&](const std::function<void(const char*, std::size_t, bool)>& visitor) {
            scan(file, max_bytes, visitor);
        },
        [](const char*, std::size_t) {}
    );
    return encoding;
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
            if (encoded.size() != size || std::memcmp(bytes, encoded.data(), size))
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

DetectedTextEncoding detect_file_encoding(
    FILE* file,
    bool allow_autodetect,
    std::uint64_t max_bytes
) {
    try {
        auto encoding = detect_impl(file, allow_autodetect, max_bytes);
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
    result.encoding_ = classify_bytes(bytes, allow_autodetect);
    if (result.encoding_.kind_id == 0U) {
        result.text_ = std::move(bytes);
        return result;
    }
    decode_checked(
        result.encoding_,
        [&](const std::function<void(const char*, std::size_t, bool)>& visitor) {
            for (std::size_t offset = 0U; offset < bytes.size();) {
                const auto count = std::min(BLOCK_BYTES, bytes.size() - offset);
                visitor(bytes.data() + offset, count, false);
                offset += count;
            }
            visitor(nullptr, 0U, true);
        },
        [&](const char* text, std::size_t size) { result.text_.append(text, size); }
    );
    return result;
}

TextFile TextFile::load(
    FILE* file,
    bool allow_autodetect,
    std::uint64_t max_bytes,
    std::size_t size_hint
) {
    rewind_file(file);
    std::string raw;
    raw.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(size_hint, max_bytes)));
    scan(file, max_bytes, [&](const char* bytes, std::size_t size, bool) {
        raw.append(bytes, size);
    });
    TextFile result;
    std::size_t decoded_bytes = 0U;
    result.encoding_ = classify_bytes(raw, allow_autodetect, &decoded_bytes);
    if (result.encoding_.kind_id == 0U) {
        result.text_ = std::move(raw);
        return result;
    }
    if (!(result.encoding_.kind_id == 3U
          && result.encoding_.legacy.id == LEGACY_ENCODING_ISO_2022_JP)) {
        // Count with the same bounded decoder, while raw bytes are borrowed.
        // Reserving once avoids a document-sized geometric-growth allocation
        // alongside the decoded source. ISO classification already counted it.
        TextDecoder counter(result.encoding_);
        for (std::size_t offset = 0U; offset < raw.size();) {
            const auto count = std::min(BLOCK_BYTES, raw.size() - offset);
            counter.feed(raw.data() + offset, count, false, [&](const char*, std::size_t size) {
                decoded_bytes += size;
            });
            offset += count;
        }
        counter.feed(nullptr, 0U, true, [&](const char*, std::size_t size) {
            decoded_bytes += size;
        });
    }
    // Release the raw allocation before decoding grows its sole owned source.
    std::string().swap(raw);
    result.text_.reserve(decoded_bytes);
    rewind_file(file);
    decode_checked(
        result.encoding_,
        [&](const std::function<void(const char*, std::size_t, bool)>& visitor) {
            scan(file, max_bytes, visitor);
        },
        [&](const char* text, std::size_t size) { result.text_.append(text, size); }
    );
    return result;
}
