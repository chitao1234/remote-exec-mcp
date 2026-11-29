#include "policy/file_ops.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "core/exception_message.h"
#include "core/logging.h"
#include "core/stdio_retry.h"
#include "core/text_file.h"
#include "core/utf8_text.h"
#include "platform/path_utils.h"
#include "platform/platform.h"
#include "platform/scoped_file.h"
#include "policy/path_authority.h"
#include "rpc/file_request_utils.h"
#include "rpc/server_request_utils.h"
#include "runtime/route_context.h"

namespace {

std::string system_error_detail(int code) {
    // These operations use CRT stdio/path wrappers, which report errno on
    // Windows too. GetLastError here can describe an unrelated old API call.
    return code ? errno_error::message_from_errno(code) + " (errno " + std::to_string(code) + ")"
                : "I/O failure without an errno value";
}

[[noreturn]] void file_io_failed(FileRpcCode code, const char* operation, const std::string& path) {
    const int native_code = errno;
    throw FileFailure(
        code,
        std::string(operation) + " file `" + path + "`: " + system_error_detail(native_code),
        path,
        native_code
    );
}

void enforce_max_bytes(
    const std::string& path,
    std::uint64_t length,
    std::uint64_t max_bytes,
    const char* resource = "file_bytes",
    const char* phase = "read"
);

std::string read_file_bytes(
    const PathAuthority& authority,
    const std::string& path,
    std::uint64_t max_bytes
) {
    ScopedFile input = authority.open_read(path);
    if (!input.valid()) {
        file_io_failed(FileRpcCode::ReadFailed, "open for read", path);
    }

    std::string bytes;
    char buffer[8192];
    while (true) {
        const std::uint64_t remaining = max_bytes - static_cast<std::uint64_t>(bytes.size());
        // Read at most one byte beyond the budget to distinguish an exact-size
        // file from one that grew after its metadata was checked.
        const std::size_t wanted =
            remaining < sizeof(buffer) ? static_cast<std::size_t>(remaining) + 1U : sizeof(buffer);
        const std::size_t received = stdio_retry::fread_some(input.get(), buffer, wanted);
        if (received > 0U) {
            enforce_max_bytes(path, static_cast<std::uint64_t>(bytes.size()) + received, max_bytes);
            bytes.append(buffer, received);
        }
        if (received < wanted) {
            if (std::ferror(input.get()) != 0) {
                file_io_failed(FileRpcCode::ReadFailed, "read", path);
            }
            break;
        }
    }
    return bytes;
}

void require_regular_file(const std::string& path, std::uint64_t max_bytes) {
    path_utils::PathMetadata metadata;
    if (!path_utils::path_metadata(path, &metadata)) {
        const bool missing = errno == ENOENT || errno == ENOTDIR;
        file_io_failed(missing ? FileRpcCode::Missing : FileRpcCode::ReadFailed, "stat", path);
    }
    if (!metadata.is_regular_file) {
        throw FileFailure(FileRpcCode::NotFile, "file path `" + path + "` is not a file");
    }
    enforce_max_bytes(path, metadata.size, max_bytes);
}

void enforce_max_bytes(
    const std::string& path,
    std::uint64_t length,
    std::uint64_t max_bytes,
    const char* resource,
    const char* phase
) {
    if (length > max_bytes) {
        std::ostringstream out;
        out << "file `" << path << "` is " << length << " bytes, exceeding max_read_bytes "
            << max_bytes;
        throw FileFailure(FileRpcCode::TooLarge, out.str(), path)
            .with_fact("phase", phase)
            .with_fact("actual_bytes", length)
            .with_fact("limit_bytes", max_bytes)
            .with_fact("limit_resource", resource);
    }
}

TextFile decode_text(
    std::string bytes,
    const TextDecodeSettings& settings,
    const std::string& path
) {
    try {
        return TextFile::from_bytes(std::move(bytes), settings.allow_encoding_autodetect);
    } catch (const TextFileError& ex) {
        switch (ex.kind()) {
        case TextFileError::TOO_LARGE:
            throw FileFailure(
                FileRpcCode::TooLarge,
                exception_message(std::current_exception()),
                path
            )
                .with_fact("phase", "decode")
                .with_fact("limit_resource", "file_bytes");
        case TextFileError::READ_FAILED:
            throw FileFailure(
                FileRpcCode::ReadFailed,
                "unable to read file `" + path
                    + "`: " + exception_message(std::current_exception()),
                path
            );
        case TextFileError::DECODE_FAILED:
        case TextFileError::ENCODE_FAILED:
        case TextFileError::BINARY:
            throw FileFailure(
                FileRpcCode::DecodeFailed,
                "unable to decode file `" + path
                    + "` as text: " + exception_message(std::current_exception()),
                path
            );
        }
    }
    throw FileFailure(
        FileRpcCode::DecodeFailed,
        "unable to decode file `" + path + "` as text",
        path
    );
}

DetectedTextEncoding probe_encoding(
    FILE* file,
    const TextDecodeSettings& settings,
    const std::string& path,
    std::uint64_t max_bytes
) {
    try {
        return detect_file_encoding(file, settings.allow_encoding_autodetect, max_bytes);
    } catch (const TextFileError& error) {
        if (error.kind() == TextFileError::TOO_LARGE)
            throw FileFailure(
                FileRpcCode::TooLarge,
                "file `" + path + "` exceeds max_read_bytes " + std::to_string(max_bytes),
                path
            )
                .with_fact("phase", "read")
                .with_fact("limit_resource", "file_bytes")
                .with_fact("limit_bytes", max_bytes);
        if (error.kind() == TextFileError::READ_FAILED)
            throw FileFailure(
                FileRpcCode::ReadFailed,
                "unable to read file `" + path
                    + "`: " + exception_message(std::current_exception()),
                path
            );
        throw FileFailure(
            FileRpcCode::DecodeFailed,
            "unable to decode file `" + path
                + "` as text: " + exception_message(std::current_exception()),
            path
        );
    }
}

template <typename Emit>
void write_encoded_pieces(
    const PathAuthority& authority,
    const std::string& path,
    const DetectedTextEncoding& encoding,
    bool create_parent,
    Emit emit
) {
    ScopedFile output = authority.open_write(path, create_parent);
    if (!output.valid())
        file_io_failed(FileRpcCode::WriteFailed, "open for write", path);
    const auto sink = [&](const char* data, std::size_t size) {
        if (size && !stdio_retry::fwrite_all(output.get(), data, size))
            file_io_failed(FileRpcCode::WriteFailed, "write", path);
    };
    try {
        sink(encoding.bom.data(), encoding.bom.size());
        TextEncoder encoder(encoding);
        emit([&](const char* data, std::size_t size) { encoder.feed(data, size, sink); });
        encoder.finish(sink);
    } catch (const TextFileError& error) {
        throw FileFailure(
            FileRpcCode::WriteFailed,
            "unable to encode updated text for file `" + path
                + "`: " + exception_message(std::current_exception()),
            path
        )
            .with_fact("phase", "encode");
    }
    if (output.close() != 0)
        file_io_failed(FileRpcCode::WriteFailed, "fclose after write", path);
}

std::uint64_t normalize_offset(bool has_offset, std::uint64_t offset) {
    if (!has_offset || offset == 0U) {
        return 1U;
    }
    return offset;
}

std::string format_u64(std::uint64_t value) {
    std::ostringstream out;
    out << value;
    return out.str();
}

bool valid_utf8_prefix(const char* bytes, std::size_t size) {
    for (std::size_t at = 0U; at < size;) {
        const auto lead = static_cast<unsigned char>(bytes[at]);
        const auto width = utf8_text::sequence_length(lead);
        if (!width)
            return false;
        for (std::size_t i = 1U; i < width && at + i < size; ++i)
            if (!utf8_text::is_valid_sequence_byte(
                    lead,
                    i,
                    static_cast<unsigned char>(bytes[at + i])
                ))
                return false;
        at += width;
    }
    return true;
}

void append_codepoint(std::uint32_t value, std::string* out) {
    if (value < 0x80U)
        out->push_back(static_cast<char>(value));
    else if (value < 0x800U) {
        out->push_back(static_cast<char>(0xc0U | (value >> 6)));
        out->push_back(static_cast<char>(0x80U | (value & 63U)));
    } else if (value < 0x10000U) {
        out->push_back(static_cast<char>(0xe0U | (value >> 12)));
        out->push_back(static_cast<char>(0x80U | ((value >> 6) & 63U)));
        out->push_back(static_cast<char>(0x80U | (value & 63U)));
    } else {
        out->push_back(static_cast<char>(0xf0U | (value >> 18)));
        out->push_back(static_cast<char>(0x80U | ((value >> 12) & 63U)));
        out->push_back(static_cast<char>(0x80U | ((value >> 6) & 63U)));
        out->push_back(static_cast<char>(0x80U | (value & 63U)));
    }
}

std::size_t count_occurrences(const std::string& haystack, TextView needle) {
    if (needle.empty()) {
        return 0U;
    }
    std::size_t count = 0U;
    std::size_t position = haystack.find(needle.data(), 0U, needle.size());
    while (position != std::string::npos) {
        count += 1U;
        position = haystack.find(needle.data(), position + needle.size(), needle.size());
    }
    return count;
}

} // namespace

