#include "exec/terminal_output_filter.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include "platform/platform.h"

namespace {

bool is_c0_control(unsigned char byte) {
    return byte <= 0x1FU || byte == 0x7FU;
}

unsigned int decode_utf8_codepoint(const std::string& utf8) {
    if (utf8.empty()) {
        return 0U;
    }

    const unsigned char first = static_cast<unsigned char>(utf8[0]);
    if ((first & 0x80U) == 0U) {
        return first;
    }
    if ((first & 0xE0U) == 0xC0U && utf8.size() >= 2U) {
        return ((first & 0x1FU) << 6U) | (static_cast<unsigned char>(utf8[1]) & 0x3FU);
    }
    if ((first & 0xF0U) == 0xE0U && utf8.size() >= 3U) {
        return ((first & 0x0FU) << 12U) | ((static_cast<unsigned char>(utf8[1]) & 0x3FU) << 6U)
               | (static_cast<unsigned char>(utf8[2]) & 0x3FU);
    }
    if ((first & 0xF8U) == 0xF0U && utf8.size() >= 4U) {
        return ((first & 0x07U) << 18U) | ((static_cast<unsigned char>(utf8[1]) & 0x3FU) << 12U)
               | ((static_cast<unsigned char>(utf8[2]) & 0x3FU) << 6U)
               | (static_cast<unsigned char>(utf8[3]) & 0x3FU);
    }
    return 0U;
}

bool is_combining_codepoint(unsigned int codepoint) {
    return (codepoint >= 0x0300U && codepoint <= 0x036FU)
           || (codepoint >= 0x1AB0U && codepoint <= 0x1AFFU)
           || (codepoint >= 0x1DC0U && codepoint <= 0x1DFFU)
           || (codepoint >= 0x20D0U && codepoint <= 0x20FFU)
           || (codepoint >= 0xFE20U && codepoint <= 0xFE2FU);
}

bool is_wide_codepoint(unsigned int codepoint) {
    if (codepoint >= 0x1100U
        && (codepoint <= 0x115FU || codepoint == 0x2329U || codepoint == 0x232AU
            || (codepoint >= 0x2E80U && codepoint <= 0xA4CFU && codepoint != 0x303FU)
            || (codepoint >= 0xAC00U && codepoint <= 0xD7A3U)
            || (codepoint >= 0xF900U && codepoint <= 0xFAFFU)
            || (codepoint >= 0xFE10U && codepoint <= 0xFE19U)
            || (codepoint >= 0xFE30U && codepoint <= 0xFE6FU)
            || (codepoint >= 0xFF00U && codepoint <= 0xFF60U)
            || (codepoint >= 0xFFE0U && codepoint <= 0xFFE6U))) {
        return true;
    }

    return codepoint >= 0x1F300U && codepoint <= 0x1FAFFU;
}

unsigned int display_width_for_codepoint(unsigned int codepoint) {
    if (codepoint == 0U) {
        return 1U;
    }
    if (is_combining_codepoint(codepoint)) {
        return 0U;
    }
    if (is_wide_codepoint(codepoint)) {
        return 2U;
    }
    return 1U;
}

std::vector<unsigned int> parse_csi_params(const std::string& raw) {
    std::vector<unsigned int> params;
    if (raw.empty()) {
        return params;
    }

    std::size_t start = 0U;
    while (start <= raw.size()) {
        const std::size_t end = raw.find(';', start);
        const std::string token =
            raw.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (token.empty()) {
            params.push_back(0U);
        } else {
            // Cursor coordinates use int. Saturate decimal input before any
            // conversion or arithmetic, including parameters larger than ULONG_MAX.
            const unsigned int maximum = static_cast<unsigned int>(std::numeric_limits<int>::max());
            unsigned int value = 0U;
            for (std::size_t i = 0; i < token.size(); ++i) {
                if (token[i] < '0' || token[i] > '9') {
                    break;
                }
                const unsigned int digit = static_cast<unsigned int>(token[i] - '0');
                if (value > (maximum - digit) / 10U) {
                    value = maximum;
                    break;
                }
                value = value * 10U + digit;
            }
            params.push_back(value);
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1U;
    }
    return params;
}

int add_cursor_distance(int position, unsigned int distance) {
    const int maximum = std::numeric_limits<int>::max();
    const int bounded_distance = static_cast<int>(distance);
    return position > maximum - bounded_distance ? maximum : position + bounded_distance;
}

bool line_has_nonspace_char(const std::string& text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != ' ') {
            return true;
        }
    }
    return false;
}

} // namespace

