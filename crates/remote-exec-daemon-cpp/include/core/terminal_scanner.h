#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "core/ansi_text.h"

// Incremental terminal syntax only. Consumers retain their own text/screen
// models and interpret CSI parameters when a complete sequence is returned.
class TerminalScanner {
public:
    enum class Token : std::uint8_t { None, Text, Control, Csi };
    // Oversized CSI sequences are discarded through their final byte so their
    // tail cannot be interpreted as text or as a truncated valid command.
    static const std::size_t MAX_CSI_BYTES = 256U;

    TerminalScanner() : state_(State::Ground) {}

    void reset() {
        state_ = State::Ground;
        parameters_.clear();
    }

    const std::string& parameters() const { return parameters_; }

    Token push(unsigned char byte) {
        // CAN/SUB cancel an incomplete sequence; ESC starts a new one outside
        // strings. Inside strings only ESC followed by '\\' is ST.
        if (byte == 0x18U || byte == 0x1aU) {
            reset();
            return Token::None;
        }
        switch (state_) {
        case State::Ground:
            if (byte == 0x1bU) {
                state_ = State::Escape;
                return Token::None;
            }
            return ansi_text::is_c0_or_del(byte) ? Token::Control : Token::Text;
        case State::Escape:
            if (byte == '[') {
                parameters_.clear();
                state_ = State::Csi;
            } else if (byte == ']') {
                state_ = State::Osc;
            } else if (ansi_text::is_string_control(byte)) {
                state_ = State::String;
            } else if (ansi_text::is_escape_intermediate(byte)) {
                state_ = State::EscapeIntermediate;
            } else if (byte != 0x1bU) {
                state_ = State::Ground;
            }
            return Token::None;
        case State::EscapeIntermediate:
            if (byte == 0x1bU)
                state_ = State::Escape;
            else if (byte >= 0x30U && byte <= 0x7eU)
                state_ = State::Ground;
            return Token::None;
        case State::Csi:
        case State::CsiDiscard:
            if (byte == 0x1bU) {
                parameters_.clear();
                state_ = State::Escape;
            } else if (ansi_text::is_csi_final(byte)) {
                const bool complete = state_ == State::Csi;
                state_ = State::Ground;
                return complete ? Token::Csi : Token::None;
            } else if (state_ == State::Csi
                       && (ansi_text::is_csi_parameter(byte)
                           || ansi_text::is_escape_intermediate(byte))) {
                if (parameters_.size() < MAX_CSI_BYTES) {
                    parameters_.push_back(static_cast<char>(byte));
                } else {
                    parameters_.clear();
                    state_ = State::CsiDiscard;
                }
            }
            return Token::None;
        case State::Osc:
            if (byte == 0x07U)
                state_ = State::Ground;
            else if (byte == 0x1bU)
                state_ = State::OscEscape;
            return Token::None;
        case State::OscEscape:
            if (byte == '\\' || byte == 0x07U)
                state_ = State::Ground;
            else if (byte != 0x1bU)
                state_ = State::Osc;
            return Token::None;
        case State::String:
            if (byte == 0x1bU)
                state_ = State::StringEscape;
            return Token::None;
        case State::StringEscape:
            if (byte == '\\')
                state_ = State::Ground;
            else if (byte != 0x1bU)
                state_ = State::String;
            return Token::None;
        }
        return Token::None;
    }

private:
    enum class State : std::uint8_t {
        Ground,
        Escape,
        EscapeIntermediate,
        Csi,
        CsiDiscard,
        Osc,
        OscEscape,
        String,
        StringEscape,
    };
    State state_;
    std::string parameters_;
};
