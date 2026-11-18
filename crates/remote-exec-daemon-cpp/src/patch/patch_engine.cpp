#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>

#include "platform/win32_error.h"
#endif

#include "core/stdio_retry.h"
#include "core/text_file.h"
#include "patch/patch_engine.h"
#include "platform/path_utils.h"
#include "platform/scoped_file.h"
#include "policy/filesystem_sandbox.h"
#include "policy/path_authority.h"
#include "policy/path_policy.h"

namespace {

enum class PatchKind {
    Add,
    Delete,
    Update,
};

struct UpdateChunk {
    bool has_change_context;
    std::string change_context;
    std::vector<std::string> old_lines;
    std::vector<std::string> new_lines;
    bool is_end_of_file;
};

struct PatchAction {
    PatchKind kind;
    std::string path;
    std::string move_to;
    std::vector<std::string> lines;
    std::vector<UpdateChunk> chunks;
};

struct ParsedPatch {
    std::vector<PatchAction> actions;
    std::string environment_id;
};

struct PlannedFile {
    std::string text;
    // Set when the file was decoded with a detected encoding, so a later write
    // re-encodes into it. Unset means the text is byte-identical to UTF-8.
    bool has_encoding = false;
    TextFile encoding_source;
};

struct PlannedPathState {
    bool deleted = false;
    PlannedFile file;
};

struct PlannedPathEntry {
    std::string path;
    PlannedPathState state;
};

struct PlannedAction {
    PatchKind kind = PatchKind::Add;
    std::string source_path;
    std::string destination_path;
    std::string summary_path;
    std::string content;
    bool remove_source = false;
    // Set when the written content must be re-encoded into the target file's
    // detected encoding.
    bool has_encoding = false;
    TextFile encoding_source;
};

struct PathOverlay {
    std::vector<PlannedPathEntry> files;
    std::vector<std::string> directories;
};

enum class LineEndingKind {
    Lf,
    Crlf,
};

enum class NormalizedPathKind {
    Relative,
    Absolute,
};

struct NormalizedPathPrefix {
    std::string value;
    std::size_t start;
};

std::string action_description(const PatchAction& action) {
    if (action.kind == PatchKind::Add) {
        return "add `" + action.path + "`";
    }
    if (action.kind == PatchKind::Delete) {
        return "delete `" + action.path + "`";
    }
    if (!action.move_to.empty()) {
        return "move `" + action.path + "` to `" + action.move_to + "`";
    }
    return "update `" + action.path + "`";
}

std::string action_description(const PlannedAction& action) {
    if (action.kind == PatchKind::Add) {
        return "add `" + action.summary_path + "`";
    }
    if (action.kind == PatchKind::Delete) {
        return "delete `" + action.summary_path + "`";
    }
    if (action.remove_source) {
        return "move `" + action.source_path + "` to `" + action.destination_path + "`";
    }
    return "update `" + action.summary_path + "`";
}

template <typename Action>
std::string action_failure_message(const Action& action, const std::string& error_what) {
    return "failed to " + action_description(action) + ": " + error_what;
}

NormalizedPathPrefix normalized_path_prefix(const std::string& raw, NormalizedPathKind kind) {
    NormalizedPathPrefix prefix;
    prefix.start = 0;

    if (kind == NormalizedPathKind::Relative) {
        return prefix;
    }

    path_utils::AbsolutePathPrefix parsed_prefix;
    if (!path_utils::parse_absolute_path_prefix(host_path_policy().style, raw, &parsed_prefix)) {
        throw std::runtime_error("absolute patch path is not supported");
    }
    prefix.value = parsed_prefix.value;
    prefix.start = parsed_prefix.start;
    return prefix;
}

void push_normalized_segment(
    std::vector<std::string>* parts,
    const std::string& segment,
    NormalizedPathKind kind
) {
    if (segment.empty() || segment == ".") {
        return;
    }
    if (segment == "..") {
        if (parts->empty()) {
            if (kind == NormalizedPathKind::Relative) {
                throw std::runtime_error("path traversal is not supported");
            }
        } else {
            parts->pop_back();
        }
        return;
    }
    parts->push_back(segment);
}

std::string build_normalized_path(
    const std::vector<std::string>& parts,
    const std::string& prefix
) {
    std::ostringstream out;
    out << prefix;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i != 0
            || (!prefix.empty() && prefix[prefix.size() - 1] != path_utils::native_separator())) {
            out << path_utils::native_separator();
        }
        out << parts[i];
    }
    return out.str();
}

