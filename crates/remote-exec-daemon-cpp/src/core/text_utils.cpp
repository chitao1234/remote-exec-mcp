#include <algorithm>
#include <cctype>
#include <string>
#include <utility>

#include "core/ansi_text.h"
#include "core/text_utils.h"

std::string trim_ascii(const std::string& raw) {
    static const char* const whitespace = " \t\r\n";
    const std::size_t start = raw.find_first_not_of(whitespace);
    if (start == std::string::npos) {
        return "";
    }
    const std::size_t end = raw.find_last_not_of(whitespace);
    return raw.substr(start, end - start + 1);
}

std::string lowercase_ascii(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

CanonicalTextFilter::CanonicalTextFilter()
    : state_(State::Ground), pending_cr_(false), utf8_pending_() {
}

namespace {

struct InPlaceText {
    explicit InPlaceText(std::string& text) : text(text), written(0U) {}

    void push_back(char byte) { text[written++] = byte; }
    void append(const std::string& bytes) {
        for (const char byte : bytes)
            push_back(byte);
    }

    std::string& text;
    std::size_t written;
};

} // namespace

std::string CanonicalTextFilter::push(const std::string& chunk) {
    std::string output;
    output.reserve(chunk.size());
    for (std::string::const_iterator it = chunk.begin(); it != chunk.end(); ++it) {
        push_byte(static_cast<unsigned char>(*it), output);
    }
    return output;
}

std::string CanonicalTextFilter::push(std::string&& chunk) {
    // Bytes carried from an earlier call can make the output lead the input.
    // Without that prefix, every emitted byte has already been consumed.
    if (pending_cr_ || !utf8_pending_.empty())
        return push(chunk);
    InPlaceText output(chunk);
    for (const char byte : chunk)
        push_byte(static_cast<unsigned char>(byte), output);
    chunk.resize(output.written);
    return std::move(chunk);
}

std::string CanonicalTextFilter::finish() {
    std::string output;
    flush_pending_cr(output);
    state_ = State::Ground;
    utf8_pending_.clear();
    return output;
}

template <class Output> void CanonicalTextFilter::flush_pending_cr(Output& output) {
    if (pending_cr_) {
        output.push_back('\n');
        pending_cr_ = false;
    }
}

template <class Output> void CanonicalTextFilter::emit_codepoint(Output& output) {
    if (utf8_pending_.size() == 2U && static_cast<unsigned char>(utf8_pending_[0]) == 0xC2U
        && static_cast<unsigned char>(utf8_pending_[1]) >= 0x80U
        && static_cast<unsigned char>(utf8_pending_[1]) <= 0x9FU) {
        utf8_pending_.clear();
        return;
    }
    output.append(utf8_pending_);
    utf8_pending_.clear();
}

template <class Output> void CanonicalTextFilter::push_byte(unsigned char byte, Output& output) {
    if (state_ == State::Ground) {
        if (!utf8_pending_.empty()) {
            utf8_pending_.push_back(static_cast<char>(byte));
            const unsigned char first = static_cast<unsigned char>(utf8_pending_[0]);
            std::size_t expected = 1U;
            if ((first & 0xE0U) == 0xC0U) {
                expected = 2U;
            } else if ((first & 0xF0U) == 0xE0U) {
                expected = 3U;
            } else if ((first & 0xF8U) == 0xF0U) {
                expected = 4U;
            }
            if (expected == 1U || utf8_pending_.size() >= expected) {
                emit_codepoint(output);
            }
            return;
        }
        if (byte >= 0x80U) {
            if ((byte & 0xE0U) == 0xC0U || (byte & 0xF0U) == 0xE0U || (byte & 0xF8U) == 0xF0U) {
                flush_pending_cr(output);
                utf8_pending_.push_back(static_cast<char>(byte));
            } else {
                flush_pending_cr(output);
                output.push_back(static_cast<char>(byte));
            }
            return;
        }
    }

    if (state_ == State::Ground) {
        if (byte == 0x1BU) {
            flush_pending_cr(output);
            state_ = State::Escape;
            return;
        }
        if (byte == '\r') {
            pending_cr_ = true;
            return;
        }
        if (byte == '\n') {
            pending_cr_ = false;
            output.push_back('\n');
            return;
        }
        if (byte == '\t') {
            flush_pending_cr(output);
            output.push_back('\t');
            return;
        }
        if (byte < 0x20U || byte == 0x7FU) {
            flush_pending_cr(output);
            return;
        }
        flush_pending_cr(output);
        output.push_back(static_cast<char>(byte));
        return;
    }

    switch (state_) {
    case State::Escape:
        if (byte == '[') {
            state_ = State::Csi;
        } else if (byte == ']') {
            state_ = State::Osc;
        } else if (byte == 0x1BU) {
            state_ = State::Escape;
        } else {
            state_ = State::Ground;
        }
        return;
    case State::Csi:
        if (ansi_text::is_csi_final(byte)) {
            state_ = State::Ground;
        }
        return;
    case State::Osc:
        if (byte == 0x07U) {
            state_ = State::Ground;
        } else if (byte == 0x1BU) {
            state_ = State::OscEscape;
        }
        return;
    case State::OscEscape:
        state_ = byte == '\\' ? State::Ground : State::Osc;
        return;
    case State::Ground:
        return;
    }
}
