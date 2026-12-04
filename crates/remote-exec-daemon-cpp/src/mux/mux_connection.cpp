#include "mux/mux_connection.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "core/event_loop.h"
#include "core/exception_message.h"
#include "core/logging.h"
#include "mux/mux_service.h"
#include "platform/deadline.h"
#include "platform/platform.h"

namespace {

constexpr unsigned long MUX_HANDSHAKE_TIMEOUT_MS = 10000UL;
const std::size_t READ_CHUNK_SIZE = 16U * 1024U;
const std::size_t DATA_CHUNK = 16U * 1024U;
const std::size_t PUMP_TURNS = 16U;
const std::size_t NETWORK_QUEUE_TARGET = 128U * 1024U;
const std::size_t CONTROL_RESERVE = 64U * 1024U;
// Admission charges retained allocations across the output pipeline. This is
// neither an upfront allocation nor a cap on the process's other resources.
const std::size_t CONNECTION_BUDGET = 16U * 1024U * 1024U;
// Keep space for a transport header while payload ownership moves between queues.
const std::size_t ENCODING_RESERVE = remote_exec::mux::YAMUX_HEADER_LEN;
const std::size_t DATA_BUDGET = CONNECTION_BUDGET - CONTROL_RESERVE - ENCODING_RESERVE;

remote_exec::mux::Config connection_config() {
    remote_exec::mux::Config config;
    config.max_output_bytes = CONTROL_RESERVE;
    return config;
}
// Producers hand off bounded fragments, so a logical response may exceed this
// queue budget. All streams share admission for their currently retained bytes.
const std::size_t MAX_STREAM_QUEUED_BYTES = DATA_BUDGET;

} // namespace

#ifdef REMOTE_EXEC_CPP_TESTING
std::size_t MuxConnection::budget_for_testing() {
    return CONNECTION_BUDGET;
}

std::size_t MuxConnection::data_budget_for_testing() {
    return DATA_BUDGET;
}
#endif

MuxConnection::MuxConnection(
    std::uint64_t id,
    std::size_t shard_index,
    const std::shared_ptr<Stream>& stream,
    EventLoop* loop,
    MuxService* service,
    const MuxSession::Options& session_options
)
    : id_(id), shard_index_(shard_index), fd_(stream ? stream->native_fd() : INVALID_SOCKET),
      stream_(stream), loop_(loop), service_(service),
      core_(remote_exec::mux::Mode::Server, connection_config()), session_options_(session_options),
      session_(), output_(), network_bytes_(0U), retained_(std::make_shared<RetainedBytes>()),
      next_outbound_(0U), blocked_senders_(), pump_posted_(false), ready_events_(0), pending_(),
      started_(false), closed_(false), ping_sequence_(0U), pending_ping_(0U), missed_pongs_(0UL) {
}

MuxConnection::~MuxConnection() {
    if (stream_) {
        stream_->close();
        stream_.reset();
    }
}

void MuxConnection::start(const std::string& initial_input) {
    if (started_ || closed_) {
        return;
    }
    started_ = true;
    if (!stream_ || loop_ == nullptr || fd_ == INVALID_SOCKET) {
        fail("setup", "connection has no stream, event loop, or socket");
        return;
    }

    const auto self = shared_from_this();
    if (!loop_->add(fd_, IO_READ, [self](const SocketReadyEvents& events) {
            self->on_events(events);
        })) {
        fail("setup", "failed to register socket with event loop");
        return;
    }
    const auto timeout = session_options_.config ? session_options_.config->tls_handshake_timeout_ms
                                                 : DEFAULT_TLS_HANDSHAKE_TIMEOUT_MS;
    const std::weak_ptr<MuxConnection> weak = self;
    setup_timer_ = loop_->add_timer(
        platform::monotonic_deadline_after_ms(timeout),
        [weak](const EventLoop::TimerKey& fired) {
            if (const auto connection = weak.lock()) {
                if (!connection->setup_timer_.consume(fired))
                    return;
                connection->fail("TLS handshake", "timed out");
            }
        }
    );
    if (!initial_input.empty()) {
        core_.on_input(OwnedBytes(std::string(initial_input)));
        if (core_.failed() || core_.closed()) {
            close_core();
            return;
        }
    }
    request_pump();
}