TerminalOutputFilter::TerminalOutputFilter()
    : state_(State::Ground), current_row_(0), current_col_(0), has_open_row_(false), open_row_(0U),
      debounce_ms_(0UL), max_hold_ms_(0UL), debounce_enabled_(false) {
}

TerminalOutputFilter::TerminalOutputFilter(unsigned long debounce_ms, unsigned long max_hold_ms)
    : state_(State::Ground), current_row_(0), current_col_(0), has_open_row_(false), open_row_(0U),
      debounce_ms_(debounce_ms), max_hold_ms_(max_hold_ms), debounce_enabled_(debounce_ms > 0UL) {
}

std::string TerminalOutputFilter::filter_chunk(const std::string& chunk) {
    return filter_chunk_at(chunk, platform::monotonic_ms());
}

std::string TerminalOutputFilter::filter_chunk_at(const std::string& chunk, std::uint64_t now_ms) {
    std::string utf8_pending;
    utf8_pending.reserve(4U);

    for (std::string::const_iterator it = chunk.begin(); it != chunk.end(); ++it) {
        const unsigned char byte = static_cast<unsigned char>(*it);
        if (state_ == State::Ground && byte != 0x1BU && !is_c0_control(byte)) {
            utf8_pending.push_back(static_cast<char>(byte));
            const unsigned char first = static_cast<unsigned char>(utf8_pending[0]);
            const bool complete = (first & 0x80U) == 0U
                                  || (utf8_pending.size() == 2U && (first & 0xE0U) == 0xC0U)
                                  || (utf8_pending.size() == 3U && (first & 0xF0U) == 0xE0U)
                                  || (utf8_pending.size() == 4U && (first & 0xF8U) == 0xF0U);
            if (complete) {
                emit_printable_codepoint(decode_utf8_codepoint(utf8_pending), utf8_pending);
                utf8_pending.clear();
            }
            continue;
        }

        if (!utf8_pending.empty()) {
            emit_printable_codepoint(decode_utf8_codepoint(utf8_pending), utf8_pending);
            utf8_pending.clear();
        }
        process_byte(byte);
    }

    if (!utf8_pending.empty()) {
        emit_printable_codepoint(decode_utf8_codepoint(utf8_pending), utf8_pending);
    }

    if (!debounce_enabled_) {
        return emit_touched_rows();
    }

    queue_touched_rows(now_ms);
    return emit_due_rows(now_ms);
}

std::string TerminalOutputFilter::flush_due() {
    return flush_due_at(platform::monotonic_ms());
}

std::string TerminalOutputFilter::flush_due_at(std::uint64_t now_ms) {
    if (!debounce_enabled_) {
        return emit_touched_rows();
    }
    queue_touched_rows(now_ms);
    return emit_due_rows(now_ms);
}

std::string TerminalOutputFilter::drain_pending() {
    state_ = State::Ground;
    csi_buffer_.clear();
    std::string output = debounce_enabled_ ? emit_all_pending_rows() : emit_touched_rows();
    has_open_row_ = false;
    open_row_text_.clear();
    return output;
}