std::string normalize_path_segments(const std::string& raw, NormalizedPathKind kind) {
    if (raw.empty()) {
        throw std::runtime_error("patch path is empty");
    }

    const NormalizedPathPrefix prefix = normalized_path_prefix(raw, kind);

    std::vector<std::string> parts;
    std::string current;
    for (std::size_t i = prefix.start; i < raw.size(); ++i) {
        const char ch = raw[i];
        if (ch == '/' || ch == '\\') {
            push_normalized_segment(&parts, current, kind);
            current.clear();
        } else {
            current.push_back(ch);
        }
    }
    push_normalized_segment(&parts, current, kind);

    if (parts.empty()) {
        throw std::runtime_error("patch path is empty");
    }

    return build_normalized_path(parts, prefix.value);
}

std::string normalize_relative_path(const std::string& raw) {
    return normalize_path_segments(raw, NormalizedPathKind::Relative);
}

std::string normalize_absolute_path(const std::string& raw) {
    return normalize_path_segments(raw, NormalizedPathKind::Absolute);
}

std::string normalize_patch_path(const std::string& raw, const std::string& windows_posix_root) {
    const PathPolicy policy = host_path_policy();
    std::string resolved;
    const bool absolute =
        resolve_absolute_input_path_for_policy(policy, raw, windows_posix_root, &resolved);
    const std::string normalized = absolute ? resolved : normalize_for_system(policy, raw);
    if (absolute || is_absolute_for_policy(policy, normalized)) {
        return normalize_absolute_path(normalized);
    }
    if (raw.size() >= 2 && raw[1] == ':') {
        throw std::runtime_error("drive-relative patch paths are not supported");
    }
    return normalize_relative_path(normalized);
}

bool file_exists(const PathAuthority& authority, const std::string& path) {
    path_utils::PathMetadata metadata;
    return authority.stat(path, &metadata);
}

bool paths_equal(const std::string& left, const std::string& right) {
    return syntax_eq_for_policy(host_path_policy(), left, right);
}

std::string system_error_detail() {
#ifdef _WIN32
    const unsigned long error = GetLastError();
    return error_message_from_code("file operation", error);
#else
    const int error = errno;
    std::ostringstream out;
    out << std::strerror(error) << " (errno " << error << ")";
    return out.str();
#endif
}

void enforce_patch_file_size(const std::string& path, std::uint64_t length) {
    if (length > PATCH_MAX_FILE_BYTES) {
        throw PatchLimitError("patch file `" + path + "` exceeds the 16 MiB per-file limit");
    }
}

std::string read_text_file(const PathAuthority& authority, const std::string& path) {
    path_utils::PathMetadata metadata;
    if (authority.stat(path, &metadata)) {
        enforce_patch_file_size(path, metadata.size);
    }
    ScopedFile input = authority.open_read(path);
    if (!input.valid()) {
        throw std::runtime_error("unable to read " + path + ": " + system_error_detail());
    }
    std::string text;
    char buffer[8192];
    while (true) {
        const std::size_t remaining = PATCH_MAX_FILE_BYTES - text.size();
        const std::size_t wanted = std::min<std::size_t>(sizeof(buffer), remaining + 1U);
        const std::size_t received = stdio_retry::fread_some(input.get(), buffer, wanted);
        if (received > 0U) {
            enforce_patch_file_size(path, text.size() + received);
            text.append(buffer, received);
        }
        if (received < wanted) {
            if (std::ferror(input.get()) != 0) {
                throw std::runtime_error("unable to read " + path + ": " + system_error_detail());
            }
            break;
        }
    }
    return text;
}

void write_text_file(
    const PathAuthority& authority,
    const std::string& path,
    const std::string& content
) {
    // Check the actual encoded bytes before opening a writable handle: opening
    // an existing destination may truncate it.
    enforce_patch_file_size(path, content.size());
    ScopedFile output = authority.open_write(path, true);
    if (!output.valid()) {
        throw std::runtime_error("unable to write " + path + ": " + system_error_detail());
    }
    if (!content.empty()
        && !stdio_retry::fwrite_all(output.get(), content.data(), content.size())) {
        throw std::runtime_error("unable to write " + path + ": " + system_error_detail());
    }
    if (output.close() != 0) {
        throw std::runtime_error("unable to write " + path + ": " + system_error_detail());
    }
}

void remove_file_required(const PathAuthority& authority, const std::string& path) {
    if (!authority.remove(path)) {
        throw std::runtime_error("unable to remove " + path + ": " + system_error_detail());
    }
}

std::vector<std::string> split_lines(const std::string& text, bool* trailing_newline) {
    *trailing_newline = !text.empty() && text[text.size() - 1] == '\n';
    std::vector<std::string> lines;
    std::string current;

    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch == '\n') {
            if (!current.empty() && current[current.size() - 1] == '\r') {
                current.erase(current.size() - 1);
            }
            lines.push_back(current);
            current.clear();
        } else {
            current.push_back(ch);
        }
    }

    if (!current.empty()) {
        if (!current.empty() && current[current.size() - 1] == '\r') {
            current.erase(current.size() - 1);
        }
        lines.push_back(current);
    }

    return lines;
}

