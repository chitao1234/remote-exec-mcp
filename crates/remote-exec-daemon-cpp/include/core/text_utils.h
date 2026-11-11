#pragma once

#include <string>

bool is_http_token_char(char ch);
std::string trim_ascii(const std::string& raw);
std::string lowercase_ascii(std::string value);

// Stateful canonical text normalization for decoded non-tty output.
class CanonicalTextFilter {
public:
    CanonicalTextFilter();

    std::string push(const std::string& chunk);
    std::string finish();

private:
    enum class State {
        Ground,
        Escape,
        Csi,
        Osc,
        OscEscape,
    };

    void push_byte(unsigned char byte, std::string& output);
    void flush_pending_cr(std::string& output);
    void emit_codepoint(std::string& output);

    State state_;
    bool pending_cr_;
    std::string utf8_pending_;
};
