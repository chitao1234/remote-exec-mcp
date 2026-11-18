#include "mux/mux_session.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <stdexcept>
#include <utility>

#include "core/blocking_pool.h"
#include "mux/envelope.h"
#include "mux/mux_session_io.h"

using namespace mux_session_detail;

namespace {
using remote_exec::contract::MessageKind;

struct TranscriptFrame {
    std::vector<std::uint8_t> bytes;
    bool finish;
};

struct TranscriptJob {
    MessageKind kind;
    std::uint16_t minor;
    std::vector<std::uint8_t> body;
    std::uint64_t append_from = 0U;
    std::deque<TranscriptFrame> output;

    void frame(const EncodedMessage& message, bool finish = false) {
        const auto encoded = message.envelope(minor);
        if (encoded.empty())
            throw std::runtime_error("transcript result exceeds the envelope limit");
        output.push_back({encoded, finish});
    }
    template <MessageKind Kind>
    void typed(
        const typename remote_exec::contract::MessageTraits<Kind>::Payload& value,
        bool finish = false
    ) {
        frame(encode_message<Kind>(value, minor), finish);
    }
    void error(
        const std::string& code,
        const std::string& message,
        remote_exec::contract::ErrorKind kind = remote_exec::contract::ErrorKind::Internal,
        bool retryable = false
    ) {
        output.clear();
        remote_exec::wire::Error error;
        error.kind = remote_exec::contract::error_kind_name(kind);
        error.code = code;
        error.message = message;
        error.retryable = retryable;
        if (code == "transfer_limit_exceeded") {
            error.quota.has = true;
            error.quota.value.scope = "broker";
            error.quota.value.resource = "transcript_bytes";
        }
        typed<MessageKind::Error>(error, true);
    }
};

} // namespace

struct TranscriptSinkState {
    enum class Stage { Reading, Queued, Running, Sending };
    std::string session_id;
    std::vector<std::uint8_t> input;
    std::shared_ptr<remote_exec::wire::TranscriptAppendHeader> append;
    std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<TranscriptJob> job;
    Stage stage = Stage::Reading;
    bool peer_fin_received = false;
};

void MuxSession::dispatch_transcript_open(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body
) {
    streams_.erase(stream_id);
    if (!options_.transcript_store || !options_.pool || !options_.loop) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "transcript worker is unavailable",
            true
        );
        return;
    }
    const auto state = std::make_shared<TranscriptSinkState>();
    transcript_sinks_[stream_id] = state;
    remote_exec::wire::TranscriptOpen open;
    std::string error;
    if (!decode_message<MessageKind::TranscriptOpen>(body, &open, protocol_minor_, &error)
        || open.public_session_id.empty()) {
        fail_transcript(
            stream_id,
            "bad_request",
            "invalid TranscriptOpen body",
            remote_exec::contract::ErrorKind::InvalidInput,
            false
        );
        return;
    }
    state->session_id = open.public_session_id;
    submit_transcript(stream_id, MessageKind::TranscriptOpen, body);
}

