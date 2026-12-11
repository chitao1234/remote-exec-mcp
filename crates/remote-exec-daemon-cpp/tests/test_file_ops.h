#pragma once

#include <algorithm>

#include "policy/file_ops.h"
#include "rpc/file_request_utils.h"

struct FileReadOutcome {
    std::string output;
    std::uint64_t lines_returned;
    std::uint64_t total_lines;
    bool has_total_lines;
    bool eof;
};

struct FileWriteRequestSpec {
    std::string path;
    std::string content;
    std::uint64_t max_bytes;
    std::string encoding;
};

inline FileReadOutcome read_file_text(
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

inline FileWriteOutcome write_file_text(
    const PathResolutionContext& paths,
    const TextDecodeSettings& settings,
    const FileWriteRequestSpec& request
) {
    auto output = open_file_write(
        paths,
        settings,
        request.path,
        request.max_bytes,
        request.content.size(),
        request.encoding
    );
    for (std::size_t at = 0U; at < request.content.size();) {
        const auto count = std::min<std::size_t>(32U * 1024U, request.content.size() - at);
        output->write(request.content.data() + at, count);
        at += count;
    }
    return output->finish();
}