struct FileReadStream::Impl {
    ScopedFile file;
    std::string path;
    std::array<char, 32U * 1024U> input;
    std::size_t input_at = 0U;
    std::size_t input_size = 0U;
    bool utf16 = false;
    bool little_endian = false;
    std::unique_ptr<TextDecoder> decoder;
    std::string decoded;
    std::size_t decoded_at = 0U;
    bool decoder_finished = false;
    std::uint64_t start;
    std::uint64_t end;
    std::uint64_t max_bytes;
    std::uint64_t emitted = 0U;
    std::uint64_t line = 1U;
    bool active = false;
    bool pending_cr = false;
    bool done = false;
    FileReadSummary summary;

    Impl(
        ScopedFile owned_file,
        const std::string& path_value,
        const TextDecodeSettings& settings,
        const FileReadRequestSpec& request
    )
        : file(std::move(owned_file)), path(path_value),
          start(normalize_offset(request.has_offset, request.offset)),
          end(start + std::min(request.limit - 1U, UINT64_MAX - start)),
          max_bytes(request.max_bytes) {
        input_size = stdio_retry::fread_some(file.get(), input.data(), input.size());
        if (std::ferror(file.get()))
            read_failed();
        if (settings.allow_encoding_autodetect && input_size >= 2U
            && ((static_cast<unsigned char>(input[0]) == 0xffU
                 && static_cast<unsigned char>(input[1]) == 0xfeU)
                || (static_cast<unsigned char>(input[0]) == 0xfeU
                    && static_cast<unsigned char>(input[1]) == 0xffU))) {
            utf16 = true;
            little_endian = static_cast<unsigned char>(input[0]) == 0xffU;
            input_at = 2U;
        } else if (settings.allow_encoding_autodetect
                   && !valid_utf8_prefix(input.data(), input_size)) {
            // Detection validates the source with bounded scratch and rewinds
            // this actual descriptor. The tool budget applies to the selected
            // formatted output, so it must not reject a larger source file.
            decoder.reset(new TextDecoder(probe_encoding(file.get(), settings, path, UINT64_MAX)));
            input_at = input_size;
        }
    }
    void read_failed() const { file_io_failed(FileRpcCode::ReadFailed, "open for read", path); }
    void decode_failed(const std::string& cause = "invalid or incomplete Unicode") const {
        throw FileFailure(
            FileRpcCode::DecodeFailed,
            "unable to decode file `" + path + "` as text: " + cause,
            path
        );
    }
    int byte() {
        if (decoder) {
            while (decoded_at == decoded.size()) {
                if (decoder_finished)
                    return -1;
                decoded.clear();
                decoded_at = 0U;
                const auto size = stdio_retry::fread_some(file.get(), input.data(), input.size());
                if (std::ferror(file.get()))
                    read_failed();
                decoder_finished = std::feof(file.get()) != 0;
                try {
                    decoder->feed(
                        input.data(),
                        size,
                        decoder_finished,
                        [&](const char* bytes, std::size_t count) { decoded.append(bytes, count); }
                    );
                } catch (const TextFileError&) {
                    decode_failed(exception_message(std::current_exception()));
                }
            }
            return static_cast<unsigned char>(decoded[decoded_at++]);
        }
        if (input_at == input_size) {
            input_size = stdio_retry::fread_some(file.get(), input.data(), input.size());
            input_at = 0U;
            if (std::ferror(file.get()))
                read_failed();
            if (!input_size)
                return -1;
        }
        return static_cast<unsigned char>(input[input_at++]);
    }
    unsigned required_byte() {
        const int value = byte();
        if (value < 0)
            decode_failed();
        return static_cast<unsigned>(value);
    }
    bool character(std::string* text) {
        const int first = byte();
        if (first < 0)
            return false;
        if (decoder) {
            // TextDecoder already validates and emits complete UTF-8
            // sequences. Consume its current chunk without decoding it again.
            const auto width = utf8_text::sequence_length(static_cast<unsigned char>(first));
            assert(width && width - 1U <= decoded.size() - decoded_at);
            text->append(decoded.data() + decoded_at - 1U, width);
            decoded_at += width - 1U;
            return true;
        }
        if (utf16) {
            const auto second = required_byte();
            const auto unit = little_endian ? static_cast<unsigned>(first) | (second << 8)
                                            : (static_cast<unsigned>(first) << 8) | second;
            std::uint32_t value = unit;
            if (unit >= 0xd800U && unit <= 0xdbffU) {
                const auto a = required_byte(), b = required_byte();
                const auto trail = little_endian ? a | (b << 8) : (a << 8) | b;
                if (trail < 0xdc00U || trail > 0xdfffU)
                    decode_failed();
                value = 0x10000U + ((unit - 0xd800U) << 10) + trail - 0xdc00U;
            } else if (unit >= 0xdc00U && unit <= 0xdfffU)
                decode_failed();
            append_codepoint(value, text);
            return true;
        }
        const auto width = utf8_text::sequence_length(static_cast<unsigned char>(first));
        if (!width)
            decode_failed();
        text->push_back(static_cast<char>(first));
        for (std::size_t i = 1U; i < width; ++i) {
            const auto next = required_byte();
            if (!utf8_text::is_valid_sequence_byte(
                    static_cast<unsigned char>(first),
                    i,
                    static_cast<unsigned char>(next)
                ))
                decode_failed();
            text->push_back(static_cast<char>(next));
        }
        return true;
    }
    void append(const std::string& text, std::string* chunk) {
        if (text.size() > max_bytes - emitted)
            throw FileFailure(
                FileRpcCode::TooLarge,
                "formatted read exceeds max_read_bytes " + format_u64(max_bytes),
                path
            )
                .with_fact("phase", "read")
                .with_fact("actual_bytes", emitted + text.size())
                .with_fact("limit_bytes", max_bytes)
                .with_fact("limit_resource", "formatted_bytes");
        emitted += text.size();
        chunk->append(text);
    }
    void finish(bool eof, std::string* chunk) {
        if (pending_cr) {
            append("\r", chunk);
            pending_cr = false;
        }
        summary.eof = eof;
        summary.has_total_lines = eof;
        summary.total_lines = line - 1U + (active ? 1U : 0U);
        if (!summary.lines_returned) {
            if (!summary.total_lines)
                append("(file is empty)", chunk);
            else
                append(
                    "(offset out of range, file only has " + format_u64(summary.total_lines)
                        + " lines)",
                    chunk
                );
        } else if (eof)
            append(
                "\n\n(EOF reached, file has " + format_u64(summary.total_lines) + " lines)",
                chunk
            );
        else
            append(
                "\n\n(showing lines " + format_u64(start) + "-"
                    + format_u64(start + summary.lines_returned - 1U) + "; total lines unknown)",
                chunk
            );
        done = true;
    }
    bool next(std::string* chunk) {
        chunk->clear();
        if (done)
            return false;
        while (chunk->size() < 32U * 1024U) {
            if (line > end) {
                finish(byte() < 0, chunk);
                break;
            }
            std::string ch;
            if (!character(&ch)) {
                finish(true, chunk);
                break;
            }
            const bool selected = line >= start;
            if (!active) {
                active = true;
                if (selected) {
                    append((summary.lines_returned ? "\n" : "") + format_u64(line) + ": ", chunk);
                    ++summary.lines_returned;
                }
            }
            if (ch == "\n") {
                pending_cr = false;
                active = false;
                ++line;
            } else if (selected) {
                if (pending_cr)
                    append("\r", chunk);
                pending_cr = ch == "\r";
                if (!pending_cr)
                    append(ch, chunk);
            }
        }
        return !chunk->empty();
    }
};