void MuxSession::submit_transcript(
    std::uint32_t stream_id,
    MessageKind kind,
    const std::vector<std::uint8_t>& body
) {
    const auto found = transcript_sinks_.find(stream_id);
    if (found == transcript_sinks_.end())
        return;
    const auto state = found->second;
    if (state->stage == TranscriptSinkState::Stage::Reading) {
        state->job = std::make_shared<TranscriptJob>();
        state->job->kind = kind;
        state->job->minor = protocol_minor_;
        state->job->body = body;
        if (state->append) {
            state->job->append_from = state->append->from_offset;
            state->append.reset();
        }
        state->stage = TranscriptSinkState::Stage::Queued;
    }
    if (state->stage != TranscriptSinkState::Stage::Queued)
        return;
    const auto lease = options_.connection_lease;
    const auto cancelled = state->cancelled;
    const auto active = [lease, cancelled]() {
        return !cancelled->load() && lease && lease->valid.load() && !lease->owner->expired.load();
    };
    if (closed_ || !active() || !options_.pool->accepting()) {
        drop_transcript_sink(stream_id);
        if (!closed_ && options_.reset)
            options_.reset(stream_id);
        return;
    }
    const auto job = state->job;
    const auto store = options_.transcript_store;
    const auto ownership = options_.ownership;
    const auto broker = options_.broker_owner;
    const auto id = state->session_id;
    EventLoop* const loop = options_.loop;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    state->stage = TranscriptSinkState::Stage::Running;
    const bool posted =
        options_.pool->post([job, store, ownership, broker, id, active, loop, weak, stream_id]() {
            try {
                const auto reconcile =
                    [ownership](const std::vector<TranscriptRotation>& rotations) {
                        if (!ownership)
                            return;
                        // Claims and accounting for an archive run under its
                        // own operation lock. Replacement claims for this ID
                        // wait for reconciliation; unrelated archives proceed.
                        // The ledger never acquires archive locks in reverse.
                        for (const auto& rotation : rotations) {
                            const auto token = ownership->transcript_token(rotation.session_id);
                            if (rotation.removed)
                                ownership->release_transcript(rotation.session_id, token);
                            else
                                ownership->subtract_transcript_bytes_for_session(
                                    rotation.session_id,
                                    rotation.freed_bytes,
                                    token
                                );
                        }
                    };
                const bool ran =
                    store->perform(id, active, reconcile, [&](TranscriptStore::Locked& locked) {
                        std::string error;
                        if (job->kind == MessageKind::TranscriptOpen) {
                            if (ownership && !ownership->check_transcript(broker, id, &error)) {
                                job->error(
                                    "unauthorized",
                                    error,
                                    remote_exec::contract::ErrorKind::PermissionDenied
                                );
                                return;
                            }
                            TranscriptOpenResult opened;
                            if (!locked.open_session(id, &opened, &error)) {
                                job->error("internal_error", error);
                                return;
                            }
                            if (ownership && !ownership->claim_transcript(broker, id, &error)) {
                                job->error(
                                    "unauthorized",
                                    error,
                                    remote_exec::contract::ErrorKind::PermissionDenied
                                );
                                return;
                            }
                            remote_exec::wire::TranscriptOpenResult value;
                            value.path = opened.path;
                            value.received_offset = opened.received_offset;
                            value.total_bytes = opened.total_bytes;
                            value.earliest_offset = opened.earliest_offset;
                            if (opened.seal) {
                                value.seal.has = true;
                                value.seal.value = *opened.seal;
                            }
                            job->typed<MessageKind::TranscriptOpenResult>(value);
                            return;
                        }
                        if (job->kind == MessageKind::RawData) {
                            std::uint64_t earliest = 0U, total = 0U;
                            if (!locked.offsets(id, &earliest, &total, &error)) {
                                job->error("internal_error", error);
                                return;
                            }
                            const auto end =
                                job->append_from + static_cast<std::uint64_t>(job->body.size());
                            const auto delta = end > total ? end - total : 0U;
                            if (ownership) {
                                const auto current = ownership->transcript_bytes_for_session(id);
                                const auto max = ownership->max_transcript_bytes_per_broker();
                                if (delta > max) {
                                    job->error(
                                        "transfer_limit_exceeded",
                                        "broker transcript byte quota is exhausted",
                                        remote_exec::contract::ErrorKind::ResourceExhausted
                                    );
                                    return;
                                }
                                if (current <= max && delta > max - current) {
                                    std::uint64_t freed = 0U;
                                    const bool rotated = locked.rotate_for_quota(
                                        id,
                                        current + delta - max,
                                        &freed,
                                        &error
                                    );
                                    if (!rotated) {
                                        job->error("internal_error", error);
                                        return;
                                    }
                                }
                                if (!ownership->add_transcript_bytes(broker, id, delta, &error)) {
                                    job->error(
                                        "transfer_limit_exceeded",
                                        error,
                                        remote_exec::contract::ErrorKind::ResourceExhausted
                                    );
                                    return;
                                }
                            }
                            if (!locked.append(
                                    id,
                                    job->append_from,
                                    bytes_to_string(job->body),
                                    nullptr,
                                    &error
                                )) {
                                if (ownership) {
                                    std::uint64_t after = total;
                                    (void)locked.offsets(id, &earliest, &after, nullptr);
                                    const auto written =
                                        std::min(delta, after > total ? after - total : 0U);
                                    ownership->subtract_transcript_bytes(
                                        broker->token,
                                        id,
                                        delta - written
                                    );
                                }
                                job->error("internal_error", error);
                                return;
                            }
                        } else {
                            if (job->kind == MessageKind::ExecGap) {
                                remote_exec::wire::GapInfo gap;
                                if (!decode_message<MessageKind::ExecGap>(
                                        job->kind,
                                        job->body,
                                        &gap,
                                        job->minor,
                                        &error
                                    )) {
                                    job->error(
                                        "bad_request",
                                        "invalid transcript gap",
                                        remote_exec::contract::ErrorKind::InvalidInput
                                    );
                                    return;
                                }
                                const char* reason;
                                switch (gap.reason) {
                                case remote_exec::wire::GapReason::ReplayOverflow:
                                    reason = "replay_overflow";
                                    break;
                                case remote_exec::wire::GapReason::SinkOutage:
                                    reason = "sink_outage";
                                    break;
                                case remote_exec::wire::GapReason::TranscriptTrim:
                                    reason = "transcript_trim";
                                    break;
                                default:
                                    throw std::logic_error("invalid gap reason");
                                }
                                if (!locked.record_gap(
                                        id,
                                        gap.from_offset,
                                        gap.to_offset,
                                        reason,
                                        &error
                                    )) {
                                    job->error("internal_error", error);
                                    return;
                                }
                            } else if (job->kind == MessageKind::TranscriptRead) {
                                remote_exec::wire::TranscriptRead read;
                                if (!decode_message<MessageKind::TranscriptRead>(
                                        job->kind,
                                        job->body,
                                        &read,
                                        job->minor,
                                        &error
                                    )) {
                                    job->error(
                                        "bad_request",
                                        "invalid transcript read",
                                        remote_exec::contract::ErrorKind::InvalidInput
                                    );
                                    return;
                                }
                                std::string bytes;
                                std::uint64_t earliest = 0U;
                                remote_exec::wire::TranscriptReadResult value;
                                if (!locked.read(
                                        id,
                                        read.from_offset,
                                        static_cast<std::size_t>(
                                            std::min<std::uint64_t>(read.max_bytes, 64U * 1024U)
                                        ),
                                        &bytes,
                                        &value.from_offset,
                                        &value.total_bytes,
                                        &earliest,
                                        &error,
                                        &value.file_offset
                                    )) {
                                    job->error("internal_error", error);
                                    return;
                                }
                                value.length = bytes.size();
                                job->typed<MessageKind::TranscriptReadResult>(value);
                                job->frame(EncodedMessage::raw_data(string_to_bytes(bytes)));
                                return;
                            } else if (job->kind == MessageKind::TranscriptSeal) {
                                remote_exec::wire::TranscriptSeal seal;
                                if (!decode_message<MessageKind::TranscriptSeal>(
                                        job->kind,
                                        job->body,
                                        &seal,
                                        job->minor,
                                        &error
                                    )) {
                                    job->error(
                                        "bad_request",
                                        "invalid transcript seal",
                                        remote_exec::contract::ErrorKind::InvalidInput
                                    );
                                    return;
                                }
                                if (!locked.seal(id, seal, &error)) {
                                    job->error("internal_error", error);
                                    return;
                                }
                                job->typed<MessageKind::TranscriptSealed>(
                                    remote_exec::wire::TranscriptSealed(),
                                    true
                                );
                                return;
                            } else {
                                job->error(
                                    "bad_request",
                                    "unexpected transcript sink message",
                                    remote_exec::contract::ErrorKind::InvalidInput
                                );
                                return;
                            }
                        }
                        std::uint64_t earliest = 0U;
                        remote_exec::wire::TranscriptAck ack;
                        if (!locked.offsets(id, &earliest, &ack.through_offset, &error)) {
                            job->error("internal_error", error);
                            return;
                        }
                        job->typed<MessageKind::TranscriptAck>(ack);
                    });
                if (!ran)
                    return;
            } catch (const std::exception& error) {
                job->error("internal_error", error.what());
            } catch (...) {
                job->error("internal_error", "transcript operation failed");
            }
            loop->post([weak, job, active, stream_id]() {
                const auto self = weak.lock();
                if (!self || self->closed_)
                    return;
                const auto found = self->transcript_sinks_.find(stream_id);
                if (found == self->transcript_sinks_.end() || found->second->job != job)
                    return;
                if (!active()) {
                    self->drop_transcript_sink(stream_id);
                    return;
                }
                found->second->stage = TranscriptSinkState::Stage::Sending;
                self->process_transcript_sink(stream_id);
            });
        });
    if (!posted) {
        state->stage = TranscriptSinkState::Stage::Queued;
        options_.pool->when_available([weak, loop, active, stream_id]() {
            loop->post([weak, active, stream_id]() {
                const auto self = weak.lock();
                if (!self || self->closed_)
                    return;
                const auto found = self->transcript_sinks_.find(stream_id);
                if (found == self->transcript_sinks_.end())
                    return;
                if (!active() || !self->options_.pool->accepting()) {
                    self->drop_transcript_sink(stream_id);
                    if (self->options_.reset)
                        self->options_.reset(stream_id);
                    return;
                }
                self->submit_transcript(
                    stream_id,
                    found->second->job->kind,
                    found->second->job->body
                );
            });
        });
    }
}

