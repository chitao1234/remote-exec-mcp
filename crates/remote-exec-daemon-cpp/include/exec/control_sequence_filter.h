#pragma once

#include <string>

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
    enum class State {
        Ground,
        Escape,
        EscapeIntermediate,
        Csi,
        Osc,
        OscEscape,
        IgnoreString,
    };

    void process_byte(unsigned char byte);
    void flush_utf8();
    void emit_control(unsigned char byte);
    void dispatch_csi(char action);
    void pop_last_codepoint();

    State state_;
    std::string csi_buffer_;
    std::string utf8_pending_;
    std::string output_;
    std::string response_;
};

#ifdef REMOTE_EXEC_CPP_TESTING
ControlSequenceResult filter_control_sequence_for_test(
    ControlSequenceFilter* filter,
    const std::string& chunk
);
#endif
