#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

#include "core/legacy_encoding.h"

// Text decoding for the file tools and the patch engine.
//
// The FastPath is byte-identical to UTF-8. When decoding with autodetection
// enabled, a file that is not valid UTF-8 is decoded with a detected encoding
// and rewritten in that same encoding, so a read/modify/write cycle preserves
// the bytes around the change.

struct DetectedTextEncoding {
    DetectedTextEncoding() : kind_id(0U), bom_length(0U) {}

    // Stable identifier for the detected encoding. Only the decoder in this
    // translation unit interprets it.
    std::uint32_t kind_id;
    // Leading bytes reproduced verbatim when the text is written back.
    std::string bom;
    // Length of the byte-order mark removed from the original content.
    std::size_t bom_length;
    // Set when kind_id identifies a statistically detected legacy encoding.
    LegacyEncoding legacy;
};

class TextFileError : public std::runtime_error {
public:
    enum Kind : std::uint8_t {
        READ_FAILED,
        TOO_LARGE,
        DECODE_FAILED,
        ENCODE_FAILED,
        BINARY,
    };

    TextFileError(Kind kind, const std::string& message)
        : std::runtime_error(message), kind_(kind) {}

    Kind kind() const { return kind_; }

private:
    Kind kind_;
};

// Decoded text plus the encoding needed to write it back.
class TextFile {
public:
    // Decode raw file bytes. `allow_autodetect` enables the
    // experimental_apply_patch_target_encoding_autodetect behavior; when false
    // only UTF-8 is accepted.
    static TextFile from_bytes(std::string bytes, bool allow_autodetect);
    static TextFile from_bytes_with_encoding(
        std::string bytes,
        const DetectedTextEncoding* encoding
    );
    // The caller owns the descriptor. Decode directly into the owned source text.
    static TextFile load(
        FILE* file,
        bool allow_autodetect,
        std::uint64_t max_bytes,
        std::size_t size_hint = 0U,
        const DetectedTextEncoding* encoding = nullptr
    );

    const std::string& text() const { return text_; }
    std::string take_text() { return std::move(text_); }
    const DetectedTextEncoding& encoding() const { return encoding_; }

private:
    std::string text_;
    DetectedTextEncoding encoding_;
};

bool text_encoding_from_label(const std::string& label, DetectedTextEncoding* encoding);

// True when decoded text looks like text rather than a binary blob: no NUL
// bytes, and only a small share of control characters.
bool looks_like_text(const std::string& text);

// Encoding metadata is independent of the original file contents.
std::string encode_text(const DetectedTextEncoding& encoding, const std::string& text);

// Encode a complete UTF-8 span, without a BOM. The sink consumes each borrowed
// chunk synchronously. Callers emit encoding.bom once at the file boundary.
void encode_text_span(
    const DetectedTextEncoding& encoding,
    const char* text,
    std::size_t size,
    const std::function<void(const char*, std::size_t)>& sink
);

// Maintains stateful encoding state across text spans in one output file.
class TextEncoder {
public:
    explicit TextEncoder(DetectedTextEncoding encoding);
    ~TextEncoder();
    TextEncoder(TextEncoder&& other) noexcept;
    TextEncoder& operator=(TextEncoder&& other) noexcept;
    TextEncoder(const TextEncoder&) = delete;
    TextEncoder& operator=(const TextEncoder&) = delete;
    void feed(
        const char* text,
        std::size_t size,
        const std::function<void(const char*, std::size_t)>& sink
    );
    // Internal input consists of complete, already validated UTF-8 sequences.
    // Ownership remains with the caller until the synchronous sink returns.
    void feed_validated(
        const char* text,
        std::size_t size,
        const std::function<void(const char*, std::size_t)>& sink
    );
    void finish(const std::function<void(const char*, std::size_t)>& sink);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Check only caller-introduced text before opening an edit/patch destination.
// Actual source re-encoding and encoded byte limits remain incremental.
void validate_new_text(const DetectedTextEncoding& encoding, const char* text, std::size_t size);

// Reuses one encoder and batches short introduced spans during preflight.
class NewTextValidator {
public:
    explicit NewTextValidator(const DetectedTextEncoding& encoding);
    void feed(const char* text, std::size_t size);
    void finish();

private:
    TextEncoder encoder_;
    std::string pending_;
    bool needs_encoding_;
};

// Select an encoding using a bounded prefix, then rewind the descriptor.
DetectedTextEncoding detect_file_encoding(FILE* file);

// Check the old content before a full replacement. Autodetection checks only
// the sample. With autodetection disabled, enforce the whole-source UTF-8 policy.
DetectedTextEncoding probe_file_encoding(
    FILE* file,
    bool allow_autodetect,
    std::uint64_t max_bytes
);

class TextDecoder {
public:
    explicit TextDecoder(DetectedTextEncoding encoding, bool verify_roundtrip = false);
    ~TextDecoder();
    TextDecoder(TextDecoder&& other) noexcept;
    TextDecoder& operator=(TextDecoder&& other) noexcept;
    TextDecoder(const TextDecoder&) = delete;
    TextDecoder& operator=(const TextDecoder&) = delete;
    void feed(
        const char* bytes,
        std::size_t size,
        bool final,
        const std::function<void(const char*, std::size_t)>& sink
    );

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Internal complete-sequence block conversion, shared by the incremental
// decoder and the owning compatibility API.
void decode_text_block(
    const DetectedTextEncoding& encoding,
    const char* bytes,
    std::size_t size,
    std::string* decoded
);
void encode_text_block(
    const DetectedTextEncoding& encoding,
    const std::string& text,
    std::string* encoded
);
void encode_text_block(
    const DetectedTextEncoding& encoding,
    const char* text,
    std::size_t size,
    std::string* encoded
);
