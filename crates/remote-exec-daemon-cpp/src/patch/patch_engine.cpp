#include <algorithm>
#ifdef REMOTE_EXEC_CPP_TESTING
#include <atomic>
#endif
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

#include "core/exception_message.h"
#include "core/stdio_retry.h"
#include "core/text_file.h"
#include "patch/patch_engine.h"
#include "platform/host_path.h"
#include "platform/path_utils.h"
#include "platform/platform.h"
#include "platform/scoped_file.h"
#include "policy/filesystem_sandbox.h"
#include "policy/path_authority.h"

using remote_exec::contract::PatchFailureReason;

namespace {

#ifdef REMOTE_EXEC_CPP_TESTING
struct AtomicMatchStats {
    std::atomic<std::size_t> rows{0U};
    std::atomic<std::size_t> comparisons{0U};
    std::atomic<std::size_t> hashed_rows{0U};
} match_stats;
std::atomic<bool> force_hash_collision{false};
#define PATCH_COUNT(field) (match_stats.field.fetch_add(1U, std::memory_order_relaxed))
#else
#define PATCH_COUNT(field) ((void)0)
#endif

enum class PatchKind : std::uint8_t {
    Add,
    Delete,
    Update,
};

// Ranges borrow the request or one owned source file throughout this action.
// No per-line strings or file-sized line-offset arrays are materialized.
enum class LineSelection : std::uint8_t { All, Old, New, Added };

struct LineView {
    LineView() = default;
    LineView(const char* bytes, std::size_t length, std::size_t start, std::size_t finish)
        : data(bytes), size(length), begin(start), after(finish) {}
    const char* data = nullptr;
    std::size_t size = 0U;
    std::size_t begin = 0U;
    std::size_t after = 0U;
    TextView view() const { return TextView(data, size); }
    bool equals(const LineView& other) const {
        PATCH_COUNT(comparisons);
        return size == other.size && (size == 0U || std::memcmp(data, other.data, size) == 0);
    }
};

class LineCursor {
public:
    LineCursor() = default;
    LineCursor(
        TextView source,
        std::size_t begin,
        std::size_t end,
        LineSelection selection = LineSelection::All
    )
        : source_(source), next_(begin), end_(end), selection_(selection) {}
    bool next(LineView* line) {
        while (next_ < end_) {
            const auto begin = next_;
            auto end = source_.find('\n', begin);
            if (end == std::string::npos || end >= end_)
                end = end_;
            next_ = end < end_ ? end + 1U : end;
            auto length = end - begin;
            if (length && source_[end - 1U] == '\r')
                --length;
            auto content = begin;
            if (selection_ == LineSelection::Added && (!length || source_[content] != '+'))
                continue;
            if (selection_ != LineSelection::All && length) {
                const auto prefix = source_[content];
                if (prefix != ' ' && prefix != (selection_ == LineSelection::Old ? '-' : '+'))
                    continue;
                ++content;
                --length;
            }
            *line = LineView{source_.data() + content, length, begin, next_};
            PATCH_COUNT(rows);
            return true;
        }
        return false;
    }

private:
    TextView source_;
    std::size_t next_ = 0U;
    std::size_t end_ = 0U;
    LineSelection selection_ = LineSelection::All;
};

struct LineRange {
    TextView source;
    std::size_t begin = 0U;
    std::size_t end = 0U;
    LineSelection selection = LineSelection::All;
    std::size_t count = 0U;
    std::size_t bytes = 0U;
    LineRange() = default;
    LineRange(
        TextView text,
        std::size_t start,
        std::size_t finish,
        LineSelection mode = LineSelection::All
    )
        : source(text), begin(start), end(finish), selection(mode) {
        auto scan = cursor();
        LineView line;
        while (scan.next(&line)) {
            ++count;
            bytes += line.size;
        }
    }
    LineCursor cursor() const { return LineCursor(source, begin, end, selection); }
    LineRange part(
        std::size_t start,
        std::size_t finish,
        std::size_t rows,
        std::size_t size
    ) const {
        LineRange result;
        result.source = source;
        result.begin = start;
        result.end = finish;
        result.selection = selection;
        result.count = rows;
        result.bytes = size;
        return result;
    }
};

struct UpdateChunk {
    bool has_change_context = false;
    TextView change_context;
    LineRange old_lines;
    LineRange new_lines;
    bool is_end_of_file = false;
};

struct PatchAction {
    PatchKind kind;
    std::string path;
    std::string move_to;
    LineRange lines;
    std::vector<UpdateChunk> chunks;
};

struct ParsedPatch {
    std::vector<PatchAction> actions;
    std::string environment_id;
};

enum class LineEndingKind : std::uint8_t {
    Lf,
    Crlf,
};

enum class NormalizedPathKind : std::uint8_t {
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
    if (!path_utils::parse_absolute_path_prefix(raw, &parsed_prefix)) {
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
    std::string resolved;
    if (host_path::resolve_absolute_input(raw, windows_posix_root, &resolved)) {
        return normalize_absolute_path(resolved);
    }
    if (raw.size() >= 2 && raw[1] == ':') {
        throw std::runtime_error("drive-relative patch paths are not supported");
    }
    return normalize_relative_path(host_path::normalize_input(raw));
}

bool file_exists(const PathAuthority& authority, const std::string& path) {
    path_utils::PathMetadata metadata;
    return authority.stat(path, &metadata);
}

bool paths_equal(const std::string& left, const std::string& right) {
    return left == right;
}

std::string system_error_detail() {
    const int code = errno;
    return code ? errno_error::message_from_errno(code) + " (errno " + std::to_string(code) + ")"
                : "I/O failure without an errno value";
}

void enforce_patch_file_size(const std::string& path, std::uint64_t length) {
    if (length > PATCH_MAX_FILE_BYTES) {
        throw PatchLimitError("patch file `" + path + "` exceeds the 16 MiB per-file limit");
    }
}

DetectedTextEncoding patch_encoding(const PatchApplyOptions& options) {
    DetectedTextEncoding encoding;
    if (!text_encoding_from_label(options.encoding, &encoding))
        throw std::invalid_argument("unsupported text encoding");
    return encoding;
}

TextFile read_patch_source(
    const PathAuthority& authority,
    const std::string& path,
    const path_utils::PathMetadata& metadata,
    bool allow_autodetect,
    const DetectedTextEncoding* explicit_encoding
) {
    enforce_patch_file_size(path, metadata.size);
    ScopedFile input = authority.open_read(path);
    if (!input.valid())
        throw std::runtime_error("unable to read " + path + ": " + system_error_detail());
    try {
        // The returned text owns its decoded allocation. Close the source here,
        // before the same path can be reopened for an in-place write on Windows.
        return TextFile::load(
            input.get(),
            allow_autodetect,
            PATCH_MAX_FILE_BYTES,
            static_cast<std::size_t>(metadata.size),
            explicit_encoding
        );
    } catch (const TextFileError& error) {
        if (error.kind() == TextFileError::TOO_LARGE)
            throw PatchLimitError(exception_message(std::current_exception()));
        throw;
    }
}

void remove_file_required(const PathAuthority& authority, const std::string& path) {
    if (!authority.remove(path)) {
        throw std::runtime_error("unable to remove " + path + ": " + system_error_detail());
    }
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

static bool starts_with(TextView line, const char* prefix) {
    const auto length = std::strlen(prefix);
    return line.size() >= length && std::memcmp(line.data(), prefix, length) == 0;
}

static bool equals(TextView line, const char* text) {
    return line.size() == std::strlen(text) && starts_with(line, text);
}

static TextView suffix(TextView text, std::size_t offset) {
    return TextView(text.data() + offset, text.size() - offset);
}

static std::string owned_text(TextView text) {
    return std::string(text.data(), text.size());
}

static bool decode_utf8_code_point(
    TextView value,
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

static TextView trim_patch_start(TextView value) {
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

    return suffix(value, offset);
}

static TextView trim_patch_whitespace(TextView value) {
    value = trim_patch_start(value);
    std::size_t offset = 0U;
    std::size_t end = 0U;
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
    return TextView(value.data(), end);
}

static bool is_structural_line(TextView line) {
    const auto content = trim_patch_start(line);
    if (!starts_with(content, "*** "))
        return false;
    // Trimming the entire line used to remove the prefix's final space when
    // nothing but whitespace followed the stars. Preserve that distinction
    // without scanning or allocating an ordinary +/-/context body line.
    return !trim_patch_start(suffix(content, 4U)).empty();
}

ParsedPatch parse_patch(TextView patch_text, const std::string& windows_posix_root) {
    LineCursor input(patch_text, 0U, patch_text.size());
    LineView current;
    bool present = input.next(&current);
    if (!present || !equals(trim_patch_whitespace(current.view()), "*** Begin Patch"))
        throw PatchDiagnostic(PatchFailureReason::InvalidHeader, "invalid patch header");
    const auto advance = [&]() { present = input.next(&current); };
    const auto position = [&]() { return present ? current.begin : patch_text.size(); };
    advance();
    ParsedPatch parsed;
    const auto environment = present ? trim_patch_whitespace(current.view()) : TextView();
    const char* environment_marker = "*** Environment ID:";
    if (present && starts_with(environment, environment_marker)) {
        parsed.environment_id =
            owned_text(trim_patch_whitespace(suffix(environment, std::strlen(environment_marker))));
        if (parsed.environment_id.empty())
            throw PatchDiagnostic(
                PatchFailureReason::EmptyEnvironmentId,
                "patch environment ID cannot be empty"
            );
        advance();
    }
    while (present) {
        const auto control = trim_patch_whitespace(current.view());
        if (equals(control, "*** End Patch")) {
            advance();
            // advance() updates present by reference, including when it reaches EOF.
            // cppcheck-suppress identicalInnerCondition
            if (present)
                throw PatchDiagnostic(PatchFailureReason::InvalidFooter, "invalid patch footer");
            return parsed;
        }
        PatchAction action;
        if (starts_with(control, "*** Add File: ")) {
            action.kind = PatchKind::Add;
            action.path =
                normalize_patch_path(owned_text(suffix(control, 14U)), windows_posix_root);
            advance();
            const auto begin = position();
            std::size_t rows = 0U, bytes = 0U;
            while (present && !is_structural_line(current.view())) {
                if (!current.size || current.data[0] != '+')
                    throw PatchDiagnostic(
                        PatchFailureReason::InvalidAddLine,
                        "add file lines must start with +",
                        action.path
                    );
                ++rows;
                bytes += current.size - 1U;
                advance();
            }
            action.lines.source = patch_text;
            action.lines.selection = LineSelection::New;
            action.lines = action.lines.part(begin, position(), rows, bytes);
        } else if (starts_with(control, "*** Delete File: ")) {
            action.kind = PatchKind::Delete;
            action.path =
                normalize_patch_path(owned_text(suffix(control, 17U)), windows_posix_root);
            advance();
        } else if (starts_with(control, "*** Update File: ")) {
            action.kind = PatchKind::Update;
            action.path =
                normalize_patch_path(owned_text(suffix(control, 17U)), windows_posix_root);
            advance();
            const auto move = present ? trim_patch_whitespace(current.view()) : TextView();
            if (present && starts_with(move, "*** Move to: ")) {
                action.move_to =
                    normalize_patch_path(owned_text(suffix(move, 13U)), windows_posix_root);
                advance();
            }
            while (present && !is_structural_line(current.view())) {
                UpdateChunk chunk;
                const auto header = trim_patch_whitespace(current.view());
                if (starts_with(header, "@@")) {
                    if (!equals(header, "@@")) {
                        if (!starts_with(header, "@@ "))
                            throw PatchDiagnostic(
                                PatchFailureReason::InvalidHunkHeader,
                                "invalid update hunk header",
                                action.path
                            );
                        chunk.has_change_context = true;
                        chunk.change_context = suffix(header, 3U);
                    }
                    advance();
                } else if (!action.chunks.empty()) {
                    throw PatchDiagnostic(
                        PatchFailureReason::InvalidHunkHeader,
                        "invalid update hunk header",
                        action.path
                    );
                }
                const auto begin = position();
                std::size_t old_rows = 0U, new_rows = 0U, old_bytes = 0U, new_bytes = 0U;
                while (present
                       && (!current.size || current.data[0] == ' ' || current.data[0] == '+'
                           || current.data[0] == '-')) {
                    const auto content_bytes = current.size ? current.size - 1U : 0U;
                    if (!current.size || current.data[0] != '+') {
                        ++old_rows;
                        old_bytes += content_bytes;
                    }
                    if (!current.size || current.data[0] != '-') {
                        ++new_rows;
                        new_bytes += content_bytes;
                    }
                    advance();
                }
                chunk.old_lines.source = patch_text;
                chunk.old_lines.selection = LineSelection::Old;
                chunk.old_lines = chunk.old_lines.part(begin, position(), old_rows, old_bytes);
                chunk.new_lines.source = patch_text;
                chunk.new_lines.selection = LineSelection::New;
                chunk.new_lines = chunk.new_lines.part(begin, position(), new_rows, new_bytes);
                if (present && equals(trim_patch_whitespace(current.view()), "*** End of File")) {
                    chunk.is_end_of_file = true;
                    advance();
                    while (present && trim_patch_whitespace(current.view()).empty())
                        advance();
                }
                if (!chunk.old_lines.count && !chunk.new_lines.count)
                    throw PatchDiagnostic(
                        PatchFailureReason::HunkNoChanges,
                        "update hunk with no changes",
                        action.path
                    );
                action.chunks.push_back(chunk);
            }
            if (action.chunks.empty())
                throw PatchDiagnostic(
                    PatchFailureReason::EmptyUpdate,
                    "update file hunk is empty",
                    action.path
                );
        } else {
            throw PatchDiagnostic(PatchFailureReason::InvalidAction, "unsupported patch line");
        }
        parsed.actions.push_back(std::move(action));
    }
    throw PatchDiagnostic(PatchFailureReason::InvalidFooter, "invalid patch footer");
}

// Ranges borrow the immutable source/request. Positions are values, never
// pointers into ranges_: replacing a hunk may relocate descriptor storage.
class LineSequence {
public:
    struct Position {
        std::size_t range = 0U;
        std::size_t physical = 0U;
        std::size_t range_rows = 0U;
        std::size_t range_bytes = 0U;
        std::size_t row = 0U;
        std::size_t bytes = 0U;
    };
    struct Match {
        Position begin;
        Position end;
    };
    class Iterator {
    public:
        Iterator(const std::vector<LineRange>& ranges, const Position& position)
            : ranges_(&ranges), position_(position) {
            normalize();
        }
        bool next(LineView* line) {
            if (position_.range == ranges_->size())
                return false;
            const auto& range = (*ranges_)[position_.range];
            LineCursor scan(range.source, position_.physical, range.end, range.selection);
            if (!scan.next(line))
                return false;
            position_.physical = line->after;
            ++position_.range_rows;
            position_.range_bytes += line->size;
            ++position_.row;
            position_.bytes += line->size;
            normalize();
            return true;
        }
        Position position() const { return position_; }
        void advance(std::size_t rows) {
            LineView ignored;
            while (rows && position_.range != ranges_->size()) {
                const auto& range = (*ranges_)[position_.range];
                const auto remaining = range.count - position_.range_rows;
                if (rows >= remaining) {
                    position_.row += remaining;
                    position_.bytes += range.bytes - position_.range_bytes;
                    rows -= remaining;
                    position_.range_rows = range.count;
                    normalize();
                } else {
                    next(&ignored);
                    --rows;
                }
            }
        }

    private:
        void normalize() {
            while (position_.range < ranges_->size()
                   && position_.range_rows == (*ranges_)[position_.range].count) {
                ++position_.range;
                position_.range_rows = 0U;
                position_.range_bytes = 0U;
                position_.physical =
                    position_.range < ranges_->size() ? (*ranges_)[position_.range].begin : 0U;
            }
        }
        const std::vector<LineRange>* ranges_;
        Position position_;
    };

    explicit LineSequence(LineRange range) : count_(range.count), bytes_(range.bytes) {
        if (range.count)
            ranges_.push_back(range);
    }
    std::size_t count() const { return count_; }
    std::size_t rendered_size(std::size_t newline_size) const {
        return bytes_ + count_ * newline_size;
    }
    Position start() const {
        Position result;
        if (!ranges_.empty())
            result.physical = ranges_.front().begin;
        return result;
    }
    Position end() const {
        Position result;
        result.range = ranges_.size();
        result.row = count_;
        result.bytes = bytes_;
        return result;
    }
    Iterator cursor() const { return Iterator(ranges_, start()); }
    Iterator cursor(const Position& position) const { return Iterator(ranges_, position); }

    bool find(const LineRange& needle, const Position& start, bool eof, Match* result) const {
        if (needle.count > count_ || start.row > count_ - needle.count)
            return false;
        auto scan = cursor(start);
        if (eof)
            scan.advance(count_ - needle.count - start.row);
        // Most hunks match the saved frontier exactly. Avoid hash setup there.
        if (match_at(scan, needle, result))
            return true;
        if (eof)
            return false;
        const auto last = count_ - needle.count;
        LineView ignored;
        if (needle.count <= 8U) {
            while (scan.position().row < last) {
                scan.next(&ignored);
                if (match_at(scan, needle, result))
                    return true;
            }
            return false;
        }

        // Two cursors make a rolling line window without storing one hash per
        // source/pattern line. Fingerprints only filter: equality is verified.
        const std::uint64_t base = 0x100000001b3ULL;
        std::uint64_t expected = 0U, window = 0U, power = 1U;
        auto pattern = needle.cursor();
        auto tail = scan;
        LineView old, next;
        for (std::size_t i = 0U; i < needle.count; ++i) {
            pattern.next(&next);
            expected = expected * base + line_hash(next);
            tail.next(&next);
            window = window * base + line_hash(next);
            if (i + 1U < needle.count)
                power *= base;
        }
        while (scan.position().row < last) {
            scan.next(&old);
            tail.next(&next);
            window = (window - line_hash(old) * power) * base + line_hash(next);
            if (window == expected && match_at(scan, needle, result))
                return true;
        }
        return false;
    }
    bool find_context(TextView text, const Position& start, Position* result) const {
        auto scan = cursor(start);
        LineView line;
        auto position = scan.position();
        const LineView expected(text.data(), text.size(), 0U, 0U);
        while (scan.next(&line)) {
            if (line.equals(expected)) {
                *result = position;
                return true;
            }
            position = scan.position();
        }
        return false;
    }
    Position replace(const Match& match, const LineRange& inserted) {
        const auto& begin = match.begin;
        const auto& end = match.end;
        scratch_.clear();
        scratch_.reserve(ranges_.size() + 2U);
        scratch_.insert(scratch_.end(), ranges_.begin(), ranges_.begin() + begin.range);
        if (begin.range_rows) {
            const auto& range = ranges_[begin.range];
            scratch_.push_back(
                range.part(range.begin, begin.physical, begin.range_rows, begin.range_bytes)
            );
        }
        if (inserted.count)
            scratch_.push_back(inserted);
        Position next;
        next.range = scratch_.size();
        next.row = begin.row + inserted.count;
        next.bytes = begin.bytes + inserted.bytes;
        if (end.range < ranges_.size()) {
            const auto& range = ranges_[end.range];
            if (end.range_rows) {
                scratch_.push_back(range.part(
                    end.physical,
                    range.end,
                    range.count - end.range_rows,
                    range.bytes - end.range_bytes
                ));
            } else {
                scratch_.push_back(range);
            }
            scratch_.insert(scratch_.end(), ranges_.begin() + end.range + 1U, ranges_.end());
        }
        count_ = count_ - (end.row - begin.row) + inserted.count;
        bytes_ = bytes_ - (end.bytes - begin.bytes) + inserted.bytes;
        ranges_.swap(scratch_);
        if (next.range < ranges_.size())
            next.physical = ranges_[next.range].begin;
        return next;
    }
    void chunks(
        LineEndingKind ending,
        const std::function<void(const char*, std::size_t)>& sink
    ) const {
        const auto newline = line_ending_text(ending);
        const auto newline_size = std::strlen(newline);
        std::string buffer;
        buffer.reserve(32U * 1024U);
        auto scan = cursor();
        LineView line;
        while (scan.next(&line)) {
            if (buffer.size() + line.size + newline_size > 32U * 1024U) {
                if (!buffer.empty())
                    sink(buffer.data(), buffer.size());
                buffer.clear();
            }
            if (line.size >= 32U * 1024U)
                sink(line.data, line.size);
            else
                buffer.append(line.data, line.size);
            buffer.append(newline, newline_size);
        }
        if (!buffer.empty())
            sink(buffer.data(), buffer.size());
    }

private:
    static bool match_at(Iterator scan, const LineRange& needle, Match* result) {
        const auto begin = scan.position();
        auto pattern = needle.cursor();
        LineView expected, actual;
        while (pattern.next(&expected)) {
            if (!scan.next(&actual) || !actual.equals(expected))
                return false;
        }
        result->begin = begin;
        result->end = scan.position();
        return true;
    }
    static std::uint64_t line_hash(const LineView& line) {
        PATCH_COUNT(hashed_rows);
#ifdef REMOTE_EXEC_CPP_TESTING
        if (force_hash_collision)
            return 0U;
#endif
        std::uint64_t result = 0xcbf29ce484222325ULL;
        for (std::size_t i = 0U; i < line.size; ++i) {
            result ^= static_cast<unsigned char>(line.data[i]);
            result *= 0x100000001b3ULL;
        }
        result ^= static_cast<std::uint64_t>(line.size);
        return result * 0x100000001b3ULL;
    }
    std::vector<LineRange> ranges_;
    std::vector<LineRange> scratch_;
    std::size_t count_;
    std::size_t bytes_;
};

void apply_update_chunk(
    LineSequence* lines,
    LineSequence::Position* frontier,
    const UpdateChunk& chunk
) {
    auto search_start = *frontier;
    if (chunk.has_change_context
        && !lines->find_context(chunk.change_context, search_start, &search_start))
        throw PatchDiagnostic(PatchFailureReason::ContextNotFound, "patch context not found");
    LineSequence::Match match;
    if (chunk.old_lines.count) {
        if (!lines->find(chunk.old_lines, search_start, chunk.is_end_of_file, &match))
            throw PatchDiagnostic(PatchFailureReason::HunkNotFound, "patch removal not found");
    } else {
        match.begin =
            chunk.has_change_context && !chunk.is_end_of_file ? search_start : lines->end();
        match.end = match.begin;
    }
    *frontier = lines->replace(match, chunk.new_lines);
    if (!chunk.old_lines.count && chunk.has_change_context && !chunk.is_end_of_file) {
        auto skip = lines->cursor(*frontier);
        skip.advance(1U);
        *frontier = skip.position();
    }
}

void write_sequence(
    const PathAuthority& authority,
    const std::string& path,
    const LineSequence& lines,
    LineEndingKind ending,
    const DetectedTextEncoding& encoding
) {
    if (encoding.kind_id == 0U)
        enforce_patch_file_size(path, lines.rendered_size(std::strlen(line_ending_text(ending))));
    ScopedFile output;
    std::size_t written = encoding.bom.size();
    const auto open_output = [&]() {
        if (output.valid())
            return;
        output = authority.open_write(path, true);
        if (!output.valid())
            throw std::runtime_error("unable to write " + path + ": " + system_error_detail());
        if (!encoding.bom.empty()
            && !stdio_retry::fwrite_all(output.get(), encoding.bom.data(), encoding.bom.size()))
            throw std::runtime_error("unable to write " + path + ": " + system_error_detail());
    };
    TextEncoder encoder(encoding);
    // Original ranges came from validated source text; patch context matched
    // that source exactly, and added ranges passed introduced-text preflight.
    lines.chunks(ending, [&](const char* data, std::size_t size) {
        // Conversion and byte checks happen on each bounded chunk. Opening is
        // deferred until the first encoded chunk is ready, without retaining
        // a second whole file or encoding the output twice.
        encoder.feed_validated(data, size, [&](const char* bytes, std::size_t count) {
            enforce_patch_file_size(path, written + count);
            open_output();
            if (!stdio_retry::fwrite_all(output.get(), bytes, count))
                throw std::runtime_error("unable to write " + path + ": " + system_error_detail());
            written += count;
        });
    });
    encoder.finish([&](const char* bytes, std::size_t count) {
        enforce_patch_file_size(path, written + count);
        open_output();
        if (!stdio_retry::fwrite_all(output.get(), bytes, count))
            throw std::runtime_error("unable to write " + path + ": " + system_error_detail());
        written += count;
    });
    open_output();
    if (output.close() != 0)
        throw std::runtime_error("unable to write " + path + ": " + system_error_detail());
}

void validate_introduced(const LineRange& range, NewTextValidator* validator) {
    LineCursor cursor(range.source, range.begin, range.end, LineSelection::Added);
    LineView line;
    while (cursor.next(&line))
        validator->feed(line.data, line.size);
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
    const auto cause = system_error_detail();
    throw std::runtime_error("unable to stat " + path + ": " + cause);
}

void ensure_writable_file_target(const PathAuthority& authority, const std::string& path) {
    auto parent = path_utils::parent_directory(path);
    while (!parent.empty()) {
        path_utils::PathMetadata metadata;
        bool exists = false;
        require_metadata_or_missing(authority, parent, &metadata, &exists);
        if (exists && !metadata.is_directory)
            throw std::runtime_error("parent path is not a directory: " + parent);
        parent = path_utils::parent_directory(parent);
    }
    path_utils::PathMetadata metadata;
    bool exists = false;
    require_metadata_or_missing(authority, path, &metadata, &exists);
    if (exists && !metadata.is_regular_file)
        throw std::runtime_error("patch target is not a file: " + path);
}

void execute_action(
    const std::string& root,
    const PatchAction& action,
    const PathAuthority& authority,
    const PatchApplyOptions& options,
    std::map<std::string, std::string>* auth_cache
) {
    const auto source = authority.resolve_cached_from(root, action.path, SANDBOX_WRITE, auth_cache);
    if (action.kind == PatchKind::Delete) {
        path_utils::PathMetadata metadata;
        if (!authority.stat(source, &metadata)) {
            const auto cause = system_error_detail();
            throw std::runtime_error("unable to stat " + source + ": " + cause);
        }
        if (!metadata.is_regular_file)
            throw std::runtime_error("patch target is not a file: " + source);
        remove_file_required(authority, source);
        return;
    }
    if (action.kind == PatchKind::Add) {
        ensure_writable_file_target(authority, source);
        DetectedTextEncoding encoding;
        if (!options.encoding.empty()) {
            encoding = patch_encoding(options);
        } else if (options.allow_encoding_autodetect && file_exists(authority, source)) {
            ScopedFile existing = authority.open_read(source);
            if (!existing.valid())
                throw std::runtime_error("unable to read " + source + ": " + system_error_detail());
            encoding = probe_file_encoding(existing.get(), true, PATCH_MAX_FILE_BYTES);
        }
        NewTextValidator validator(encoding);
        validate_introduced(action.lines, &validator);
        validator.finish();
        write_sequence(authority, source, LineSequence(action.lines), LineEndingKind::Lf, encoding);
        return;
    }
    path_utils::PathMetadata metadata;
    if (!authority.stat(source, &metadata)) {
        const auto cause = system_error_detail();
        throw std::runtime_error("unable to stat " + source + ": " + cause);
    }
    if (!metadata.is_regular_file)
        throw std::runtime_error("patch target is not a file: " + source);
    DetectedTextEncoding explicit_encoding;
    const DetectedTextEncoding* selected_encoding = nullptr;
    if (!options.encoding.empty()) {
        explicit_encoding = patch_encoding(options);
        selected_encoding = &explicit_encoding;
    }
    auto current = read_patch_source(
        authority,
        source,
        metadata,
        options.allow_encoding_autodetect,
        selected_encoding
    );
    const auto destination =
        action.move_to.empty()
            ? source
            : authority.resolve_cached_from(root, action.move_to, SANDBOX_WRITE, auth_cache);
    const bool remove_source = !action.move_to.empty() && !paths_equal(source, destination);
    if (remove_source)
        ensure_writable_file_target(authority, destination);
    LineSequence lines(LineRange(current.text(), 0U, current.text().size()));
    auto cursor = lines.start();
    for (std::size_t i = 0U; i < action.chunks.size(); ++i) {
        try {
            apply_update_chunk(&lines, &cursor, action.chunks[i]);
        } catch (PatchDiagnostic& error) {
            error.hunk = i + 1U;
            throw;
        }
    }
    NewTextValidator validator(current.encoding());
    for (const auto& chunk : action.chunks)
        validate_introduced(chunk.new_lines, &validator);
    validator.finish();
    write_sequence(
        authority,
        destination,
        lines,
        detect_line_ending(current.text()),
        current.encoding()
    );
    if (remove_source && file_exists(authority, source))
        remove_file_required(authority, source);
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
    return apply_patch_view_with_options(
        root,
        TextView(patch_text),
        authority,
        windows_posix_root,
        options
    );
}

PatchApplyResult apply_patch_view_with_options(
    const std::string& root,
    TextView patch_text,
    const PathAuthority* authority,
    const std::string& windows_posix_root,
    const PatchApplyOptions& options
) {
    if (patch_text.size() > PATCH_MAX_INPUT_BYTES) {
        throw PatchLimitError("patch input exceeds the 4 MiB limit");
    }
    if (!options.encoding.empty()) {
        (void)patch_encoding(options);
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
            execute_action(root, parsed.actions[i], resolved_authority, options, &auth_cache);
            const auto& action = parsed.actions[i];
            const auto prefix = action.kind == PatchKind::Add      ? "A "
                                : action.kind == PatchKind::Delete ? "D "
                                                                   : "M ";
            summary.push_back(prefix + (action.move_to.empty() ? action.path : action.move_to));
        } catch (const PatchDiagnostic& error) {
            throw PatchDiagnostic(error, parsed.actions[i].path, summary);
        } catch (const PatchLimitError& error) {
            if (summary.empty())
                throw PatchLimitError(action_failure_message(
                    parsed.actions[i],
                    exception_message(std::current_exception())
                ));
            throw PatchApplyPartialError(
                action_failure_message(
                    parsed.actions[i],
                    exception_message(std::current_exception())
                ),
                summary,
                true
            );
        } catch (const SandboxError& error) {
            const auto message = action_failure_message(
                parsed.actions[i],
                exception_message(std::current_exception())
            );
            if (summary.empty())
                throw SandboxError(message);
            throw PatchApplyPartialError(message, summary);
        } catch (...) {
            const auto message = action_failure_message(
                parsed.actions[i],
                exception_message(std::current_exception())
            );
            if (summary.empty())
                throw std::runtime_error(message);
            throw PatchApplyPartialError(message, summary);
        }
    }

    std::ostringstream out;
    out << "Success. Updated the following files:\n";
    for (std::size_t i = 0; i < summary.size(); ++i) {
        out << summary[i] << '\n';
    }
    return PatchApplyResult{out.str(), summary, parsed.environment_id};
}

#ifdef REMOTE_EXEC_CPP_TESTING
namespace patch_testing {
void reset_match_stats(bool collide) {
    match_stats.rows.store(0U, std::memory_order_relaxed);
    match_stats.comparisons.store(0U, std::memory_order_relaxed);
    match_stats.hashed_rows.store(0U, std::memory_order_relaxed);
    force_hash_collision.store(collide, std::memory_order_relaxed);
}
MatchStats get_match_stats() {
    MatchStats result;
    result.rows = match_stats.rows.load(std::memory_order_relaxed);
    result.comparisons = match_stats.comparisons.load(std::memory_order_relaxed);
    result.hashed_rows = match_stats.hashed_rows.load(std::memory_order_relaxed);
    return result;
}
} // namespace patch_testing
#endif