void MuxConnection::start_session() {
    loop_->cancel_timer(setup_timer_);
    const std::weak_ptr<MuxConnection> weak = shared_from_this();
    MuxSession::Options options = session_options_;
    options.loop = loop_;
    options.connection_id = id_;
    options.authenticated_broker_id = [weak]() {
        std::shared_ptr<MuxConnection> self = weak.lock();
        return self && self->stream_ ? self->stream_->authenticated_broker_id() : std::string();
    };
    options.send = [weak](std::uint32_t stream_id, OwnedBytes& bytes, bool finish) {
        std::shared_ptr<MuxConnection> self = weak.lock();
        if (self) {
            return self->send_stream(stream_id, bytes, finish);
        }
        return MuxSendResult::Closed;
    };
    options.reset = [weak](std::uint32_t stream_id) {
        std::shared_ptr<MuxConnection> self = weak.lock();
        if (self) {
            self->reset_stream(stream_id);
        }
    };
    options.open_stream = [weak](std::uint32_t* stream_id) {
        std::shared_ptr<MuxConnection> self = weak.lock();
        return self ? self->open_stream(stream_id) : false;
    };
    options.queued_bytes = [weak](std::uint32_t stream_id) {
        std::shared_ptr<MuxConnection> self = weak.lock();
        return self ? self->queued_stream_bytes(stream_id) : static_cast<std::size_t>(0U);
    };
    options.consume = [weak](std::uint32_t stream_id, std::size_t bytes) {
        if (const auto self = weak.lock()) {
            if (!self->closed_) {
                self->core_.consume_stream(stream_id, bytes);
                self->request_pump();
            }
        }
    };
    options.hello = [weak](const std::string& principal) {
        if (const auto self = weak.lock())
            if (self->service_)
                self->observed_ = self->service_->observe(principal);
    };
    options.activate = [weak](const std::string& principal) -> std::shared_ptr<MuxConnectionLease> {
        const auto self = weak.lock();
        if (!self)
            return {};
        self->lease_ = self->service_
                           ? self->service_->activate(self->id_, principal, self->observed_)
                           : std::make_shared<MuxConnectionLease>(
                                 self->id_,
                                 std::make_shared<MuxBrokerOwner>(principal)
                             );
        if (!self->lease_)
            return {};
        if (self->setup_timer_) {
            self->loop_->cancel_timer(self->setup_timer_);
        }
        self->schedule_liveness(false);
        return self->lease_;
    };
    options.activated = [weak]() {
        if (const auto self = weak.lock())
            if (self->service_)
                self->service_->on_activated(self->id_);
    };
    options.close = [weak]() {
        std::shared_ptr<MuxConnection> self = weak.lock();
        if (self) {
            self->close();
        }
    };

    session_ = std::make_shared<MuxSession>(options);

    setup_timer_ = loop_->add_timer(
        platform::monotonic_deadline_after_ms(MUX_HANDSHAKE_TIMEOUT_MS),
        [weak](const EventLoop::TimerKey& fired) {
            std::shared_ptr<MuxConnection> connection = weak.lock();
            if (connection && connection->setup_timer_.consume(fired)
                && !connection->hello_complete()) {
                connection->fail("mux handshake", "timed out");
            }
        }
    );

    dispatch_events();
}

void MuxConnection::close(const std::string& failure) {
    if (closed_) {
        return;
    }
    std::shared_ptr<MuxConnection> keep_alive = shared_from_this();
    closed_ = true;
    if (lease_)
        lease_->valid.store(false);
    if (liveness_timer_ && loop_ != nullptr) {
        loop_->cancel_timer(liveness_timer_);
    }
    if (setup_timer_ && loop_ != nullptr) {
        loop_->cancel_timer(setup_timer_);
    }
    const auto cleanup_failed = [this](const char* stage) {
        REMOTE_EXEC_CPP_LOG(
            LOG_ERROR,
            "mux",
            LogMessageBuilder("connection cleanup failed")
                .field("connection_id", id_)
                .field("shard", shard_index_)
                .quoted_field("stage", stage)
                .quoted_field("reason", exception_message(std::current_exception()))
                .str()
        );
    };
    if (session_) {
        try {
            session_->on_connection_closed();
        } catch (...) {
            cleanup_failed("session");
        }
        session_.reset();
    }
    if (loop_ != nullptr && fd_ != INVALID_SOCKET)
        loop_->remove(fd_);
    // End TLS continuations before releasing the stable pending-write backing.
    if (stream_) {
        try {
            stream_->close();
        } catch (...) {
            cleanup_failed("stream");
        }
        stream_.reset();
    }
    pending_.clear();
    output_.clear();
    core_.discard_output();
    network_bytes_ = 0U;
    application_headers_ = 0U;
    if (service_ != nullptr) {
        service_->on_closed(id_, failure);
    } else if (!failure.empty()) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "mux",
            LogMessageBuilder("mux connection failed")
                .field("connection_id", id_)
                .field("shard", shard_index_)
                .quoted_field("reason", failure)
                .str()
        );
    }
    (void)keep_alive;
}