LineEndingKind detect_line_ending(const std::string& text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '\n') {
            continue;
        }
        if (i > 0 && text[i - 1] == '\r') {
            return LineEndingKind::Crlf;
        }
        return LineEndingKind::Lf;
    }
    return LineEndingKind::Lf;
}

const char* line_ending_text(LineEndingKind line_ending) {
    return line_ending == LineEndingKind::Crlf ? "\r\n" : "\n";
}

std::string join_lines(
    const std::vector<std::string>& lines,
    bool trailing_newline,
    LineEndingKind line_ending
) {
    std::ostringstream out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i != 0) {
            out << line_ending_text(line_ending);
        }
        out << lines[i];
    }
    if (trailing_newline && !lines.empty()) {
        out << line_ending_text(line_ending);
    }
    return out.str();
}

static bool starts_with(const std::string& line, const char* prefix) {
    return line.rfind(prefix, 0) == 0;
}

static bool decode_utf8_code_point(
    const std::string& value,
    std::size_t offset,
    std::uint32_t* code_point,
    std::size_t* width
) {
    const unsigned char first = static_cast<unsigned char>(value[offset]);
    if (first < 0x80U) {
        *code_point = first;
        *width = 1;
        return true;
    }

    std::size_t expected_width = 0;
    std::uint32_t decoded = 0;
    if (first >= 0xC2U && first <= 0xDFU) {
        expected_width = 2;
        decoded = first & 0x1FU;
    } else if (first >= 0xE0U && first <= 0xEFU) {
        expected_width = 3;
        decoded = first & 0x0FU;
    } else if (first >= 0xF0U && first <= 0xF4U) {
        expected_width = 4;
        decoded = first & 0x07U;
    } else {
        return false;
    }
    if (offset + expected_width > value.size()) {
        return false;
    }

    for (std::size_t index = 1; index < expected_width; ++index) {
        const unsigned char next = static_cast<unsigned char>(value[offset + index]);
        if ((next & 0xC0U) != 0x80U) {
            return false;
        }
        decoded = (decoded << 6U) | (next & 0x3FU);
    }

    if ((expected_width == 3 && decoded < 0x800U) || (expected_width == 4 && decoded < 0x10000U)
        || (decoded >= 0xD800U && decoded <= 0xDFFFU)) {
        return false;
    }

    *code_point = decoded;
    *width = expected_width;
    return true;
}

static bool is_unicode_whitespace(std::uint32_t code_point) {
    return (code_point >= 0x09U && code_point <= 0x0DU) || code_point == 0x20U
           || code_point == 0x85U || code_point == 0xA0U || code_point == 0x1680U
           || (code_point >= 0x2000U && code_point <= 0x200AU) || code_point == 0x2028U
           || code_point == 0x2029U || code_point == 0x202FU || code_point == 0x205FU
           || code_point == 0x3000U;
}

static std::string trim_patch_whitespace(const std::string& value) {
    std::size_t offset = 0;
    while (offset < value.size()) {
        std::uint32_t code_point = 0;
        std::size_t width = 0;
        if (!decode_utf8_code_point(value, offset, &code_point, &width)
            || !is_unicode_whitespace(code_point)) {
            break;
        }
        offset += width;
    }

    const std::size_t start = offset;
    std::size_t end = start;
    while (offset < value.size()) {
        std::uint32_t code_point = 0;
        std::size_t width = 0;
        if (!decode_utf8_code_point(value, offset, &code_point, &width)) {
            width = 1;
            code_point = 0;
        }
        offset += width;
        if (!is_unicode_whitespace(code_point)) {
            end = offset;
        }
    }
    return value.substr(start, end - start);
}

static bool is_structural_line(const std::string& line) {
    return starts_with(trim_patch_whitespace(line), "*** ");
}

static bool is_update_data_line(const std::string& line) {
    return line.empty() || line[0] == ' ' || line[0] == '+' || line[0] == '-';
}

std::vector<std::string> split_patch_lines(const std::string& patch_text) {
    std::istringstream input(patch_text);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line[line.size() - 1] == '\r') {
            line.erase(line.size() - 1);
        }
        lines.push_back(line);
    }
    return lines;
}

