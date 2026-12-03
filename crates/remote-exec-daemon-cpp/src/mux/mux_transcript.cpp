#include "mux/mux_session.h"

#include <algorithm>
#include <atomic>
#include <deque>
#include <stdexcept>
#include <utility>

#include "core/blocking_pool.h"
#include "core/worker_notify.h"
#include "mux/envelope.h"
#include "mux/mux_session_io.h"
#include "rpc/error_context.h"

using namespace mux_session_detail;

namespace {
using remote_exec::contract::MessageKind;

struct TranscriptJob {
    MessageKind kind = MessageKind::Error;
    std::uint32_t stream_id = 0U;
    std::string archive;
    std::uint16_t minor;
    OwnedBytes body;
    std::uint64_t append_from = 0U;
    std::size_t input_bytes = 0U;
    std::deque<PendingSend> output;

    void frame(EncodedMessage message, bool finish = false) {
        auto encoded = message.take_envelope(minor);
        if (encoded.empty())
            throw std::runtime_error("transcript result exceeds the envelope limit");
        output.push_back({std::move(encoded), finish});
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
        remote_exec::wire::ErrorReply error;
        error.kind = remote_exec::contract::error_kind_name(kind);
        error.code = code;
        error.message = message;
        error.retryable = retryable;
        error.operation.has = true;
        error.operation.value = this->kind == MessageKind::Error
                                    ? "transcript"
                                    : remote_exec::contract::message_kind_name(this->kind);
        report_rpc_failure("transcript", stream_id, error, archive);
        typed<MessageKind::Error>(error, true);
    }
};

} // namespace

struct TranscriptSinkState {
    enum class Stage { Reading, Queued, Running, Sending };
    std::string session_id;
    std::shared_ptr<remote_exec::mux::ReceiveInput> input;
    std::shared_ptr<remote_exec::wire::TranscriptAppendHeader> append;
    std::shared_ptr<std::atomic<bool>> cancelled = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<TranscriptJob> job;
    Stage stage = Stage::Reading;
};

void MuxSession::dispatch_transcript_open(std::uint32_t stream_id, OwnedBytes body) {
    const auto input = std::move(streams_[stream_id].input);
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
    state->input = input;
    state->session_id = open.public_session_id;
    submit_transcript(stream_id, MessageKind::TranscriptOpen, std::move(body));
}