void MuxConnection::fail(const char* stage, const std::string& reason) {
    if (closed_)
        return;
    // Keep per-attempt identities out of the reverse candidate's diagnostic
    // fingerprint, so identical failures remain suppressed across reconnects.
    close(std::string(stage) + ": " + reason);
}

void MuxConnection::fail_transport(const char* stage) {
    fail(
        stage,
        stream_ && !stream_->failure().empty() ? stream_->failure()
                                               : "stream failed without a cause"
    );
}

void MuxConnection::close_core() {
    if (core_.failed())
        fail("yamux", core_.last_error());
    else
        close();
}

void MuxConnection::request_close() {
    if (loop_ == nullptr) {
        close();
        return;
    }
    std::weak_ptr<MuxConnection> weak = shared_from_this();
    loop_->post([weak]() {
        std::shared_ptr<MuxConnection> self = weak.lock();
        if (self) {
            self->close();
        }
    });
}

bool MuxConnection::closed() const {
    return closed_;
}

bool MuxConnection::hello_complete() const {
    // The committed lease outlives loop-owned session teardown, including the
    // reverse-lane close callback which classifies this transport's outcome.
    return static_cast<bool>(lease_);
}

std::uint64_t MuxConnection::id() const {
    return id_;
}

std::size_t MuxConnection::shard_index() const {
    return shard_index_;
}

