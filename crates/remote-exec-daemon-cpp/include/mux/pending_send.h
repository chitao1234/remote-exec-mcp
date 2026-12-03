#pragma once

#include <cstdint>
#include <utility>

#include "core/owned_bytes.h"
#include "core/stream.h"

// Business owners retain rejected output; Accepted moves it into the connection.
// FIN is a real item even when its byte sequence is empty.
struct PendingSend {
    PendingSend(OwnedBytes bytes, bool finish) : bytes(std::move(bytes)), finish(finish) {}
    OwnedBytes bytes;
    bool finish;
};

enum class PendingDrain : std::uint8_t { Empty, Backpressured, Closed, TerminalAccepted };

// Frames may extend PendingSend with metadata committed only after admission.
// Commit may update that metadata's owner, but must not destroy the queue owner.
template <typename Queue, typename Send, typename Commit>
PendingDrain drain_pending(Queue& queue, const Send& send, const Commit& commit) {
    while (!queue.empty()) {
        auto& frame = queue.front();
        const auto result = send(frame.bytes, frame.finish);
        if (result == MuxSendResult::Backpressured)
            return PendingDrain::Backpressured;
        if (result == MuxSendResult::Closed)
            return PendingDrain::Closed;
        auto accepted = std::move(frame);
        queue.pop_front();
        commit(accepted);
        if (accepted.finish)
            return PendingDrain::TerminalAccepted;
    }
    return PendingDrain::Empty;
}

struct IgnoreSendCommit {
    template <typename Frame> void operator()(const Frame&) const {}
};

template <typename Queue, typename Send>
PendingDrain drain_pending(Queue& queue, const Send& send) {
    return drain_pending(queue, send, IgnoreSendCommit());
}

inline bool source_can_advance(bool pending_empty, bool active_work, std::size_t queued_bytes) {
    return pending_empty && !active_work && queued_bytes == 0U;
}