void MuxSession::fail_transcript(
    std::uint32_t stream_id,
    const std::string& code,
    const std::string& message,
    remote_exec::contract::ErrorKind kind,
    bool retryable
) {
    const auto found = transcript_sinks_.find(stream_id);
    if (found == transcript_sinks_.end())
        return;
    const auto state = found->second;
    state->job = std::make_shared<TranscriptJob>();
    state->job->error(code, message, kind, retryable);
    state->stage = TranscriptSinkState::Stage::Sending;
    process_transcript_sink(stream_id);
}

void MuxSession::handle_transcript_sink_data(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& data
) {
    const auto found = transcript_sinks_.find(stream_id);
    if (found == transcript_sinks_.end())
        return;
    const auto state = found->second;
    if (state->input.size() > MAX_STREAM_INPUT_BYTES
        || data.size() > MAX_STREAM_INPUT_BYTES - state->input.size()) {
        drop_transcript_sink(stream_id);
        if (options_.reset)
            options_.reset(stream_id);
        return;
    }
    state->input.insert(state->input.end(), data.begin(), data.end());
    process_transcript_sink(stream_id);
}

void MuxSession::process_transcript_sink(std::uint32_t stream_id) {
    const auto found = transcript_sinks_.find(stream_id);
    if (found == transcript_sinks_.end())
        return;
    const auto state = found->second;
    if (closed_ || !options_.connection_lease || !options_.connection_lease->valid.load()) {
        drop_transcript_sink(stream_id);
        return;
    }
    if (state->stage == TranscriptSinkState::Stage::Queued
        || state->stage == TranscriptSinkState::Stage::Running)
        return;
    if (state->stage == TranscriptSinkState::Stage::Sending) {
        while (!state->job->output.empty()) {
            const auto& frame = state->job->output.front();
            const auto accepted = options_.send
                                      ? options_.send(stream_id, frame.bytes, frame.finish)
                                      : MuxSendResult::Closed;
            if (accepted == MuxSendResult::Backpressured)
                return;
            if (accepted == MuxSendResult::Closed) {
                drop_transcript_sink(stream_id);
                return;
            }
            const bool terminal = frame.finish;
            state->job->output.pop_front();
            if (terminal) {
                drop_transcript_sink(stream_id);
                return;
            }
        }
        state->job.reset();
        state->stage = TranscriptSinkState::Stage::Reading;
    }
    if (state->input.empty()) {
        if (state->peer_fin_received) {
            if (state->append) {
                fail_transcript(
                    stream_id,
                    "bad_request",
                    "transcript stream closed during append",
                    remote_exec::contract::ErrorKind::InvalidInput,
                    false
                );
            } else {
                state->job = std::make_shared<TranscriptJob>();
                state->job->output.push_back({{}, true});
                state->stage = TranscriptSinkState::Stage::Sending;
                process_transcript_sink(stream_id);
            }
        }
        return;
    }
    // Header and payload are the only two envelopes consumed without yielding
    // to a worker/result. Never parse an unlimited batch in a loop callback.
    for (unsigned int n = 0; n < 2U; ++n) {
        MessageKind kind = MessageKind::Error;
        std::vector<std::uint8_t> body;
        std::size_t consumed = 0U;
        const auto status =
            decode_protocol_envelope(state->input, protocol_minor_, &kind, &body, &consumed);
        if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
            if (state->peer_fin_received)
                fail_transcript(
                    stream_id,
                    "bad_request",
                    "transcript stream closed during frame",
                    remote_exec::contract::ErrorKind::InvalidInput,
                    false
                );
            return;
        }
        if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
            fail_transcript(
                stream_id,
                "bad_request",
                "invalid transcript envelope",
                remote_exec::contract::ErrorKind::InvalidInput,
                false
            );
            return;
        }
        state->input.erase(
            state->input.begin(),
            state->input.begin() + static_cast<std::ptrdiff_t>(consumed)
        );
        if (state->append) {
            if (kind != MessageKind::RawData || body.size() != state->append->length) {
                fail_transcript(
                    stream_id,
                    "bad_request",
                    "transcript append payload does not match header",
                    remote_exec::contract::ErrorKind::InvalidInput,
                    false
                );
                return;
            }
            submit_transcript(stream_id, kind, body);
            return;
        }
        if (kind != MessageKind::TranscriptAppendHeader) {
            submit_transcript(stream_id, kind, body);
            return;
        }
        auto header = std::make_shared<remote_exec::wire::TranscriptAppendHeader>();
        std::string error;
        if (!decode_message<MessageKind::TranscriptAppendHeader>(
                kind,
                body,
                header.get(),
                protocol_minor_,
                &error
            )
            || header->length > remote_exec::contract::limits::kMaxEnvelopeBytes - 1U
            || header->from_offset > UINT64_MAX - header->length) {
            fail_transcript(
                stream_id,
                "bad_request",
                "invalid transcript append header",
                remote_exec::contract::ErrorKind::InvalidInput,
                false
            );
            return;
        }
        state->append = header;
        if (state->input.empty()) {
            if (state->peer_fin_received)
                fail_transcript(
                    stream_id,
                    "bad_request",
                    "transcript stream closed during append",
                    remote_exec::contract::ErrorKind::InvalidInput,
                    false
                );
            return;
        }
    }
}

void MuxSession::drop_transcript_sink(std::uint32_t stream_id) {
    const auto found = transcript_sinks_.find(stream_id);
    if (found == transcript_sinks_.end())
        return;
    found->second->cancelled->store(true);
    transcript_sinks_.erase(found);
}

void MuxSession::close_transcript_input(std::uint32_t stream_id) {
    const auto found = transcript_sinks_.find(stream_id);
    if (found == transcript_sinks_.end())
        return;
    found->second->peer_fin_received = true;
    process_transcript_sink(stream_id);
}

void MuxSession::writable_transcript(std::uint32_t stream_id) {
    process_transcript_sink(stream_id);
}
