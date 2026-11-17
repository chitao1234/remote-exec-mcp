#pragma once

#include <string>

#include "core/terminal_scanner.h"

// Output of one terminal-filter pass. `response` contains terminal replies
// such as device-status or cursor-position answers.
struct ControlSequenceResult {
    ControlSequenceResult() : output(), response() {}

    std::string output;
    std::string response;
};

// Strips terminal control sequences while preserving printable text and the
// common text controls. This is the portable filter used for POSIX tty output;
// winpty sessions use the screen-model filter in winpty_output_filter.h.
class ControlSequenceFilter {
public:
    ControlSequenceFilter();

    ControlSequenceResult filter_chunk(const std::string& chunk);
    std::string flush_due() const;
    std::string drain_pending();

private:
    void flush_utf8();
    void emit_control(unsigned char byte);
    void dispatch_csi(char action);
    void pop_last_codepoint();

    TerminalScanner scanner_;
    std::string utf8_pending_;
    std::string output_;
    std::string response_;
};
