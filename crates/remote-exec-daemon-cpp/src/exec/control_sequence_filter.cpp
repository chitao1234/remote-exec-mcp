#include "exec/control_sequence_filter.h"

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
    : scanner_(), utf8_pending_(), output_(), response_() {
}

ControlSequenceResult ControlSequenceFilter::filter_chunk(const std::string& chunk) {
    for (std::string::const_iterator it = chunk.begin(); it != chunk.end(); ++it) {
        const unsigned char byte = static_cast<unsigned char>(*it);
        const TerminalScanner::Token token = scanner_.push(byte);
        if (token == TerminalScanner::Token::Text) {
            utf8_pending_.push_back(static_cast<char>(byte));
            const unsigned char first = static_cast<unsigned char>(utf8_pending_[0]);
            const std::size_t expected = utf8_text::sequence_length(first);
            if (expected == 1U || (expected > 1U && utf8_pending_.size() >= expected)) {
                flush_utf8();
            }
            continue;
        }

        flush_utf8();
        if (token == TerminalScanner::Token::Control)
            emit_control(byte);
        else if (token == TerminalScanner::Token::Csi)
            dispatch_csi(static_cast<char>(byte));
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
    const std::size_t param = first_csi_param(scanner_.parameters());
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