static void parse_update_chunk_line(const std::string& line, UpdateChunk* chunk) {
    if (line.empty()) {
        chunk->old_lines.push_back(std::string());
        chunk->new_lines.push_back(std::string());
        return;
    }
    const std::string value = line.substr(1);
    if (line[0] == ' ') {
        chunk->old_lines.push_back(value);
        chunk->new_lines.push_back(value);
        return;
    }
    if (line[0] == '-') {
        chunk->old_lines.push_back(value);
        return;
    }
    if (line[0] == '+') {
        chunk->new_lines.push_back(value);
        return;
    }
    throw std::runtime_error("invalid update hunk line");
}

ParsedPatch parse_patch(const std::string& patch_text, const std::string& windows_posix_root) {
    const std::vector<std::string> lines = split_patch_lines(patch_text);
    if (lines.empty() || trim_patch_whitespace(lines.front()) != "*** Begin Patch") {
        throw std::runtime_error("invalid patch header");
    }
    if (lines.size() < 2 || trim_patch_whitespace(lines.back()) != "*** End Patch") {
        throw std::runtime_error("invalid patch footer");
    }

    std::vector<PatchAction> actions;
    std::size_t index = 1;
    std::string environment_id;
    const std::string environment_marker = "*** Environment ID:";
    if (index + 1 < lines.size()) {
        const std::string line = trim_patch_whitespace(lines[index]);
        if (starts_with(line, environment_marker.c_str())) {
            environment_id = trim_patch_whitespace(line.substr(environment_marker.size()));
            if (environment_id.empty()) {
                throw std::runtime_error("patch environment ID cannot be empty");
            }
            ++index;
        }
    }
    while (index + 1 < lines.size()) {
        const std::string line = trim_patch_whitespace(lines[index]);
        if (starts_with(line, "*** Add File: ")) {
            PatchAction action;
            action.kind = PatchKind::Add;
            action.path = normalize_patch_path(line.substr(14), windows_posix_root);
            ++index;
            while (index + 1 < lines.size() && !is_structural_line(lines[index])) {
                if (lines[index].empty() || lines[index][0] != '+') {
                    throw std::runtime_error("add file lines must start with +");
                }
                action.lines.push_back(lines[index].substr(1));
                ++index;
            }
            actions.push_back(action);
            continue;
        }

        if (starts_with(line, "*** Delete File: ")) {
            PatchAction action;
            action.kind = PatchKind::Delete;
            action.path = normalize_patch_path(line.substr(17), windows_posix_root);
            actions.push_back(action);
            ++index;
            continue;
        }

        if (starts_with(line, "*** Update File: ")) {
            PatchAction action;
            action.kind = PatchKind::Update;
            action.path = normalize_patch_path(line.substr(17), windows_posix_root);
            ++index;

            if (index + 1 < lines.size()
                && starts_with(trim_patch_whitespace(lines[index]), "*** Move to: ")) {
                action.move_to = normalize_patch_path(
                    trim_patch_whitespace(lines[index]).substr(13),
                    windows_posix_root
                );
                ++index;
            }

            while (index + 1 < lines.size() && !is_structural_line(lines[index])) {
                UpdateChunk chunk;
                chunk.has_change_context = false;
                chunk.is_end_of_file = false;

                const std::string control_line = trim_patch_whitespace(lines[index]);
                if (starts_with(control_line, "@@")) {
                    if (control_line == "@@") {
                        chunk.has_change_context = false;
                    } else if (starts_with(control_line, "@@ ")) {
                        chunk.has_change_context = true;
                        chunk.change_context = control_line.substr(3);
                    } else {
                        throw std::runtime_error("invalid update hunk header");
                    }
                    ++index;
                } else if (!action.chunks.empty()) {
                    throw std::runtime_error("invalid update hunk header");
                }

                while (index + 1 < lines.size() && is_update_data_line(lines[index])) {
                    parse_update_chunk_line(lines[index], &chunk);
                    ++index;
                }
                if (index + 1 < lines.size()
                    && trim_patch_whitespace(lines[index]) == "*** End of File") {
                    chunk.is_end_of_file = true;
                    ++index;
                    while (index + 1 < lines.size()
                           && trim_patch_whitespace(lines[index]).empty()) {
                        ++index;
                    }
                }
                if (chunk.old_lines.empty() && chunk.new_lines.empty()) {
                    throw std::runtime_error("update hunk with no changes");
                }
                action.chunks.push_back(chunk);
            }

            if (action.chunks.empty()) {
                throw std::runtime_error("update file hunk is empty");
            }
            actions.push_back(action);
            continue;
        }

        throw std::runtime_error("unsupported patch line");
    }

    return ParsedPatch{actions, environment_id};
}