void MuxConnection::on_events(const SocketReadyEvents& events) {
    if (closed_)
        return;
    if (events.readable || events.exceptional)
        ready_events_ |= IO_READ;
    if (events.writable || events.exceptional)
        ready_events_ |= IO_WRITE;
    request_pump();
}
void MuxConnection::request_pump(bool rescan) {
    if (rescan)
        scans_left_ = pending_.size();
    if (closed_ || pump_posted_)
        return;
    pump_posted_ = true;
    const std::weak_ptr<MuxConnection> weak = shared_from_this();
    loop_->post([weak]() {
        if (const auto self = weak.lock()) {
            self->pump_posted_ = false;
            try {
                self->pump();
            } catch (...) {
                if (self->closed_)
                    throw;
                self->fail("connection callback", exception_message(std::current_exception()));
            }
        }
    });
}
std::size_t MuxConnection::buffered_bytes() const {
    return retained_->bytes + application_headers_ + core_.output_overhead_bytes()
           + output_.size() * remote_exec::mux::YAMUX_HEADER_LEN;
}
void MuxConnection::pump() {
    if (closed_)
        return;
    wake_senders();
    for (unsigned sent = 0U; sent < 16U && !writable_notifications_.empty() && !closed_; ++sent) {
        const auto id = *writable_notifications_.begin();
        writable_notifications_.erase(writable_notifications_.begin());
        if (session_)
            session_->on_stream_writable(id);
    }
    for (std::size_t turn = 0U; turn < PUMP_TURNS && !closed_; ++turn) {
        const auto transport = stream_->progress_transport(ready_events_);
        if (transport.status == IoStatus::Error || transport.status == IoStatus::Eof) {
            if (transport.status == IoStatus::Error)
                fail_transport("transport progress");
            else
                close();
            return;
        }
        bool progress = transport.bytes != 0U;
        if (!session_) {
            const auto handshake = stream_->handshake();
            if (handshake == IoStatus::WouldBlock) {
                if (progress)
                    continue;
                update_interest();
                return;
            }
            if (handshake != IoStatus::Ok) {
                fail_transport("TLS handshake");
                return;
            }
            start_session();
            if (closed_)
                return;
        }
        // A write continuation can require READ; restore that write before
        // asking TLS to begin a different operation on the same readiness.
        if (!output_.empty())
            progress = write_once() || progress;
        if (closed_)
            return;
        if (stream_->buffered_read() || (ready_events_ & stream_->read_events()))
            progress = read_once() || progress;
        if (closed_)
            return;
        if (core_.failed() || core_.closed()) {
            close_core();
            return;
        }
        append_core_output();
        if (closed_)
            return;
        if (network_bytes_ < NETWORK_QUEUE_TARGET)
            progress = encode_round() || progress;
        append_core_output();
        if (closed_)
            return;
        if (!output_.empty())
            progress = write_once() || progress;
        if (closed_)
            return;
        if (!progress) {
            update_interest();
            if (sender_scans_left_ || !writable_notifications_.empty())
                request_pump(false);
            return;
        }
    }
    update_interest();
    // Exactly one deferred continuation gives other sockets/timers a turn.
    request_pump(false);
}
bool MuxConnection::read_once() {
    read_buffer_.resize(READ_CHUNK_SIZE);
    const auto result =
        stream_->read(reinterpret_cast<char*>(read_buffer_.data()), read_buffer_.size());
    if (result.status == IoStatus::Ok && result.bytes) {
        core_.on_input(OwnedBytes::from_read(read_buffer_, result.bytes));
        if (core_.failed() || core_.closed()) {
            close_core(); // A parsed fatal terminates the batch before dispatch.
            return false;
        }
        dispatch_events();
        return true;
    }
    if (result.status == IoStatus::WouldBlock) {
        ready_events_ &= ~stream_->read_events();
        return false;
    }
    if (result.status == IoStatus::Error)
        fail_transport("read");
    else if (result.status == IoStatus::Ok)
        fail("read", "stream made no progress");
    else
        close();
    return false;
}
bool MuxConnection::write_once() {
    auto& chunk = output_.front();
    const int needs = stream_->write_events();
    if (!needs || (chunk.wait && !(ready_events_ & needs)))
        return false;
    const bool header = chunk.header_offset < chunk.header.size();
    const auto part = header ? ByteView(
                                   chunk.header.data() + chunk.header_offset,
                                   chunk.header.size() - chunk.header_offset
                               )
                             : chunk.body.front();
    if (!chunk.attempt)
        chunk.attempt = std::min<std::size_t>(part.size, 64U * 1024U);
    const auto result = stream_->write(reinterpret_cast<const char*>(part.data), chunk.attempt);
    if (result.status == IoStatus::Ok && result.bytes) {
        if (header)
            chunk.header_offset += result.bytes;
        else
            chunk.body.consume(result.bytes);
        chunk.attempt = 0U;
        chunk.wait = 0;
        const bool finished = chunk.header_offset == chunk.header.size() && chunk.body.empty();
        if (session_ && chunk.data_stream)
            session_->on_response_written(chunk.data_stream, finished && chunk.data_fin);
        if (finished) {
            network_bytes_ -= chunk.size;
            output_.pop_front();
        }
        sender_scans_left_ = blocked_senders_.size();
        return true;
    }
    if (result.status == IoStatus::WouldBlock) {
        chunk.wait = stream_->write_events();
        ready_events_ &= ~chunk.wait;
        return false;
    }
    if (result.status == IoStatus::Error)
        fail_transport("write");
    else
        fail("write", "stream closed or made no progress during write");
    return false;
}