void TerminalOutputFilter::process_byte(unsigned char byte) {
    switch (state_) {
    case State::Ground:
        if (byte == 0x1BU) {
            state_ = State::Escape;
            return;
        }
        if (is_c0_control(byte)) {
            emit_control(byte);
        }
        return;
    case State::Escape:
        if (byte == '[') {
            state_ = State::Csi;
            csi_buffer_.clear();
            return;
        }
        if (byte == ']') {
            state_ = State::OscString;
            return;
        }
        if (byte == 'P' || byte == 'X' || byte == '^' || byte == '_') {
            state_ = State::IgnoreString;
            return;
        }
        if (byte >= 0x20U && byte <= 0x2FU) {
            state_ = State::EscapeIntermediate;
            return;
        }
        if (byte != 0x1BU) {
            state_ = State::Ground;
        }
        return;
    case State::EscapeIntermediate:
        if (byte == 0x1BU) {
            state_ = State::Escape;
            return;
        }
        if (byte >= 0x30U && byte <= 0x7EU) {
            state_ = State::Ground;
        }
        return;
    case State::Csi:
        if (byte == 0x1BU) {
            state_ = State::Escape;
            csi_buffer_.clear();
            return;
        }
        if (byte >= 0x40U && byte <= 0x7EU) {
            dispatch_csi(static_cast<char>(byte));
            state_ = State::Ground;
            csi_buffer_.clear();
            return;
        }
        if ((byte >= 0x30U && byte <= 0x3FU) || byte == ';') {
            csi_buffer_.push_back(static_cast<char>(byte));
        }
        return;
    case State::OscString:
        if (byte == 0x07U) {
            state_ = State::Ground;
            return;
        }
        if (byte == 0x1BU) {
            state_ = State::IgnoreString;
        }
        return;
    case State::IgnoreString:
        if (byte == '\\' || byte == 0x07U) {
            state_ = State::Ground;
        }
        return;
    }
}

void TerminalOutputFilter::emit_control(unsigned char byte) {
    switch (byte) {
    case '\r':
        current_col_ = 0;
        return;
    case '\n':
        if (current_row_ == std::numeric_limits<int>::max()) {
            throw std::length_error("terminal row exceeds representable range");
        }
        if (has_open_row_ && open_row_ == static_cast<std::size_t>(current_row_)) {
            open_row_text_.clear();
        }
        {
            const std::size_t row = static_cast<std::size_t>(current_row_);
            ensure_line(row);
            closed_rows_.insert(row);
            touch_row(row);
        }
        current_row_ += 1;
        current_col_ = 0;
        return;
    case '\t':
        do {
            emit_explicit_space();
        } while (current_col_ % 8 != 0);
        return;
    case 0x08U:
        if (current_col_ > 0) {
            current_col_ -= 1;
        }
        return;
    default:
        return;
    }
}

void TerminalOutputFilter::emit_printable_codepoint(
    unsigned int codepoint,
    const std::string& utf8
) {
    if (utf8 == " ") {
        emit_explicit_space();
        return;
    }
    write_cell_text(utf8, display_width_for_codepoint(codepoint), false);
}

void TerminalOutputFilter::emit_explicit_space() {
    write_cell_text(" ", 1U, true);
}

void TerminalOutputFilter::write_cell_text(
    const std::string& text,
    unsigned int width,
    bool explicit_space
) {
    if (current_row_ < 0) {
        current_row_ = 0;
    }
    if (current_col_ < 0) {
        current_col_ = 0;
    }

    const unsigned int effective_width = width == 0U ? 1U : width;
    if (current_col_ > std::numeric_limits<int>::max() - static_cast<int>(effective_width)) {
        throw std::length_error("terminal column exceeds representable range");
    }
    const int next_col = current_col_ + static_cast<int>(effective_width);
    const std::size_t row = static_cast<std::size_t>(current_row_);
    Line& line = ensure_line(row);
    clear_cells_range(&line, current_col_, next_col);

    if (line.cells.size() < static_cast<std::size_t>(next_col)) {
        line.cells.resize(static_cast<std::size_t>(next_col));
    }

    Cell& cell = line.cells[static_cast<std::size_t>(current_col_)];
    cell.text = text;
    cell.continuation = false;
    cell.explicit_space = explicit_space;
    cell.has_text = true;
    cell.width = effective_width;

    for (unsigned int i = 1U; i < effective_width; ++i) {
        Cell& trailing = line.cells[static_cast<std::size_t>(current_col_) + i];
        trailing.text.clear();
        trailing.continuation = true;
        trailing.explicit_space = false;
        trailing.has_text = false;
        trailing.width = 0U;
    }

    touch_row(row);
    current_col_ = next_col;
}

