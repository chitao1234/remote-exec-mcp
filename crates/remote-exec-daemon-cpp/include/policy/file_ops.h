#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "core/text_file.h"

struct FileReadRequestSpec;
struct FileWriteRequestSpec;
struct FileEditRequestSpec;
struct PathResolutionContext;

struct FileReadOutcome {
    std::string output;
    std::uint64_t lines_returned;
    std::uint64_t total_lines;
    bool has_total_lines;
    bool eof;
};

struct FileWriteOutcome {
    bool created;
    std::uint64_t line_count;
};

struct FileEditOutcome {
    std::uint64_t replacements;
    std::uint64_t line_count;
};

// The encoding autodetect switch is read from the daemon config exactly where
// the patch engine reads it, so one setting governs every text tool.
struct TextDecodeSettings {
    TextDecodeSettings() : allow_encoding_autodetect(false) {}

    bool allow_encoding_autodetect;
};

DetectedTextEncoding request_text_encoding(const std::string& label);

struct FileReadSummary {
    std::uint64_t lines_returned = 0U;
    bool has_total_lines = false;
    std::uint64_t total_lines = 0U;
    bool eof = false;
};

// Owns the file, incremental decoder and selected range. A completed chunk is
// moved to the caller; no complete formatted page is retained by this source.
class FileReadStream {
public:
    ~FileReadStream();
    bool next(std::string* chunk);
    const FileReadSummary& completion() const;

private:
    struct Impl;
    explicit FileReadStream(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
    friend std::unique_ptr<FileReadStream> open_file_read(
        const PathResolutionContext&,
        const TextDecodeSettings&,
        const FileReadRequestSpec&
    );
};

std::unique_ptr<FileReadStream> open_file_read(
    const PathResolutionContext& paths,
    const TextDecodeSettings& settings,
    const FileReadRequestSpec& request
);

class FileWriteStream {
public:
    ~FileWriteStream();
    void write(const char* data, std::size_t size);
    FileWriteOutcome finish();

private:
    struct Impl;
    explicit FileWriteStream(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
    friend std::unique_ptr<FileWriteStream> open_file_write(
        const PathResolutionContext&,
        const TextDecodeSettings&,
        const std::string&,
        std::uint64_t,
        std::uint64_t,
        const std::string&
    );
};

std::unique_ptr<FileWriteStream> open_file_write(
    const PathResolutionContext& paths,
    const TextDecodeSettings& settings,
    const std::string& path,
    std::uint64_t max_bytes,
    std::uint64_t content_bytes,
    const std::string& encoding = std::string()
);

FileReadOutcome read_file_text(
    const PathResolutionContext& paths,
    const TextDecodeSettings& settings,
    const FileReadRequestSpec& request
);

FileWriteOutcome write_file_text(
    const PathResolutionContext& paths,
    const TextDecodeSettings& settings,
    const FileWriteRequestSpec& request
);

FileEditOutcome edit_file_text(
    const PathResolutionContext& paths,
    const TextDecodeSettings& settings,
    const FileEditRequestSpec& request
);