bool MuxConnection::encode_round() {
    if (pending_.empty() || !scans_left_)
        return false;
    for (unsigned scanned = 0U; scanned < 16U && scans_left_ && !pending_.empty(); ++scanned) {
        auto it = pending_.lower_bound(next_outbound_);
        if (it == pending_.end())
            it = pending_.begin();
        const auto id = it->first;
        auto& pending = it->second;
        next_outbound_ = id + 1U;
        --scans_left_;
        const auto remaining = pending.chunks.empty() ? 0U : pending.chunks.front().size();
        const auto take = std::min<std::size_t>(
            DATA_CHUNK,
            std::min<std::size_t>(remaining, core_.send_window(id))
        );
        if (!take && (remaining || !pending.finish))
            continue;
        const auto header = remote_exec::mux::YAMUX_HEADER_LEN;
        const auto reserved_header = std::min(pending.headers, header);
        // The payload keeps its existing charge through all frame slices.
        if (buffered_bytes() + header - reserved_header > CONNECTION_BUDGET - CONTROL_RESERVE)
            continue;
        const bool accepted =
            take ? core_.write_stream(id, pending.chunks.front(), take) : core_.finish_stream(id);
        if (!accepted)
            continue;
        pending.headers -= reserved_header;
        application_headers_ -= reserved_header;
        if (take) {
            auto& chunk = pending.chunks.front();
            if (chunk.empty())
                pending.chunks.pop_front();
        }
        if (!take || (pending.chunks.empty() && !pending.finish)) {
            application_headers_ -= pending.headers;
            pending_.erase(it);
            // Streaming response producers read their next independent block
            // only after the previous application block leaves this queue.
            notify_writable(id);
        }
        scans_left_ = pending_.size();
        return true;
    }
    return scans_left_ != 0U; // Bounded search continues on another pump turn.
}
void MuxConnection::wake_senders() {
    for (unsigned scanned = 0U; scanned < 16U && sender_scans_left_ && !blocked_senders_.empty();
         ++scanned) {
        auto it = blocked_senders_.lower_bound(next_sender_);
        if (it == blocked_senders_.end())
            it = blocked_senders_.begin();
        const auto id = *it;
        next_sender_ = id + 1U;
        --sender_scans_left_;
        if (buffered_bytes() < DATA_BUDGET && queued_stream_bytes(id) < MAX_STREAM_QUEUED_BYTES) {
            blocked_senders_.erase(it);
            writable_notifications_.insert(id);
        }
    }
    if (blocked_senders_.empty())
        sender_scans_left_ = 0U;
}
void MuxConnection::append_core_output() {
    if (network_bytes_ >= NETWORK_QUEUE_TARGET)
        return; // Retain/coalesce finite control work in core while socket is blocked.
    if (core_.output_bytes() == 0U)
        return;
    auto frames = core_.take_output_frames();
    for (auto& frame : frames) {
        network_bytes_ += frame.wire_size();
        output_.emplace_back(std::move(frame));
    }
    if (buffered_bytes() > CONNECTION_BUDGET)
        fail("yamux output", "required control traffic exhausted the connection budget");
}
void MuxConnection::discard_pending(std::uint32_t id) {
    const auto found = pending_.find(id);
    if (found != pending_.end()) {
        application_headers_ -= found->second.headers;
        pending_.erase(found);
    }
    blocked_senders_.erase(id);
    writable_notifications_.erase(id);
    sender_scans_left_ = blocked_senders_.size();
    request_pump();
}

void MuxConnection::dispatch_events() {
    std::vector<remote_exec::mux::Event> events = core_.take_events();
    for (std::size_t i = 0; i < events.size(); ++i) {
        auto& event = events[i];
        const auto session =
            session_; // Keep a method's loop-owned receiver through reentrant close.
        switch (event.type) {
        case remote_exec::mux::EventType::StreamOpened:
            if (session) {
                session->on_stream_opened(event.stream_id);
            }
            break;
        case remote_exec::mux::EventType::StreamData: {
            if (session) {
                session->on_stream_data(event.stream_id, std::move(event.data));
            }
            break;
        }
        case remote_exec::mux::EventType::StreamClosed:
            if (session) {
                session->on_stream_closed(event.stream_id);
            }
            break;
        case remote_exec::mux::EventType::StreamReset:
            discard_pending(event.stream_id);
            if (session) {
                session->on_stream_reset(event.stream_id);
            }
            break;
        case remote_exec::mux::EventType::StreamWritable:
            notify_writable(event.stream_id);
            break;
        case remote_exec::mux::EventType::PingAck:
            if (pending_ping_ != 0U && event.ping_value == pending_ping_) {
                pending_ping_ = 0U;
                missed_pongs_ = 0UL;
                schedule_liveness(false);
            }
            break;
        case remote_exec::mux::EventType::ConnectionClosed:
            close();
            return;
        case remote_exec::mux::EventType::Error:
            fail("yamux", core_.last_error());
            return;
        }
        if (closed_) {
            return;
        }
    }
}

void MuxConnection::schedule_liveness(bool waiting_for_pong) {
    if (closed_ || loop_ == nullptr || session_options_.config == nullptr) {
        return;
    }
    if (liveness_timer_) {
        loop_->cancel_timer(liveness_timer_);
    }
    const auto delay = waiting_for_pong ? session_options_.config->liveness_timeout_ms
                                        : session_options_.config->liveness_interval_ms;
    const std::weak_ptr<MuxConnection> weak = shared_from_this();
    liveness_timer_ = loop_->add_timer(
        platform::monotonic_ms() + delay,
        [weak](const EventLoop::TimerKey& fired) {
            const auto self = weak.lock();
            if (self && self->liveness_timer_.consume(fired)) {
                self->probe_liveness();
            }
        }
    );
}