void TerminalOutputFilter::dispatch_csi(char action) {
    std::string params = csi_buffer_;
    if (!params.empty() && params[0] == '?') {
        params.erase(0, 1);
    }

    const std::vector<unsigned int> parsed = parse_csi_params(params);
    const unsigned int first = parsed.empty() || parsed[0] == 0U ? 1U : parsed[0];
    switch (action) {
    case 'A':
        current_row_ = std::max(0, current_row_ - static_cast<int>(first));
        return;
    case 'B':
        current_row_ = add_cursor_distance(current_row_, first);
        return;
    case 'C':
        current_col_ = add_cursor_distance(current_col_, first);
        return;
    case 'D':
        current_col_ = std::max(0, current_col_ - static_cast<int>(first));
        return;
    case 'G':
        set_cursor_col(static_cast<int>(first == 0U ? 0U : first - 1U));
        return;
    case 'H':
    case 'f': {
        const unsigned int row = parsed.size() >= 1U && parsed[0] != 0U ? parsed[0] - 1U : 0U;
        const unsigned int col = parsed.size() >= 2U && parsed[1] != 0U ? parsed[1] - 1U : 0U;
        current_row_ = static_cast<int>(row);
        set_cursor_col(static_cast<int>(col));
        return;
    }
    case 'J':
        clear_screen_from_cursor(parsed.empty() ? 0 : static_cast<int>(parsed[0]));
        return;
    case 'K':
        clear_line_from_cursor(parsed.empty() ? 0 : static_cast<int>(parsed[0]));
        return;
    case 'm':
        return;
    case 'h':
    case 'l':
        return;
    default:
        return;
    }
}

void TerminalOutputFilter::set_cursor_col(int col) {
    current_col_ = std::max(0, col);
}

void TerminalOutputFilter::clear_line_from_cursor(int mode) {
    if (current_row_ < 0) {
        current_row_ = 0;
    }
    const std::size_t row = static_cast<std::size_t>(current_row_);
    if (row >= lines_.size()) {
        return;
    }
    Line& line = lines_[row];
    if (mode == 2) {
        line.cells.clear();
    } else if (mode == 1) {
        clear_cells_range(&line, 0, add_cursor_distance(current_col_, 1U));
    } else {
        clear_cells_range(&line, current_col_, static_cast<int>(line.cells.size()));
    }
    touch_row(static_cast<std::size_t>(current_row_));
}

void TerminalOutputFilter::clear_screen_from_cursor(int mode) {
    if (mode == 2) {
        lines_.clear();
        touched_rows_.clear();
        pending_rows_.clear();
        closed_rows_.clear();
        current_row_ = 0;
        current_col_ = 0;
        has_open_row_ = false;
        open_row_text_.clear();
        return;
    }

    if (current_row_ < 0) {
        current_row_ = 0;
    }
    clear_line_from_cursor(mode == 1 ? 1 : 0);
    if (mode == 0) {
        for (std::size_t row = static_cast<std::size_t>(current_row_) + 1U; row < lines_.size();
             ++row) {
            lines_[row].cells.clear();
            touch_row(row);
        }
    } else if (mode == 1) {
        const std::size_t end = std::min(static_cast<std::size_t>(current_row_), lines_.size());
        for (std::size_t row = 0U; row < end; ++row) {
            lines_[row].cells.clear();
            touch_row(row);
        }
    }
}

void TerminalOutputFilter::touch_row(std::size_t row) {
    if (row >= lines_.size()) {
        lines_.resize(row + 1U);
    }
    if (!lines_[row].touched) {
        lines_[row].touched = true;
        touched_rows_.push_back(row);
    }
}