static std::size_t find_sequence(
    const std::vector<std::string>& lines,
    const std::vector<std::string>& needle,
    std::size_t start,
    bool require_eof
) {
    if (needle.empty()) {
        return std::min(start, lines.size());
    }
    if (needle.size() > lines.size()) {
        return std::string::npos;
    }
    const std::size_t max_start = lines.size() - needle.size();
    for (std::size_t i = std::min(start, lines.size()); i <= max_start; ++i) {
        bool matches = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (lines[i + j] != needle[j]) {
                matches = false;
                break;
            }
        }
        if (!matches) {
            continue;
        }
        if (require_eof && i + needle.size() != lines.size()) {
            continue;
        }
        return i;
    }
    return std::string::npos;
}

static std::size_t find_context_anchor(
    const std::vector<std::string>& lines,
    const std::string& context,
    std::size_t start,
    bool require_eof
) {
    const std::vector<std::string> needle(1, context);
    return find_sequence(lines, needle, start, require_eof);
}

static void apply_update_chunk(
    std::vector<std::string>* lines,
    std::size_t* cursor,
    const UpdateChunk& chunk
) {
    std::size_t search_start = std::min(*cursor, lines->size());
    if (chunk.has_change_context) {
        search_start = find_context_anchor(*lines, chunk.change_context, *cursor, false);
        if (search_start == std::string::npos) {
            throw std::runtime_error("patch context not found");
        }
    }

    if (!chunk.old_lines.empty()) {
        const std::size_t start =
            find_sequence(*lines, chunk.old_lines, search_start, chunk.is_end_of_file);
        if (start == std::string::npos) {
            throw std::runtime_error("patch removal not found");
        }
        lines->erase(lines->begin() + start, lines->begin() + start + chunk.old_lines.size());
        lines->insert(lines->begin() + start, chunk.new_lines.begin(), chunk.new_lines.end());
        *cursor = start + chunk.new_lines.size();
        return;
    }

    if (chunk.has_change_context) {
        const std::size_t anchor = search_start;
        const std::size_t insert_at = chunk.is_end_of_file ? lines->size() : anchor;
        lines->insert(lines->begin() + insert_at, chunk.new_lines.begin(), chunk.new_lines.end());
        *cursor = insert_at + chunk.new_lines.size() + (chunk.is_end_of_file ? 0 : 1);
        return;
    }

    const std::size_t insert_at = lines->size();
    lines->insert(lines->begin() + insert_at, chunk.new_lines.begin(), chunk.new_lines.end());
    *cursor = insert_at + chunk.new_lines.size();
}

static std::string apply_update_chunks(
    const std::string& old_text,
    const std::vector<UpdateChunk>& chunks
) {
    bool had_trailing_newline = false;
    const LineEndingKind line_ending = detect_line_ending(old_text);
    std::vector<std::string> lines = split_lines(old_text, &had_trailing_newline);
    std::size_t cursor = 0;

    for (std::size_t i = 0; i < chunks.size(); ++i) {
        apply_update_chunk(&lines, &cursor, chunks[i]);
    }

    return join_lines(lines, had_trailing_newline || !lines.empty(), line_ending);
}

std::string render_added_content(const std::vector<std::string>& lines) {
    return join_lines(lines, !lines.empty(), LineEndingKind::Lf);
}

PlannedPathState planned_file_state(const std::string& text) {
    PlannedPathState state;
    state.deleted = false;
    state.file.text = text;
    state.file.has_encoding = false;
    return state;
}

PlannedFile planned_file_from_text_file(const TextFile& file) {
    PlannedFile planned;
    planned.text = file.text();
    planned.has_encoding = true;
    planned.encoding_source = file;
    return planned;
}

PlannedPathState planned_file_state_from(const TextFile& file) {
    PlannedPathState state;
    state.deleted = false;
    state.file.text = file.text();
    state.file.has_encoding = true;
    state.file.encoding_source = file;
    return state;
}

PlannedPathState planned_deleted_state() {
    PlannedPathState state;
    state.deleted = true;
    return state;
}

PlannedPathEntry* find_overlay_entry(PathOverlay* overlay, const std::string& path) {
    for (std::size_t i = 0; i < overlay->files.size(); ++i) {
        if (paths_equal(overlay->files[i].path, path)) {
            return &overlay->files[i];
        }
    }
    return nullptr;
}

const PlannedPathEntry* find_overlay_entry(const PathOverlay& overlay, const std::string& path) {
    for (std::size_t i = 0; i < overlay.files.size(); ++i) {
        if (paths_equal(overlay.files[i].path, path)) {
            return &overlay.files[i];
        }
    }
    return nullptr;
}

void set_overlay_state(
    PathOverlay* overlay,
    const std::string& path,
    const PlannedPathState& state
) {
    PlannedPathEntry* existing = find_overlay_entry(overlay, path);
    if (existing != nullptr) {
        existing->state = state;
        return;
    }

    PlannedPathEntry entry;
    entry.path = path;
    entry.state = state;
    overlay->files.push_back(entry);
}