FileReadStream::FileReadStream(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
}
FileReadStream::~FileReadStream() {
}
bool FileReadStream::next(std::string* chunk) {
    try {
        return impl_->next(chunk);
    } catch (FileFailure& error) {
        if (error.path.empty())
            error.path = impl_->path;
        throw;
    }
}
const FileReadSummary& FileReadStream::completion() const {
    return impl_->summary;
}

std::unique_ptr<FileReadStream> open_file_read(
    const PathResolutionContext& paths,
    const TextDecodeSettings& settings,
    const FileReadRequestSpec& request
) {
    if (!request.limit || !request.max_bytes)
        throw FileFailure(
            FileRpcCode::InvalidRequest,
            "read.limit and read.max_bytes must be greater than zero"
        );
    const PathAuthority authority(paths);
    const auto path = authority.resolve(request.path, SANDBOX_READ);
    // File size does not constrain a selected range; actual formatted output does.
    path_utils::PathMetadata metadata;
    if (!authority.stat(path, &metadata)) {
        const bool missing = errno == ENOENT || errno == ENOTDIR;
        file_io_failed(missing ? FileRpcCode::Missing : FileRpcCode::ReadFailed, "stat", path);
    }
    if (!metadata.is_regular_file)
        throw FileFailure(FileRpcCode::NotFile, "file path `" + path + "` is not a file");
    auto file = authority.open_read(path);
    if (!file.valid())
        file_io_failed(FileRpcCode::ReadFailed, "open for read", path);
    return std::unique_ptr<FileReadStream>(new FileReadStream(
        std::unique_ptr<FileReadStream::Impl>(
            new FileReadStream::Impl(std::move(file), path, settings, request)
        )
    ));
}