TerminalOutputFilter::Line& TerminalOutputFilter::ensure_line(std::size_t row) {
    if (row >= lines_.size()) {
        lines_.resize(row + 1U);
    }
    return lines_[row];
}

void TerminalOutputFilter::clear_cells_range(Line* line, int start_col, int end_col) {
    if (line == nullptr) {
        return;
    }
    if (start_col < 0) {
        start_col = 0;
    }
    // Erasing never creates cells. In particular, a cursor moved far past the
    // stored text must not turn an erase request into an enormous allocation.
    end_col = std::min(end_col, static_cast<int>(line->cells.size()));
    if (end_col <= start_col) {
        return;
    }

    int clear_start = start_col;
    int clear_end = end_col;

    while (clear_start > 0 && clear_start < static_cast<int>(line->cells.size())
           && line->cells[static_cast<std::size_t>(clear_start)].continuation) {
        --clear_start;
    }

    bool expanded = true;
    while (expanded) {
        expanded = false;
        for (int col = clear_start; col < clear_end && col < static_cast<int>(line->cells.size());
             ++col) {
            const Cell& cell = line->cells[static_cast<std::size_t>(col)];
            if (cell.continuation) {
                int lead = col;
                while (lead > 0 && line->cells[static_cast<std::size_t>(lead)].continuation) {
                    --lead;
                }
                if (lead < clear_start) {
                    clear_start = lead;
                    expanded = true;
                }
                const Cell& lead_cell = line->cells[static_cast<std::size_t>(lead)];
                const int cell_end =
                    lead + static_cast<int>(lead_cell.width == 0U ? 1U : lead_cell.width);
                if (cell_end > clear_end) {
                    clear_end = cell_end;
                    expanded = true;
                }
            } else if (cell.has_text && cell.width > 1U) {
                const int cell_end = col + static_cast<int>(cell.width);
                if (cell_end > clear_end) {
                    clear_end = cell_end;
                    expanded = true;
                }
            }
        }
    }

    for (int col = clear_start; col < clear_end; ++col) {
        Cell& cell = line->cells[static_cast<std::size_t>(col)];
        cell.text.clear();
        cell.continuation = false;
        cell.explicit_space = false;
        cell.has_text = false;
        cell.width = 0U;
    }
}

std::string TerminalOutputFilter::serialize_row(std::size_t row) const {
    if (row >= lines_.size()) {
        return "";
    }

    const Line& line = lines_[row];
    std::string out;
    for (std::size_t i = 0; i < line.cells.size(); ++i) {
        const Cell& cell = line.cells[i];
        if (cell.continuation) {
            continue;
        }
        if (cell.has_text) {
            out += cell.text;
        } else if (cell.explicit_space) {
            out.push_back(' ');
        }
    }

    while (!out.empty() && out[out.size() - 1] == ' ') {
        out.erase(out.size() - 1);
    }
    return out;
}

void TerminalOutputFilter::queue_touched_rows(std::uint64_t now_ms) {
    if (touched_rows_.empty()) {
        return;
    }

    std::sort(touched_rows_.begin(), touched_rows_.end());
    touched_rows_.erase(
        std::unique(touched_rows_.begin(), touched_rows_.end()),
        touched_rows_.end()
    );

    for (std::size_t i = 0; i < touched_rows_.size(); ++i) {
        const std::size_t row = touched_rows_[i];
        if (row >= lines_.size()) {
            continue;
        }
        Line& line = lines_[row];
        PendingRow& pending = pending_rows_[row];
        if (pending.first_pending_at_ms == 0U) {
            pending.first_pending_at_ms = now_ms;
        }
        pending.last_changed_at_ms = now_ms;
        line.touched = false;
    }

    touched_rows_.clear();
}

bool TerminalOutputFilter::pending_row_due(const PendingRow& pending, std::uint64_t now_ms) const {
    if (pending.last_changed_at_ms == 0U || pending.first_pending_at_ms == 0U) {
        return true;
    }
    if (now_ms - pending.last_changed_at_ms >= static_cast<std::uint64_t>(debounce_ms_)) {
        return true;
    }
    return max_hold_ms_ > 0UL
           && now_ms - pending.first_pending_at_ms >= static_cast<std::uint64_t>(max_hold_ms_);
}