bool overlay_contains_directory(const PathOverlay& overlay, const std::string& path) {
    for (std::size_t i = 0; i < overlay.directories.size(); ++i) {
        if (paths_equal(overlay.directories[i], path)) {
            return true;
        }
    }
    return false;
}

void mark_overlay_directory(PathOverlay* overlay, const std::string& path) {
    if (path.empty() || overlay_contains_directory(*overlay, path)) {
        return;
    }
    overlay->directories.push_back(path);
}

void mark_overlay_parent_directories(PathOverlay* overlay, const std::string& path) {
    std::string parent = path_utils::parent_directory(path);
    while (!parent.empty()) {
        mark_overlay_directory(overlay, parent);
        parent = path_utils::parent_directory(parent);
    }
}

void require_metadata_or_missing(
    const PathAuthority& authority,
    const std::string& path,
    path_utils::PathMetadata* metadata,
    bool* exists
) {
    errno = 0;
    if (authority.stat(path, metadata)) {
        *exists = true;
        return;
    }
    if (errno == ENOENT) {
        *exists = false;
        return;
    }
    throw std::runtime_error("unable to stat " + path);
}

void ensure_parent_directories_can_exist(
    const PathAuthority& authority,
    const std::string& path,
    const PathOverlay& overlay
) {
    std::string parent = path_utils::parent_directory(path);
    while (!parent.empty()) {
        const PlannedPathEntry* planned = find_overlay_entry(overlay, parent);
        if (planned != nullptr) {
            if (!planned->state.deleted) {
                throw std::runtime_error("parent path is not a directory: " + parent);
            }
            parent = path_utils::parent_directory(parent);
            continue;
        }
        if (overlay_contains_directory(overlay, parent)) {
            parent = path_utils::parent_directory(parent);
            continue;
        }

        path_utils::PathMetadata metadata;
        bool exists = false;
        require_metadata_or_missing(authority, parent, &metadata, &exists);
        if (exists && !metadata.is_directory) {
            throw std::runtime_error("parent path is not a directory: " + parent);
        }
        parent = path_utils::parent_directory(parent);
    }
}

void ensure_writable_file_target(
    const PathAuthority& authority,
    const std::string& path,
    const PathOverlay& overlay
) {
    if (overlay_contains_directory(overlay, path)) {
        throw std::runtime_error("patch target is not a file: " + path);
    }
    ensure_parent_directories_can_exist(authority, path, overlay);

    const PlannedPathEntry* planned = find_overlay_entry(overlay, path);
    if (planned != nullptr) {
        return;
    }

    path_utils::PathMetadata metadata;
    bool exists = false;
    require_metadata_or_missing(authority, path, &metadata, &exists);
    if (exists && !metadata.is_regular_file) {
        throw std::runtime_error("patch target is not a file: " + path);
    }
}

PlannedFile require_planned_file(
    const PathAuthority& authority,
    const std::string& path,
    const PathOverlay& overlay,
    const PatchApplyOptions& options
) {
    if (overlay_contains_directory(overlay, path)) {
        throw std::runtime_error("patch target is not a file: " + path);
    }

    const PlannedPathEntry* planned = find_overlay_entry(overlay, path);
    if (planned != nullptr) {
        if (planned->state.deleted) {
            throw std::runtime_error("unable to read " + path);
        }
        return planned->state.file;
    }

    path_utils::PathMetadata metadata;
    bool exists = false;
    require_metadata_or_missing(authority, path, &metadata, &exists);
    if (!exists || !metadata.is_regular_file) {
        throw std::runtime_error("unable to read " + path);
    }

    PlannedFile file;
    file.has_encoding = false;
    if (options.allow_encoding_autodetect) {
        try {
            const TextFile decoded = TextFile::from_bytes(read_text_file(authority, path), true);
            return planned_file_from_text_file(decoded);
        } catch (const TextFileError& error) {
            throw std::runtime_error("unable to read " + path + ": " + error.what());
        }
    }
    file.text = read_text_file(authority, path);
    return file;
}

void require_deletable_file_target(
    const PathAuthority& authority,
    const std::string& path,
    const PathOverlay& overlay
) {
    if (overlay_contains_directory(overlay, path)) {
        throw std::runtime_error("patch target is not a file: " + path);
    }

    const PlannedPathEntry* planned = find_overlay_entry(overlay, path);
    if (planned != nullptr) {
        if (planned->state.deleted) {
            throw std::runtime_error("unable to read " + path);
        }
        return;
    }

    path_utils::PathMetadata metadata;
    bool exists = false;
    require_metadata_or_missing(authority, path, &metadata, &exists);
    if (!exists || !metadata.is_regular_file) {
        throw std::runtime_error("unable to read " + path);
    }
}