FileReadOutcome read_file_text(
    const PathResolutionContext& paths,
    const TextDecodeSettings& settings,
    const FileReadRequestSpec& request
) {
    auto source = open_file_read(paths, settings, request);
    FileReadOutcome result;
    std::string chunk;
    while (source->next(&chunk))
        result.output += chunk;
    const auto& summary = source->completion();
    result.lines_returned = summary.lines_returned;
    result.has_total_lines = summary.has_total_lines;
    result.total_lines = summary.total_lines;
    result.eof = summary.eof;
    return result;
}

struct FileWriteStream::Impl {
    ScopedFile file;
    std::string path;
    DetectedTextEncoding encoding;
    TextEncoder encoder;
    std::string carry;
    std::uint64_t expected;
    std::uint64_t received = 0U;
    std::uint64_t encoded = 0U;
    std::uint64_t max_bytes;
    std::uint64_t lines = 0U;
    bool last_newline = false;
    bool created;
    Impl(
        ScopedFile output,
        std::string target,
        DetectedTextEncoding detected,
        std::uint64_t bytes,
        std::uint64_t limit,
        bool is_new
    )
        : file(std::move(output)), path(std::move(target)), encoding(std::move(detected)),
          encoder(encoding), expected(bytes), max_bytes(limit), created(is_new) {}
    void sink(const char* data, std::size_t size) {
        enforce_max_bytes(path, encoded + size, max_bytes, "encoded_file_bytes", "encode");
        if (size && !stdio_retry::fwrite_all(file.get(), data, size))
            file_io_failed(FileRpcCode::WriteFailed, "write", path);
        encoded += size;
    }
    void write(const char* data, std::size_t size) {
        if (size > expected - received)
            throw FileFailure(
                FileRpcCode::InvalidRequest,
                "file write exceeds its declared input length"
            );
        received += size;
        for (std::size_t i = 0U; i < size; ++i) {
            if (data[i] == '\n')
                ++lines;
            last_newline = data[i] == '\n';
        }
        std::string combined;
        if (!carry.empty()) {
            combined = std::move(carry);
            combined.append(data, size);
            data = combined.data();
            size = combined.size();
            carry.clear();
        }
        std::size_t valid = 0U;
        while (valid < size) {
            const auto lead = static_cast<unsigned char>(data[valid]);
            const auto width = utf8_text::sequence_length(lead);
            if (!width)
                throw TextFileError(
                    TextFileError::ENCODE_FAILED,
                    "updated text is not valid UTF-8"
                );
            for (std::size_t i = 1U; i < width && valid + i < size; ++i)
                if (!utf8_text::is_valid_sequence_byte(
                        lead,
                        i,
                        static_cast<unsigned char>(data[valid + i])
                    ))
                    throw TextFileError(
                        TextFileError::ENCODE_FAILED,
                        "updated text is not valid UTF-8"
                    );
            if (width > size - valid)
                break;
            valid += width;
        }
        carry.assign(data + valid, size - valid);
        encoder.feed(data, valid, [&](const char* bytes, std::size_t count) {
            sink(bytes, count);
        });
    }
};

