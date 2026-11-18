#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "core/terminal_scanner.h"

// Screen-model output filter for the Windows winpty path. POSIX and other tty
// sessions use ControlSequenceFilter in control_sequence_filter.h.
class WinptyOutputFilter {
public:
    WinptyOutputFilter();
    WinptyOutputFilter(unsigned long debounce_ms, unsigned long max_hold_ms);

    std::string filter_chunk(const std::string& chunk);
    std::string filter_chunk_at(const std::string& chunk, std::uint64_t now_ms);
    std::string flush_due();
    std::string flush_due_at(std::uint64_t now_ms);
    std::string drain_pending();
    std::uint64_t next_deadline_ms() const;

private:
    struct Cell {
        Cell() : size(0U), width(0U), continuation(false) {}
        char text[4];
        unsigned char size;
        unsigned char width;
        bool continuation;
    };

    struct Line {
        Line()
            : touched(false), closed(false), pending(false), first_changed(0U), last_changed(0U) {}
        std::vector<Cell> cells;
        bool touched;
        bool closed;
        bool pending;
        std::uint64_t first_changed;
        std::uint64_t last_changed;
    };

    void emit_control(unsigned char byte);
    void emit_printable_codepoint(unsigned int codepoint, const std::string& utf8);
    void write_cell_text(const std::string& text, unsigned int width);
    void dispatch_csi(char action);
    void clear_line_from_cursor(unsigned int mode);
    void clear_screen_from_cursor(unsigned int mode);
    Line& ensure_line(std::uint64_t row);
    void clear_cells_range(Line* line, std::size_t start_col, std::size_t end_col);
    void emit_row(std::size_t index);
    void queue_touched_rows(std::uint64_t now_ms);
    void emit_pending_rows(std::uint64_t now_ms, bool all);
    std::string take_emitted();

    std::deque<Line> lines_;
    std::uint64_t base_row_;
    std::string emitted_;

    TerminalScanner scanner_;
    std::uint64_t current_row_;
    std::size_t current_col_;
    bool has_open_row_;
    std::uint64_t open_row_;
    std::string open_row_text_;
    unsigned long debounce_ms_;
    unsigned long max_hold_ms_;
#ifdef REMOTE_EXEC_CPP_TESTING
public:
    std::size_t retained_rows_for_test() const { return lines_.size(); }
    std::size_t retained_cells_for_test() const {
        std::size_t count = 0U;
        for (const auto& line : lines_)
            count += line.cells.size();
        return count;
    }
#endif
};

#ifdef REMOTE_EXEC_CPP_TESTING
std::string filter_winpty_output_for_test(WinptyOutputFilter* filter, const std::string& chunk);
std::string filter_winpty_output_at_for_test(
    WinptyOutputFilter* filter,
    const std::string& chunk,
    std::uint64_t now_ms
);
std::string flush_winpty_output_due_for_test(WinptyOutputFilter* filter, std::uint64_t now_ms);
std::string drain_winpty_output_for_test(WinptyOutputFilter* filter);
#endif
