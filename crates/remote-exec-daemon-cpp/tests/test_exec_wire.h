#pragma once

#include "generated/wire_codecs.h"

namespace test_exec {

inline remote_exec::wire::SourceTerminal terminal(
    std::uint64_t offset,
    int code = 0,
    std::uint64_t wall_time_ms = 1U
) {
    remote_exec::wire::SourceTerminal value;
    value.final_offset = offset;
    value.outcome =
        remote_exec::wire::SourceOutcome::exited(remote_exec::wire::ProcessExit::code(code));
    value.wall_time_ms = wall_time_ms;
    return value;
}

inline remote_exec::wire::TranscriptSeal seal(std::uint64_t offset, int code = 0) {
    remote_exec::wire::TranscriptSeal value;
    value.completion = remote_exec::wire::BrokerCompletion::captured(terminal(offset, code));
    value.captured_through = offset;
    return value;
}

} // namespace test_exec