std::string TerminalOutputFilter::emit_rows(const std::vector<std::size_t>& rows) {
    if (rows.empty()) {
        return "";
    }

    std::string output;
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const std::size_t row = rows[i];
        if (row >= lines_.size()) {
            continue;
        }

        Line& line = lines_[row];
        const std::string current = serialize_row(row);

        if (closed_rows_.erase(row) != 0U) {
            if (has_open_row_) {
                if (open_row_ == row && current == open_row_text_) {
                    output.push_back('\n');
                } else {
                    output.push_back('\n');
                    output += current;
                    output.push_back('\n');
                }
            } else {
                output += current;
                output.push_back('\n');
            }

            has_open_row_ = false;
            open_row_text_.clear();
            line.touched = false;
            continue;
        }

        if (!line_has_nonspace_char(current)) {
            if (has_open_row_ && open_row_ == row) {
                output.push_back('\n');
                has_open_row_ = false;
                open_row_text_.clear();
            }
            line.touched = false;
            continue;
        }

        if (has_open_row_ && open_row_ == row) {
            if (current != open_row_text_) {
                output.push_back('\n');
                output += current;
                open_row_text_ = current;
            }
        } else {
            if (has_open_row_) {
                output.push_back('\n');
            }
            output += current;
            has_open_row_ = true;
            open_row_ = row;
            open_row_text_ = current;
        }

        line.touched = false;
    }

    return output;
}

std::string TerminalOutputFilter::emit_touched_rows() {
    if (touched_rows_.empty()) {
        return "";
    }

    std::sort(touched_rows_.begin(), touched_rows_.end());
    touched_rows_.erase(
        std::unique(touched_rows_.begin(), touched_rows_.end()),
        touched_rows_.end()
    );
    const std::string output = emit_rows(touched_rows_);
    touched_rows_.clear();
    return output;
}

std::string TerminalOutputFilter::emit_due_rows(std::uint64_t now_ms) {
    if (pending_rows_.empty()) {
        return "";
    }

    std::vector<std::size_t> due_rows;
    for (std::map<std::size_t, PendingRow>::const_iterator it = pending_rows_.begin();
         it != pending_rows_.end();
         ++it) {
        if (pending_row_due(it->second, now_ms)) {
            due_rows.push_back(it->first);
        }
    }
    if (due_rows.empty()) {
        return "";
    }

    const std::string output = emit_rows(due_rows);
    for (std::size_t i = 0U; i < due_rows.size(); ++i) {
        pending_rows_.erase(due_rows[i]);
    }
    return output;
}

std::string TerminalOutputFilter::emit_all_pending_rows() {
    if (!touched_rows_.empty()) {
        queue_touched_rows(platform::monotonic_ms());
    }
    if (pending_rows_.empty()) {
        return "";
    }

    std::vector<std::size_t> rows;
    rows.reserve(pending_rows_.size());
    for (std::map<std::size_t, PendingRow>::const_iterator it = pending_rows_.begin();
         it != pending_rows_.end();
         ++it) {
        rows.push_back(it->first);
    }
    const std::string output = emit_rows(rows);
    pending_rows_.clear();
    return output;
}

#ifdef REMOTE_EXEC_CPP_TESTING
std::string filter_terminal_output_for_test(
    TerminalOutputFilter* filter,
    const std::string& chunk
) {
    return filter->filter_chunk(chunk);
}

std::string filter_terminal_output_at_for_test(
    TerminalOutputFilter* filter,
    const std::string& chunk,
    std::uint64_t now_ms
) {
    return filter->filter_chunk_at(chunk, now_ms);
}

std::string flush_terminal_output_due_for_test(TerminalOutputFilter* filter, std::uint64_t now_ms) {
    return filter->flush_due_at(now_ms);
}

std::string drain_terminal_output_for_test(TerminalOutputFilter* filter) {
    return filter->drain_pending();
}

#endif
