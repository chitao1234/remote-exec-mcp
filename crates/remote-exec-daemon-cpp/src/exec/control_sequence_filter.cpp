#include "exec/control_sequence_filter.h"

#include "core/ansi_text.h"
#include "core/utf8_text.h"

namespace {

std::size_t first_csi_param(const std::string& params) {
    std::size_t index = 0U;
    while (index < params.size()
           && (params[index] == '?' || params[index] == '>' || params[index] == '=')) {
        ++index;
    }
    unsigned int value = 0U;
    const unsigned int maximum = 65535U;
    while (index < params.size() && params[index] >= '0' && params[index] <= '9') {
        const unsigned int digit = static_cast<unsigned int>(params[index] - '0');
        if (value > (maximum - digit) / 10U) {
            return maximum;
        }
        value = value * 10U + digit;
        ++index;
    }
    return value;
}

} // namespace

ControlSequenceFilter::ControlSequenceFilter()
    : state_(State::Ground), csi_buffer_(), utf8_pending_(), output_(), response_() {
}

ControlSequenceResult ControlSequenceFilter::filter_chunk(const std::string& chunk) {
    for (std::string::const_iterator it = chunk.begin(); it != chunk.end(); ++it) {
        const unsigned char byte = static_cast<unsigned char>(*it);
        if (state_ == State::Ground && byte != 0x1BU && !ansi_text::is_c0_or_del(byte)) {
            utf8_pending_.push_back(static_cast<char>(byte));
            const unsigned char first = static_cast<unsigned char>(utf8_pending_[0]);
            const std::size_t expected = utf8_text::sequence_length(first);
            if (expected == 1U || (expected > 1U && utf8_pending_.size() >= expected)) {
                flush_utf8();
            }
            continue;
        }

        flush_utf8();
        process_byte(byte);
    }

    ControlSequenceResult result;
    result.output.swap(output_);
    result.response.swap(response_);
    return result;
}

std::string ControlSequenceFilter::flush_due() const {
    return std::string();
}

std::string ControlSequenceFilter::drain_pending() {
    utf8_pending_.clear();
    std::string output;
    output.swap(output_);
    response_.clear();
    return output;
}

void ControlSequenceFilter::flush_utf8() {
    if (utf8_pending_.empty()) {
        return;
    }
    const std::size_t expected =
        utf8_text::sequence_length(static_cast<unsigned char>(utf8_pending_[0]));
    if (expected == 1U || (expected > 1U && utf8_pending_.size() >= expected)) {
        output_ += utf8_pending_;
    } else {
        output_ += utf8_text::replacement();
    }
    utf8_pending_.clear();
}

void ControlSequenceFilter::process_byte(unsigned char byte) {
    switch (state_) {
    case State::Ground:
        if (byte == 0x1BU) {
            state_ = State::Escape;
            return;
        }
        if (ansi_text::is_c0_or_del(byte)) {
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
            state_ = State::Osc;
            return;
        }
        if (ansi_text::is_string_control(byte)) {
            state_ = State::IgnoreString;
            return;
        }
        if (ansi_text::is_escape_intermediate(byte)) {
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
        if (ansi_text::is_csi_final(byte)) {
            dispatch_csi(static_cast<char>(byte));
            state_ = State::Ground;
            csi_buffer_.clear();
            return;
        }
        if (ansi_text::is_csi_parameter(byte) || (byte >= 0x20U && byte <= 0x2FU)) {
            csi_buffer_.push_back(static_cast<char>(byte));
        }
        return;
    case State::Osc:
        if (byte == 0x07U) {
            state_ = State::Ground;
            return;
        }
        if (byte == 0x1BU) {
            state_ = State::OscEscape;
        }
        return;
    case State::OscEscape:
        state_ = byte == '\\' ? State::Ground : State::Osc;
        return;
    case State::IgnoreString:
        if (ansi_text::ends_string(byte)) {
            state_ = State::Ground;
        }
        return;
    }
}

void ControlSequenceFilter::emit_control(unsigned char byte) {
    switch (byte) {
    case '\r':
        output_.push_back('\r');
        return;
    case '\n':
        output_.push_back('\n');
        return;
    case '\t':
        output_.push_back('\t');
        return;
    case 0x08U:
        pop_last_codepoint();
        return;
    default:
        return;
    }
}

void ControlSequenceFilter::dispatch_csi(char action) {
    if (action != 'n') {
        return;
    }
    const std::size_t param = first_csi_param(csi_buffer_);
    if (param == 5U) {
        response_ += "\x1b[0n";
    } else if (param == 6U) {
        response_ += "\x1b[1;1R";
    }
}

void ControlSequenceFilter::pop_last_codepoint() {
    if (output_.empty()) {
        return;
    }
    std::size_t index = output_.size() - 1U;
    while (index > 0U
           && utf8_text::is_continuation_byte(static_cast<unsigned char>(output_[index]))) {
        --index;
    }
    output_.erase(index);
}

#ifdef REMOTE_EXEC_CPP_TESTING
ControlSequenceResult filter_control_sequence_for_test(
    ControlSequenceFilter* filter,
    const std::string& chunk
) {
    return filter->filter_chunk(chunk);
}
#endif