void MuxConnection::probe_liveness() {
    if (closed_ || session_options_.config == nullptr) {
        return;
    }
    if (pending_ping_ != 0U) {
        pending_ping_ = 0U;
        ++missed_pongs_;
        if (missed_pongs_ >= session_options_.config->liveness_missed_pongs) {
            fail("liveness", "broker native yamux liveness timed out");
            return;
        }
    }
    ++ping_sequence_;
    if (ping_sequence_ == 0U) {
        ++ping_sequence_;
    }
    pending_ping_ = ping_sequence_;
    if (!core_.ping(pending_ping_)) {
        if (core_.failed())
            close_core();
        else
            fail("liveness", "unable to send yamux ping");
        return;
    }
    schedule_liveness(true);
    request_pump();
}

void MuxConnection::update_interest() {
    if (closed_ || !stream_)
        return;
    int wanted =
        session_ ? stream_->read_events() | stream_->transport_events() : stream_->wanted_events();
    if (!output_.empty())
        wanted |= stream_->write_events();
    loop_->set_interest(fd_, wanted);
}

MuxSendResult MuxConnection::send_stream(std::uint32_t stream_id, OwnedBytes& bytes, bool finish) {
    const auto existing = pending_.find(stream_id);
    if (closed_ || !core_.write_open(stream_id)
        || (existing != pending_.end() && existing->second.finish)) {
        return MuxSendResult::Closed;
    }
    if (bytes.empty() && !finish) {
        return MuxSendResult::Accepted;
    }

    std::size_t queued = 0U;
    if (existing != pending_.end())
        for (const auto& chunk : existing->second.chunks)
            queued += chunk.size();
    const auto headers = ((bytes.size() + DATA_CHUNK - 1U) / DATA_CHUNK + (finish ? 1U : 0U))
                         * remote_exec::mux::YAMUX_HEADER_LEN;
    if (bytes.retained_size() > DATA_BUDGET || headers > DATA_BUDGET - bytes.retained_size()) {
        // No writable event can admit this allocation even on an empty link.
        // Reset later: session callbacks can still own an active handler stack.
        const std::weak_ptr<MuxConnection> weak = shared_from_this();
        loop_->post([weak, stream_id]() {
            if (const auto self = weak.lock())
                if (!self->closed_)
                    self->reset_stream(stream_id);
        });
        return MuxSendResult::Closed;
    }
    if (queued > MAX_STREAM_QUEUED_BYTES || bytes.size() > MAX_STREAM_QUEUED_BYTES - queued
        || bytes.retained_size() + headers
               > DATA_BUDGET - std::min(DATA_BUDGET, buffered_bytes())) {
        blocked_senders_.insert(stream_id);
        return MuxSendResult::Backpressured;
    }
    Outbound& outbound = pending_[stream_id];
    application_headers_ += headers;
    outbound.headers += headers;
    if (!bytes.empty()) {
        bytes.retain(std::make_shared<RetainedCharge>(retained_, bytes.retained_size()));
        outbound.chunks.push_back(std::move(bytes));
    }
    if (finish) {
        outbound.finish = true;
    }
    request_pump();
    return MuxSendResult::Accepted;
}

void MuxConnection::notify_writable(std::uint32_t stream_id) {
    writable_notifications_.insert(stream_id);
    request_pump(false);
}

void MuxConnection::reset_stream(std::uint32_t stream_id) {
    if (closed_) {
        return;
    }
    discard_pending(stream_id);
    core_.reset_stream(stream_id);
    const auto session = session_; // Match dispatch_events across a reentrant close.
    if (session)
        session->on_stream_reset(stream_id);
    request_pump();
}

bool MuxConnection::open_stream(std::uint32_t* stream_id) {
    if (closed_ || stream_id == nullptr) {
        return false;
    }
    if (!core_.open_stream(stream_id)) {
        return false;
    }
    request_pump();
    return !closed_;
}

std::size_t MuxConnection::queued_stream_bytes(std::uint32_t stream_id) const {
    const std::map<std::uint32_t, Outbound>::const_iterator it = pending_.find(stream_id);
    if (it == pending_.end()) {
        return 0U;
    }
    std::size_t bytes = 0U;
    for (const auto& chunk : it->second.chunks)
        bytes += chunk.size();
    return bytes;
}
