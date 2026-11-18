#include "exec/winpty_output_filter.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "core/utf8_text.h"
#include "platform/platform.h"

namespace {
// The agent can revisit its console buffer, which may be taller than our
// requested PTY geometry when the application changes its window itself.
const std::size_t REVISIT_ROWS = 3000U;
const std::size_t MAX_CONSOLE_COLUMNS = 2500U;

bool parse_csi_params(const std::string& raw, std::vector<unsigned int>* params) {
    if (raw.empty())
        return true;
    std::size_t at = raw[0] == '?' ? 1U : 0U;
    unsigned int value = 0U;
    for (; at < raw.size(); ++at) {
        const auto byte = raw[at];
        if (byte == ';') {
            params->push_back(value);
            value = 0U;
        } else if (byte >= '0' && byte <= '9') {
            const auto digit = static_cast<unsigned int>(byte - '0');
            if (value > (std::numeric_limits<unsigned int>::max() - digit) / 10U)
                return false;
            value = value * 10U + digit;
        } else
            return false;
    }
    params->push_back(value);
    return true;
}
std::uint64_t saturating_add(std::uint64_t value, std::uint64_t amount) {
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    return value > maximum - amount ? maximum : value + amount;
}
bool line_has_nonspace_char(const std::string& text) {
    return text.find_first_not_of(' ') != std::string::npos;
}
} // namespace

WinptyOutputFilter::WinptyOutputFilter() : WinptyOutputFilter(0UL, 0UL) {
}
WinptyOutputFilter::WinptyOutputFilter(unsigned long debounce_ms, unsigned long max_hold_ms)
    : base_row_(0U), scanner_(), current_row_(0U), current_col_(0U), has_open_row_(false),
      open_row_(0U), debounce_ms_(debounce_ms), max_hold_ms_(max_hold_ms) {
}

std::string WinptyOutputFilter::filter_chunk(const std::string& chunk) {
    return filter_chunk_at(chunk, platform::monotonic_ms());
}

std::string WinptyOutputFilter::filter_chunk_at(const std::string& chunk, std::uint64_t now_ms) {
    std::string utf8_pending;
    utf8_pending.reserve(4U);
    for (const auto ch : chunk) {
        const auto byte = static_cast<unsigned char>(ch);
        const auto token = scanner_.push(byte);
        if (token == TerminalScanner::Token::Text) {
            utf8_pending.push_back(ch);
            const auto wanted =
                utf8_text::sequence_length(static_cast<unsigned char>(utf8_pending[0]));
            if (!wanted || utf8_pending.size() >= wanted) {
                emit_printable_codepoint(utf8_text::decode_codepoint(utf8_pending), utf8_pending);
                utf8_pending.clear();
            }
            continue;
        }
        if (!utf8_pending.empty()) {
            emit_printable_codepoint(utf8_text::decode_codepoint(utf8_pending), utf8_pending);
            utf8_pending.clear();
        }
        if (token == TerminalScanner::Token::Control)
            emit_control(byte);
        else if (token == TerminalScanner::Token::Csi)
            dispatch_csi(ch);
    }
    if (!utf8_pending.empty())
        emit_printable_codepoint(utf8_text::decode_codepoint(utf8_pending), utf8_pending);
    return flush_due_at(now_ms);
}
std::string WinptyOutputFilter::flush_due() {
    return flush_due_at(platform::monotonic_ms());
}
std::string WinptyOutputFilter::flush_due_at(std::uint64_t now_ms) {
    queue_touched_rows(now_ms);
    emit_pending_rows(now_ms, false);
    return take_emitted();
}
std::string WinptyOutputFilter::drain_pending() {
    scanner_.reset();
    emit_pending_rows(0U, true);
    has_open_row_ = false;
    open_row_text_.clear();
    return take_emitted();
}
std::string WinptyOutputFilter::take_emitted() {
    std::string result;
    result.swap(emitted_);
    return result;
}