void MuxSession::submit_transcript(
    std::uint32_t stream_id,
    MessageKind kind,
    OwnedBytes body,
    std::size_t input_bytes
) {
    const auto found = transcript_sinks_.find(stream_id);
    if (found == transcript_sinks_.end())
        return;
    const auto state = found->second;
    if (state->stage == TranscriptSinkState::Stage::Reading) {
        state->job = std::make_shared<TranscriptJob>();
        state->job->stream_id = stream_id;
        state->job->archive = state->session_id;
        state->job->kind = kind;
        state->job->minor = protocol_minor_;
        state->job->body = std::move(body);
        state->job->input_bytes = input_bytes;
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
    if (closed_ || !active()) {
        drop_transcript_sink(stream_id);
        return;
    }
    if (!options_.pool->accepting()) {
        fail_transcript(
            stream_id,
            "unavailable",
            "transcript worker is shutting down",
            remote_exec::contract::ErrorKind::Unavailable,
            true
        );
        return;
    }
    const auto job = state->job;
    const auto store = options_.transcript_store;
    const auto broker = options_.broker_owner;
    const auto id = state->session_id;
    EventLoop* const loop = options_.loop;
    const std::weak_ptr<MuxSession> weak = shared_from_this();
    state->stage = TranscriptSinkState::Stage::Running;
    const bool posted =
        options_.pool->post([job, store, broker, id, active, loop, weak, stream_id]() {
            try {
                std::string store_error;
                const bool ran = store->perform(
                    broker->principal,
                    id,
                    active,
                    [&](TranscriptStore::Locked& locked) {
                        std::string error;
                        if (job->kind == MessageKind::TranscriptOpen) {
                            remote_exec::wire::TranscriptOpen open;
                            if (!decode_message<MessageKind::TranscriptOpen>(
                                    job->body,
                                    &open,
                                    job->minor,
                                    &error
                                )) {
                                job->error(
                                    "bad_request",
                                    error,
                                    remote_exec::contract::ErrorKind::InvalidInput
                                );
                                return;
                            }
                            TranscriptOpenResult opened;
                            bool occupied = false;
                            bool success = false;
                            switch (open.mode) {
                            case remote_exec::wire::TranscriptOpenMode::CreateNew:
                                success = locked.create_session(id, &opened, &error, &occupied);
                                break;
                            case remote_exec::wire::TranscriptOpenMode::Resume:
                                success = locked.open_session(id, &opened, &error);
                                break;
                            case remote_exec::wire::TranscriptOpenMode::Continue:
                                success =
                                    locked.continue_session(id, open.from_offset, &opened, &error);
                                break;
                            }
                            if (!success) {
                                const bool missing =
                                    open.mode == remote_exec::wire::TranscriptOpenMode::Resume
                                    && locked.missing();
                                job->error(
                                    occupied  ? "transcript_exists"
                                    : missing ? "transcript_not_found"
                                              : "internal_error",
                                    error,
                                    occupied  ? remote_exec::contract::ErrorKind::Conflict
                                    : missing ? remote_exec::contract::ErrorKind::NotFound
                                              : remote_exec::contract::ErrorKind::Internal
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
                            std::vector<remote_exec::wire::GapInfo> gaps;
                            for (const auto& gap : opened.gaps) {
                                if (gap.to_offset <= open.gaps_from_offset)
                                    continue;
                                remote_exec::wire::GapInfo item;
                                item.from_offset = gap.from_offset;
                                item.to_offset = gap.to_offset;
                                if (gap.reason == "transcript_trim")
                                    item.reason = remote_exec::wire::GapReason::TranscriptTrim;
                                else if (gap.reason == "sink_outage")
                                    item.reason = remote_exec::wire::GapReason::SinkOutage;
                                else
                                    item.reason = remote_exec::wire::GapReason::ReplayOverflow;
                                gaps.push_back(std::move(item));
                            }
                            value.gaps.has = true;
                            value.gaps.value = std::move(gaps);
                            job->typed<MessageKind::TranscriptOpenResult>(value);
                            return;
                        }
                        if (job->kind == MessageKind::RawData) {
                            if (!locked.append(id, job->append_from, job->body, &error)) {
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
                                        &value.earliest_offset,
                                        &error,
                                        &value.file_offset
                                    )) {
                                    const bool missing = locked.missing();
                                    job->error(
                                        missing ? "transcript_not_found" : "internal_error",
                                        error,
                                        missing ? remote_exec::contract::ErrorKind::NotFound
                                                : remote_exec::contract::ErrorKind::Internal
                                    );
                                    return;
                                }
                                value.length = bytes.size();
                                job->typed<MessageKind::TranscriptReadResult>(value);
                                job->frame(EncodedMessage::raw_data(std::move(bytes)));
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
                                remote_exec::wire::TranscriptSealed value;
                                std::uint64_t through = 0U;
                                if (!locked.offsets(id, &value.earliest_offset, &through, &error)) {
                                    job->error("internal_error", error);
                                    return;
                                }
                                job->typed<MessageKind::TranscriptSealed>(value, true);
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
                        remote_exec::wire::TranscriptAck ack;
                        if (!locked
                                 .offsets(id, &ack.earliest_offset, &ack.through_offset, &error)) {
                            job->error("internal_error", error);
                            return;
                        }
                        job->typed<MessageKind::TranscriptAck>(ack);
                    },
                    &store_error
                );
                if (!ran) {
                    if (store_error.empty())
                        return;
                    job->error("internal_error", store_error);
                }
            } catch (...) {
                job->error("internal_error", exception_message(std::current_exception()));
            }
            job->body.clear();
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
                found->second->input->complete(job->input_bytes);
                job->input_bytes = 0U;
                found->second->stage = TranscriptSinkState::Stage::Sending;
                self->process_transcript_sink(stream_id);
            });
        });
    if (!posted) {
        state->stage = TranscriptSinkState::Stage::Queued;
        const std::weak_ptr<TranscriptJob> pending = job;
        when_available_on(
            *options_.pool,
            *loop,
            pending,
            [weak, active, stream_id](const std::shared_ptr<TranscriptJob>& job) {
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
                if (!self->options_.pool->accepting()) {
                    self->fail_transcript(
                        stream_id,
                        "unavailable",
                        "transcript worker is shutting down",
                        remote_exec::contract::ErrorKind::Unavailable,
                        true
                    );
                    return;
                }
                self->submit_transcript(stream_id, found->second->job->kind, OwnedBytes());
            }
        );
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
    state->job->stream_id = stream_id;
    state->job->archive = state->session_id;
    state->job->minor = protocol_minor_;
    state->job->error(code, message, kind, retryable);
    state->stage = TranscriptSinkState::Stage::Sending;
    process_transcript_sink(stream_id);
}

void MuxSession::handle_transcript_sink_data(std::uint32_t stream_id, OwnedBytes data) {
    const auto found = transcript_sinks_.find(stream_id);
    if (found == transcript_sinks_.end())
        return;
    const auto state = found->second;
    if (!state->input->append(std::move(data))) {
        drop_transcript_sink(stream_id);
        if (options_.reset)
            options_.reset(stream_id);
        return;
    }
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
        const auto sent = drain_pending(state->job->output, [&](OwnedBytes& bytes, bool finish) {
            return options_.send ? options_.send(stream_id, bytes, finish) : MuxSendResult::Closed;
        });
        if (sent == PendingDrain::Backpressured)
            return;
        if (sent == PendingDrain::Closed || sent == PendingDrain::TerminalAccepted) {
            drop_transcript_sink(stream_id);
            return;
        }
        state->job.reset();
        state->stage = TranscriptSinkState::Stage::Reading;
    }
    if (state->input->empty()) {
        if (state->input->peer_fin()) {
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
        remote_exec::mux::Envelope message;
        const auto status = state->input->next(
            protocol_minor_,
            &message,
            state->append ? &state->append->length : nullptr
        );
        const auto kind = message.kind;
        auto& body = message.body;
        if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
            if (state->input->peer_fin())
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
            submit_transcript(stream_id, kind, std::move(body), message.wire_bytes);
            return;
        }
        if (kind != MessageKind::TranscriptAppendHeader) {
            submit_transcript(stream_id, kind, std::move(body), message.wire_bytes);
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
        state->input->complete(message.wire_bytes);
        state->append = header;
        if (state->input->empty()) {
            if (state->input->peer_fin())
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
    found->second->input->finish_input();
    process_transcript_sink(stream_id);
}

void MuxSession::writable_transcript(std::uint32_t stream_id) {
    process_transcript_sink(stream_id);
}