FileWriteStream::FileWriteStream(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {
}
FileWriteStream::~FileWriteStream() {
}
void FileWriteStream::write(const char* data, std::size_t size) {
    try {
        impl_->write(data, size);
    } catch (const TextFileError& error) {
        throw FileFailure(
            FileRpcCode::WriteFailed,
            "unable to encode updated text for file `" + impl_->path
                + "`: " + exception_message(std::current_exception()),
            impl_->path
        )
            .with_fact("phase", "encode");
    }
}
FileWriteOutcome FileWriteStream::finish() {
    if (impl_->received != impl_->expected || !impl_->carry.empty())
        throw FileFailure(
            FileRpcCode::InvalidRequest,
            "file write input is truncated or ends in incomplete UTF-8",
            impl_->path
        );
    try {
        impl_->encoder.finish([&](const char* bytes, std::size_t size) {
            impl_->sink(bytes, size);
        });
    } catch (const TextFileError&) {
        throw FileFailure(
            FileRpcCode::WriteFailed,
            "unable to encode updated text for file `" + impl_->path
                + "`: " + exception_message(std::current_exception()),
            impl_->path
        )
            .with_fact("phase", "encode");
    }
    if (impl_->file.close() != 0)
        file_io_failed(FileRpcCode::WriteFailed, "fclose after write", impl_->path);
    FileWriteOutcome result;
    result.created = impl_->created;
    result.line_count = impl_->lines + (impl_->received && !impl_->last_newline ? 1U : 0U);
    return result;
}
std::unique_ptr<FileWriteStream> open_file_write(
    const PathResolutionContext& paths,
    const TextDecodeSettings& settings,
    const std::string& raw_path,
    std::uint64_t max_bytes,
    std::uint64_t content_bytes
) {
    if (!max_bytes)
        throw FileFailure(FileRpcCode::InvalidRequest, "write.max_bytes must be greater than zero");
    const PathAuthority authority(paths);
    const auto path = authority.resolve(raw_path, SANDBOX_WRITE);
    enforce_max_bytes(path, content_bytes, max_bytes, "file_bytes", "receive");
    path_utils::PathMetadata metadata;
    const bool exists = authority.stat(path, &metadata);
    DetectedTextEncoding encoding;
    if (exists) {
        if (!metadata.is_regular_file)
            throw FileFailure(FileRpcCode::NotFile, "file path `" + path + "` is not a file");
        enforce_max_bytes(path, metadata.size, max_bytes, "file_bytes", "prepare");
        // Old contents are needed only to determine a safe encoding. Keep the
        // read descriptor and detection scratch inside this scope so neither
        // survives opening/truncating the output on Windows or POSIX.
        ScopedFile old = authority.open_read(path);
        if (!old.valid())
            file_io_failed(FileRpcCode::ReadFailed, "open for read", path);
        encoding = probe_encoding(old.get(), settings, path, max_bytes);
    }
    auto file = authority.open_write(path, true);
    if (!file.valid())
        file_io_failed(FileRpcCode::WriteFailed, "open for write", path);
    auto impl = std::unique_ptr<FileWriteStream::Impl>(new FileWriteStream::Impl(
        std::move(file),
        path,
        std::move(encoding),
        content_bytes,
        max_bytes,
        !exists
    ));
    impl->sink(impl->encoding.bom.data(), impl->encoding.bom.size());
    return std::unique_ptr<FileWriteStream>(new FileWriteStream(std::move(impl)));
}

FileWriteOutcome write_file_text(
    const PathResolutionContext& paths,
    const TextDecodeSettings& settings,
    const FileWriteRequestSpec& request
) {
    auto output =
        open_file_write(paths, settings, request.path, request.max_bytes, request.content.size());
    for (std::size_t at = 0U; at < request.content.size();) {
        const auto count = std::min<std::size_t>(32U * 1024U, request.content.size() - at);
        output->write(request.content.data() + at, count);
        at += count;
    }
    return output->finish();
}

FileEditOutcome edit_file_text(
    const PathResolutionContext& paths,
    const TextDecodeSettings& settings,
    const FileEditRequestSpec& request
) {
    if (request.max_bytes == 0U) {
        throw FileFailure(FileRpcCode::InvalidRequest, "edit.max_bytes must be greater than zero");
    }
    if (request.old_string.empty()) {
        throw FileFailure(FileRpcCode::InvalidRequest, "edit.old_string must not be empty");
    }

    const PathAuthority authority(paths);
    const std::string path = authority.resolve(request.path, SANDBOX_WRITE);
    require_regular_file(path, request.max_bytes);

    auto file = decode_text(read_file_bytes(authority, path, request.max_bytes), settings, path);
    const std::size_t matches = count_occurrences(file.text(), request.old_string);
    if (matches == 0U) {
        throw FileFailure(
            FileRpcCode::OldStringNotFound,
            "old_string was not found in `" + path + "`"
        );
    }
    if (matches > 1U && !request.replace_all) {
        std::ostringstream out;
        out << "old_string matched " << matches << " times in `" << path
            << "`; set replace_all to replace every match";
        throw FileFailure(FileRpcCode::OldStringAmbiguous, out.str());
    }

    const auto encoding = file.encoding();
    try {
        validate_new_text(encoding, request.new_string.data(), request.new_string.size());
    } catch (const TextFileError& error) {
        throw FileFailure(
            FileRpcCode::WriteFailed,
            "unable to encode updated text for file `" + path
                + "`: " + exception_message(std::current_exception())
        );
    }
    auto original = file.take_text();
    std::uint64_t line_count = 0U;
    bool tail_has_content = false;
    write_encoded_pieces(
        authority,
        path,
        encoding,
        false,
        [&](const std::function<void(const char*, std::size_t)>& emit) {
            const auto piece = [&](const char* data, std::size_t size) {
                for (std::size_t i = 0U; i < size; ++i) {
                    if (data[i] == '\n') {
                        ++line_count;
                        tail_has_content = false;
                    } else
                        tail_has_content = true;
                }
                emit(data, size);
            };
            std::size_t at = 0U;
            for (std::size_t match = 0U; match < (request.replace_all ? matches : 1U); ++match) {
                const auto position =
                    original.find(request.old_string.data(), at, request.old_string.size());
                piece(original.data() + at, position - at);
                piece(request.new_string.data(), request.new_string.size());
                at = position + request.old_string.size();
            }
            piece(original.data() + at, original.size() - at);
        }
    );
    line_count += tail_has_content ? 1U : 0U;

    REMOTE_EXEC_CPP_LOG(
        LOG_INFO,
        "server",
        LogMessageBuilder("file/edit")
            .field("path", path)
            .field("replacements", static_cast<unsigned long>(matches))
            .field("line_count", line_count)
            .str()
    );

    FileEditOutcome outcome;
    outcome.replacements = static_cast<std::uint64_t>(matches);
    outcome.line_count = line_count;
    return outcome;
}