void WinptyOutputFilter::emit_control(unsigned char byte) {
    switch (byte) {
    case '\r':
        current_col_ = 0U;
        break;
    case '\n': {
        if (has_open_row_ && open_row_ == current_row_)
            open_row_text_.clear();
        auto& line = ensure_line(current_row_);
        line.closed = line.touched = true;
        current_row_ = saturating_add(current_row_, 1U);
        current_col_ = 0U;
        break;
    }
    case '\t': {
        const auto count = 8U - current_col_ % 8U;
        for (std::size_t i = 0U; i < count; ++i)
            emit_printable_codepoint(' ', " ");
        break;
    }
    case 0x08U:
        if (current_col_)
            --current_col_;
        break;
    default:
        break;
    }
}
void WinptyOutputFilter::emit_printable_codepoint(unsigned int codepoint, const std::string& utf8) {
    write_cell_text(utf8, std::max(1U, utf8_text::display_width(codepoint)));
}
void WinptyOutputFilter::write_cell_text(const std::string& text, unsigned int width) {
    if (text.size() > 4U || current_col_ + width > MAX_CONSOLE_COLUMNS)
        return;
    const auto col = current_col_;
    auto& line = ensure_line(current_row_);
    clear_cells_range(&line, col, col + width);
    if (line.cells.size() < col + width)
        line.cells.resize(col + width);
    auto& cell = line.cells[col];
    cell = Cell();
    std::memcpy(cell.text, text.data(), text.size());
    cell.size = static_cast<unsigned char>(text.size());
    cell.width = static_cast<unsigned char>(width);
    for (unsigned int i = 1U; i < width; ++i) {
        line.cells[col + i] = Cell();
        line.cells[col + i].continuation = true;
    }
    line.touched = true;
    current_col_ += width;
}
void WinptyOutputFilter::dispatch_csi(char action) {
    std::vector<unsigned int> parsed;
    if (!parse_csi_params(scanner_.parameters(), &parsed))
        return;
    const auto first = parsed.empty() || !parsed[0] ? 1U : parsed[0];
    switch (action) {
    case 'A':
        current_row_ =
            std::max(base_row_, current_row_ - std::min(current_row_, std::uint64_t(first)));
        break;
    case 'B':
        if (first <= REVISIT_ROWS)
            current_row_ = saturating_add(current_row_, first);
        break;
    case 'C':
        current_col_ = std::min(
            MAX_CONSOLE_COLUMNS,
            current_col_ + std::min(MAX_CONSOLE_COLUMNS, std::size_t(first))
        );
        break;
    case 'D':
        current_col_ -= std::min(current_col_, std::size_t(first));
        break;
    case 'G':
        if (first <= MAX_CONSOLE_COLUMNS)
            current_col_ = first - 1U;
        break;
    case 'H':
    case 'f': {
        const auto row = first - 1U;
        const auto col = parsed.size() < 2U || !parsed[1] ? 0U : parsed[1] - 1U;
        if (row < REVISIT_ROWS && col < MAX_CONSOLE_COLUMNS) {
            current_row_ = std::max(base_row_, std::uint64_t(row));
            current_col_ = col;
        }
        break;
    }
    case 'J':
        clear_screen_from_cursor(parsed.empty() ? 0U : parsed[0]);
        break;
    case 'K':
        clear_line_from_cursor(parsed.empty() ? 0U : parsed[0]);
        break;
    default:
        break;
    }
}
void WinptyOutputFilter::clear_line_from_cursor(unsigned int mode) {
    const auto offset = current_row_ - base_row_;
    if (offset >= lines_.size())
        return;
    auto& line = lines_[static_cast<std::size_t>(offset)];
    if (mode == 2U)
        line.cells.clear();
    else if (mode == 1U)
        clear_cells_range(&line, 0U, current_col_ + 1U);
    else
        clear_cells_range(&line, current_col_, line.cells.size());
    line.touched = true;
}
void WinptyOutputFilter::clear_screen_from_cursor(unsigned int mode) {
    if (mode == 2U) {
        emit_pending_rows(0U, true);
        lines_.clear();
        base_row_ = current_row_ = 0U;
        current_col_ = 0U;
        has_open_row_ = false;
        open_row_text_.clear();
        return;
    }
    clear_line_from_cursor(mode == 1U ? 1U : 0U);
    for (std::size_t i = 0U; i < lines_.size(); ++i) {
        const auto row = base_row_ + i;
        if ((mode == 0U && row > current_row_) || (mode == 1U && row < current_row_)) {
            lines_[i].cells.clear();
            lines_[i].touched = true;
        }
    }
}
WinptyOutputFilter::Line& WinptyOutputFilter::ensure_line(std::uint64_t row) {
    if (row - base_row_ >= REVISIT_ROWS) {
        const auto base = row - (REVISIT_ROWS - 1U);
        while (base_row_ < base && !lines_.empty()) {
            if (lines_[0].touched || lines_[0].pending)
                emit_row(0U);
            lines_.pop_front();
            ++base_row_;
        }
        base_row_ = base;
    }
    const auto index = static_cast<std::size_t>(row - base_row_);
    if (lines_.size() <= index)
        lines_.resize(index + 1U);
    return lines_[index];
}
void WinptyOutputFilter::clear_cells_range(Line* line, std::size_t start, std::size_t end) {
    end = std::min(end, line->cells.size());
    if (start >= end)
        return;
    while (start && line->cells[start].continuation)
        --start;
    for (auto col = start; col < end; ++col)
        end = std::min(line->cells.size(), std::max(end, col + line->cells[col].width));
    for (auto col = start; col < end; ++col)
        line->cells[col] = Cell();
}
void WinptyOutputFilter::emit_row(std::size_t index) {
    auto& line = lines_[index];
    std::string current;
    for (const auto& cell : line.cells)
        current.append(cell.text, cell.size);
    while (!current.empty() && current.back() == ' ')
        current.pop_back();
    const auto row = base_row_ + index;
    if (line.closed) {
        if (has_open_row_) {
            emitted_.push_back('\n');
            if (open_row_ != row || current != open_row_text_) {
                emitted_ += current;
                emitted_.push_back('\n');
            }
        } else {
            emitted_ += current;
            emitted_.push_back('\n');
        }
        has_open_row_ = false;
        open_row_text_.clear();
    } else if (line_has_nonspace_char(current)) {
        if (has_open_row_ && open_row_ == row) {
            if (current != open_row_text_) {
                emitted_.push_back('\n');
                emitted_ += current;
                open_row_text_ = current;
            }
        } else {
            if (has_open_row_)
                emitted_.push_back('\n');
            emitted_ += current;
            has_open_row_ = true;
            open_row_ = row;
            open_row_text_ = current;
        }
    } else if (has_open_row_ && open_row_ == row) {
        emitted_.push_back('\n');
        has_open_row_ = false;
        open_row_text_.clear();
    }
    line.touched = line.closed = line.pending = false;
}
void WinptyOutputFilter::queue_touched_rows(std::uint64_t now_ms) {
    for (auto& line : lines_) {
        if (!line.touched)
            continue;
        if (!line.pending)
            line.first_changed = now_ms;
        line.last_changed = now_ms;
        line.pending = true;
        line.touched = false;
    }
}
void WinptyOutputFilter::emit_pending_rows(std::uint64_t now_ms, bool all) {
    for (std::size_t i = 0U; i < lines_.size(); ++i) {
        const auto& line = lines_[i];
        if ((all && (line.pending || line.touched))
            || (line.pending
                && (!debounce_ms_
                    || (now_ms >= line.last_changed && now_ms - line.last_changed >= debounce_ms_)
                    || (max_hold_ms_
                        && (now_ms >= line.first_changed
                            && now_ms - line.first_changed >= max_hold_ms_)))))
            emit_row(i);
    }
}
std::uint64_t WinptyOutputFilter::next_deadline_ms() const {
    std::uint64_t deadline = 0U;
    for (const auto& line : lines_) {
        if (!line.pending)
            continue;
        auto due = saturating_add(line.last_changed, debounce_ms_);
        if (max_hold_ms_)
            due = std::min(due, saturating_add(line.first_changed, max_hold_ms_));
        if (!deadline || due < deadline)
            deadline = due;
    }
    return deadline;
}

#ifdef REMOTE_EXEC_CPP_TESTING
std::string filter_winpty_output_for_test(WinptyOutputFilter* filter, const std::string& chunk) {
    return filter->filter_chunk(chunk);
}

std::string filter_winpty_output_at_for_test(
    WinptyOutputFilter* filter,
    const std::string& chunk,
    std::uint64_t now_ms
) {
    return filter->filter_chunk_at(chunk, now_ms);
}

std::string flush_winpty_output_due_for_test(WinptyOutputFilter* filter, std::uint64_t now_ms) {
    return filter->flush_due_at(now_ms);
}

std::string drain_winpty_output_for_test(WinptyOutputFilter* filter) {
    return filter->drain_pending();
}

#endif