PlannedAction plan_add_action(
    const std::string& root,
    const PatchAction& action,
    const PathAuthority& authority,
    const PatchApplyOptions& options,
    PathOverlay* overlay,
    std::map<std::string, std::string>* auth_cache
) {
    const std::string source_path =
        authority.resolve_cached_from(root, action.path, SANDBOX_WRITE, auth_cache);
    ensure_writable_file_target(authority, source_path, *overlay);

    const std::string content = render_added_content(action.lines);
    mark_overlay_parent_directories(overlay, source_path);

    PlannedAction planned;
    planned.kind = PatchKind::Add;
    planned.source_path = source_path;
    planned.destination_path = source_path;
    planned.summary_path = action.path;
    planned.content = content;
    planned.remove_source = false;
    planned.has_encoding = false;

    // Overwriting an existing file keeps that file's detected encoding.
    if (options.allow_encoding_autodetect) {
        const PlannedPathEntry* planned_entry = find_overlay_entry(*overlay, source_path);
        const bool exists = planned_entry != nullptr ? !planned_entry->state.deleted
                                                     : file_exists(authority, source_path);
        if (exists) {
            try {
                const TextFile existing =
                    TextFile::from_bytes(read_text_file(authority, source_path), true);
                planned.has_encoding = true;
                planned.encoding_source = existing;
                set_overlay_state(overlay, source_path, planned_file_state_from(existing));
                return planned;
            } catch (const TextFileError& error) {
                throw std::runtime_error("unable to read " + source_path + ": " + error.what());
            }
        }
    }

    set_overlay_state(overlay, source_path, planned_file_state(content));
    return planned;
}

PlannedAction plan_delete_action(
    const std::string& root,
    const PatchAction& action,
    const PathAuthority& authority,
    PathOverlay* overlay,
    std::map<std::string, std::string>* auth_cache
) {
    const std::string source_path =
        authority.resolve_cached_from(root, action.path, SANDBOX_WRITE, auth_cache);
    require_deletable_file_target(authority, source_path, *overlay);
    set_overlay_state(overlay, source_path, planned_deleted_state());

    PlannedAction planned;
    planned.kind = PatchKind::Delete;
    planned.source_path = source_path;
    planned.destination_path = source_path;
    planned.summary_path = action.path;
    planned.remove_source = false;
    return planned;
}

PlannedAction plan_update_action(
    const std::string& root,
    const PatchAction& action,
    const PathAuthority& authority,
    const PatchApplyOptions& options,
    PathOverlay* overlay,
    std::map<std::string, std::string>* auth_cache
) {
    const std::string source_path =
        authority.resolve_cached_from(root, action.path, SANDBOX_WRITE, auth_cache);
    const PlannedFile current = require_planned_file(authority, source_path, *overlay, options);
    const std::string destination_path =
        action.move_to.empty()
            ? source_path
            : authority.resolve_cached_from(root, action.move_to, SANDBOX_WRITE, auth_cache);
    const bool remove_source =
        !action.move_to.empty() && !paths_equal(source_path, destination_path);
    if (remove_source) {
        ensure_writable_file_target(authority, destination_path, *overlay);
    }

    const std::string content = apply_update_chunks(current.text, action.chunks);
    mark_overlay_parent_directories(overlay, destination_path);
    if (remove_source) {
        set_overlay_state(overlay, source_path, planned_deleted_state());
    }
    if (current.has_encoding) {
        set_overlay_state(
            overlay,
            destination_path,
            planned_file_state_from(current.encoding_source)
        );
    } else {
        set_overlay_state(overlay, destination_path, planned_file_state(content));
    }

    PlannedAction planned;
    planned.kind = PatchKind::Update;
    planned.source_path = source_path;
    planned.destination_path = destination_path;
    planned.summary_path = action.move_to.empty() ? action.path : action.move_to;
    planned.content = content;
    planned.remove_source = remove_source;
    planned.has_encoding = current.has_encoding;
    planned.encoding_source = current.encoding_source;
    return planned;
}

std::vector<PlannedAction> plan_patch_action(
    const std::string& root,
    const PatchAction& action,
    const PathAuthority& authority,
    const PatchApplyOptions& options,
    std::map<std::string, std::string>* auth_cache
) {
    PathOverlay overlay;
    std::vector<PlannedAction> planned;
    try {
        if (action.kind == PatchKind::Add) {
            planned.push_back(
                plan_add_action(root, action, authority, options, &overlay, auth_cache)
            );
        } else if (action.kind == PatchKind::Delete) {
            planned.push_back(plan_delete_action(root, action, authority, &overlay, auth_cache));
        } else {
            planned.push_back(
                plan_update_action(root, action, authority, options, &overlay, auth_cache)
            );
        }
    } catch (const PatchLimitError& error) {
        throw PatchLimitError(action_failure_message(action, error.what()));
    } catch (const SandboxError& error) {
        throw SandboxError(action_failure_message(action, error.what()));
    } catch (const std::exception& error) {
        throw std::runtime_error(action_failure_message(action, error.what()));
    }
    return planned;
}

