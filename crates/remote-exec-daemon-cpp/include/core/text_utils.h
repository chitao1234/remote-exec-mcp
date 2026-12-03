#pragma once

#include <cstdint>
#include <string>

std::string trim_ascii(const std::string& raw);
std::string lowercase_ascii(std::string value);

// Stateful canonical text normalization for decoded non-tty output.
class CanonicalTextFilter {
public:
    CanonicalTextFilter();

    std::string push(const std::string& chunk);
    std::string push(std::string&& chunk);
    std::string finish();

private:
    enum class State : std::uint8_t {
        Ground,
        Escape,
        Csi,
        Osc,
        OscEscape,
    };

    template <class Output> void push_byte(unsigned char byte, Output& output);
    template <class Output> void flush_pending_cr(Output& output);
    template <class Output> void emit_codepoint(Output& output);

    State state_;
    bool pending_cr_;
    std::string utf8_pending_;
};