void write_planned_content(
    const PathAuthority& authority,
    const PlannedAction& action,
    const std::string& path
) {
    if (!action.has_encoding) {
        write_text_file(authority, path, action.content);
        return;
    }
    try {
        write_text_file(authority, path, action.encoding_source.encode(action.content));
    } catch (const TextFileError& error) {
        throw std::runtime_error("unable to encode updated text for " + path + ": " + error.what());
    }
}

std::vector<std::string> execute_planned_actions(
    const PathAuthority& authority,
    const std::vector<PlannedAction>& actions
) {
    std::vector<std::string> summary;
    summary.reserve(actions.size());

    for (std::size_t i = 0; i < actions.size(); ++i) {
        const PlannedAction& action = actions[i];
        try {
            if (action.kind == PatchKind::Add) {
                write_planned_content(authority, action, action.source_path);
                summary.push_back("A " + action.summary_path);
                continue;
            }
            if (action.kind == PatchKind::Delete) {
                remove_file_required(authority, action.source_path);
                summary.push_back("D " + action.summary_path);
                continue;
            }

            write_planned_content(authority, action, action.destination_path);
            if (action.remove_source && file_exists(authority, action.source_path)) {
                remove_file_required(authority, action.source_path);
            }
            summary.push_back("M " + action.summary_path);
        } catch (const PatchLimitError& error) {
            const std::string message = action_failure_message(action, error.what());
            if (summary.empty()) {
                throw PatchLimitError(message);
            }
            throw PatchApplyPartialError(message, summary, true);
        } catch (const std::exception& error) {
            const std::string message = action_failure_message(action, error.what());
            if (summary.empty()) {
                throw std::runtime_error(message);
            }
            throw PatchApplyPartialError(message, summary);
        }
    }

    return summary;
}

} // namespace

PatchApplyResult apply_patch(
    const std::string& root,
    const std::string& patch_text,
    const PathAuthority* authority,
    const std::string& windows_posix_root
) {
    return apply_patch_with_options(
        root,
        patch_text,
        authority,
        windows_posix_root,
        PatchApplyOptions()
    );
}

PatchApplyResult apply_patch_with_options(
    const std::string& root,
    const std::string& patch_text,
    const PathAuthority* authority,
    const std::string& windows_posix_root,
    const PatchApplyOptions& options
) {
    if (patch_text.size() > PATCH_MAX_INPUT_BYTES) {
        throw PatchLimitError("patch input exceeds the 4 MiB limit");
    }
    // The CLI has no sandbox, so it uses the same authority with an allow-all
    // policy. The daemon passes its real authority.
    PathResolutionContext context(root, windows_posix_root, nullptr);
    const PathAuthority local_authority(context);
    const PathAuthority& resolved_authority = authority != nullptr ? *authority : local_authority;
    std::map<std::string, std::string> auth_cache;

    const ParsedPatch parsed = parse_patch(patch_text, windows_posix_root);
    std::vector<std::string> summary;
    summary.reserve(parsed.actions.size());

    for (std::size_t i = 0; i < parsed.actions.size(); ++i) {
        try {
            const std::vector<PlannedAction> planned = plan_patch_action(
                root,
                parsed.actions[i],
                resolved_authority,
                options,
                &auth_cache
            );
            const std::vector<std::string> updated =
                execute_planned_actions(resolved_authority, planned);
            summary.insert(summary.end(), updated.begin(), updated.end());
        } catch (const PatchLimitError& error) {
            if (summary.empty()) {
                throw;
            }
            throw PatchApplyPartialError(error.what(), summary, true);
        } catch (const PatchApplyPartialError& error) {
            summary
                .insert(summary.end(), error.updated_paths().begin(), error.updated_paths().end());
            throw PatchApplyPartialError(error.what(), summary, error.limit_exceeded());
        } catch (const std::exception& error) {
            if (summary.empty()) {
                throw;
            }
            throw PatchApplyPartialError(error.what(), summary);
        }
    }

    std::ostringstream out;
    out << "Success. Updated the following files:\n";
    for (std::size_t i = 0; i < summary.size(); ++i) {
        out << summary[i] << '\n';
    }
    return PatchApplyResult{out.str(), summary, parsed.environment_id};
}
