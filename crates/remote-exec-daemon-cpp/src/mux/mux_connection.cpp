#include "mux/mux_connection.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "core/event_loop.h"
#include "core/logging.h"
#include "mux/mux_service.h"
#include "platform/platform.h"

namespace {

const std::size_t READ_CHUNK_SIZE = 16U * 1024U;
const int READ_CALLS_PER_EVENT = 8;
const std::size_t FLUSH_WRITE_CHUNK = 64U * 1024U;
// Responses are bounded by the envelope limit, so a larger per-stream queue
// means the peer is not reading and the stream should be reset.
const std::size_t MAX_STREAM_QUEUED_BYTES =
    static_cast<std::size_t>(remote_exec::contract::limits::kMaxEnvelopeBytes) * 2U;

} // namespace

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
      core_(remote_exec::mux::Mode::Server, remote_exec::mux::Config()),
      session_options_(session_options), session_(), output_(), output_offset_(0U), pending_(),
      started_(false), closed_(false), hello_timer_(0U), liveness_timer_(0U), ping_sequence_(0U),
      pending_ping_(0U), missed_pongs_(0UL) {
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
        close();
        return;
    }

    std::weak_ptr<MuxConnection> weak = shared_from_this();
    MuxSession::Options options = session_options_;
    options.loop = loop_;
    options.connection_id = id_;
    options.authenticated_broker_id = [weak]() {
        std::shared_ptr<MuxConnection> self = weak.lock();
        return self && self->stream_ ? self->stream_->authenticated_broker_id() : std::string();
    };
    options.send =
        [weak](std::uint32_t stream_id, const std::vector<std::uint8_t>& bytes, bool finish) {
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
    options.hello = [weak](const std::string& broker_id) -> std::shared_ptr<MuxBrokerOwner> {
        const auto self = weak.lock();
        if (!self || self->service_ == nullptr) {
            return {};
        }
        if (self->hello_timer_ != 0U) {
            self->loop_->cancel_timer(self->hello_timer_);
            self->hello_timer_ = 0U;
        }
        const auto owner = self->service_->on_hello(self->id_, broker_id);
        self->schedule_liveness(false);
        return owner;
    };
    options.close = [weak]() {
        std::shared_ptr<MuxConnection> self = weak.lock();
        if (self) {
            self->close();
        }
    };

    session_ = std::shared_ptr<MuxSession>(new MuxSession(options));

    std::shared_ptr<MuxConnection> self = shared_from_this();
    if (!loop_->add(fd_, IO_READ, [self](int bits) { self->on_events(bits); })) {
        close();
        return;
    }
    hello_timer_ = loop_->add_timer(platform::monotonic_ms() + 10000U, [weak]() {
        std::shared_ptr<MuxConnection> connection = weak.lock();
        if (connection && !connection->hello_complete()) {
            connection->hello_timer_ = 0U;
            log_message(LOG_WARN, "mux", "mux Hello timed out");
            connection->close();
        }
    });

    if (!initial_input.empty()) {
        core_.on_input(
            reinterpret_cast<const std::uint8_t*>(initial_input.data()),
            initial_input.size()
        );
        dispatch_events();
        if (closed_) {
            return;
        }
        flush();
    } else {
        update_interest();
    }
}

void MuxConnection::close() {
    if (closed_) {
        return;
    }
    std::shared_ptr<MuxConnection> keep_alive = shared_from_this();
    closed_ = true;
    if (liveness_timer_ != 0U && loop_ != nullptr) {
        loop_->cancel_timer(liveness_timer_);
        liveness_timer_ = 0U;
    }
    if (hello_timer_ != 0U && loop_ != nullptr) {
        loop_->cancel_timer(hello_timer_);
        hello_timer_ = 0U;
    }
    if (session_) {
        session_->on_connection_closed();
    }
    pending_.clear();
    output_.clear();
    output_offset_ = 0U;
    if (loop_ != nullptr && fd_ != INVALID_SOCKET) {
        loop_->remove(fd_);
    }
    if (stream_) {
        stream_->close();
        stream_.reset();
    }
    if (service_ != nullptr) {
        service_->on_closed(id_);
    }
    (void)keep_alive;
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
    return session_ && session_->hello_complete();
}

std::uint64_t MuxConnection::id() const {
    return id_;
}

std::size_t MuxConnection::shard_index() const {
    return shard_index_;
}

void MuxConnection::on_events(int bits) {
    if (closed_) {
        return;
    }
    if ((bits & IO_READ) != 0) {
        on_readable();
    }
    if (!closed_ && (bits & IO_WRITE) != 0) {
        flush();
    }
}

void MuxConnection::on_readable() {
    if (closed_ || !stream_) {
        return;
    }

    char buffer[READ_CHUNK_SIZE];
    for (int call = 0; call < READ_CALLS_PER_EVENT; ++call) {
        const ReadResult result = stream_->read(buffer, sizeof(buffer));
        if (result.status == IoStatus::Ok) {
            if (result.bytes == 0U) {
                close();
                return;
            }
            core_.on_input(reinterpret_cast<const std::uint8_t*>(buffer), result.bytes);
            dispatch_events();
            if (closed_) {
                return;
            }
            flush();
            if (closed_) {
                return;
            }
            continue;
        }
        if (result.status == IoStatus::WouldBlock) {
            update_interest();
            return;
        }
        close();
        return;
    }
    update_interest();
}

void MuxConnection::flush() {
    if (closed_) {
        return;
    }
    append_core_output();
    if (!drain_network()) {
        update_interest();
        return;
    }

    bool progress = true;
    while (progress && !closed_) {
        progress = false;
        std::map<std::uint32_t, Outbound>::iterator it = pending_.begin();
        while (it != pending_.end()) {
            const std::uint32_t stream_id = it->first;
            Outbound& outbound = it->second;

            if (outbound.offset < outbound.data.size()) {
                const std::uint32_t window = core_.send_window(stream_id);
                const std::size_t remaining = outbound.data.size() - outbound.offset;
                std::size_t take = std::min<std::size_t>(remaining, window);
                take = std::min<std::size_t>(take, FLUSH_WRITE_CHUNK);
                if (take > 0U
                    && !core_.write_stream(
                        stream_id,
                        outbound.data.data() + outbound.offset,
                        take
                    )) {
                    break;
                }
                if (take > 0U) {
                    outbound.offset += take;
                    notify_writable(stream_id);
                    progress = true;
                }
            }

            if (outbound.offset >= outbound.data.size() && outbound.finish && !outbound.fin_sent) {
                if (!core_.finish_stream(stream_id)) {
                    break;
                }
                outbound.fin_sent = true;
                progress = true;
            }

            if (outbound.fin_sent) {
                it = pending_.erase(it);
            } else {
                ++it;
            }
        }

        append_core_output();
        if (!drain_network()) {
            update_interest();
            return;
        }
    }

    if (core_.failed() || core_.closed()) {
        close();
        return;
    }
    update_interest();
}

bool MuxConnection::drain_network() {
    if (closed_ || !stream_) {
        return false;
    }
    while (output_offset_ < output_.size()) {
        const WriteResult result = stream_->write(
            reinterpret_cast<const char*>(output_.data() + output_offset_),
            output_.size() - output_offset_
        );
        if (result.status == IoStatus::Ok) {
            if (result.bytes == 0U) {
                close();
                return false;
            }
            output_offset_ += result.bytes;
            continue;
        }
        if (result.status == IoStatus::WouldBlock) {
            return false;
        }
        close();
        return false;
    }
    output_.clear();
    output_offset_ = 0U;
    return true;
}

void MuxConnection::append_core_output() {
    if (output_offset_ > 0U) {
        if (output_offset_ >= output_.size()) {
            output_.clear();
            output_offset_ = 0U;
        } else {
            output_.erase(
                output_.begin(),
                output_.begin() + static_cast<std::ptrdiff_t>(output_offset_)
            );
            output_offset_ = 0U;
        }
    }
    std::vector<std::uint8_t> more = core_.take_output();
    if (!more.empty()) {
        output_.insert(output_.end(), more.begin(), more.end());
    }
}

void MuxConnection::dispatch_events() {
    std::vector<remote_exec::mux::Event> events = core_.take_events();
    for (std::size_t i = 0; i < events.size(); ++i) {
        const remote_exec::mux::Event& event = events[i];
        switch (event.type) {
        case remote_exec::mux::EventType::StreamOpened:
            if (session_) {
                session_->on_stream_opened(event.stream_id);
            }
            break;
        case remote_exec::mux::EventType::StreamData:
            if (session_) {
                session_->on_stream_data(event.stream_id, event.data);
            }
            core_.consume_stream(event.stream_id, event.data.size());
            break;
        case remote_exec::mux::EventType::StreamClosed:
            if (session_) {
                session_->on_stream_closed(event.stream_id);
            }
            break;
        case remote_exec::mux::EventType::StreamReset:
            pending_.erase(event.stream_id);
            if (session_) {
                session_->on_stream_reset(event.stream_id);
            }
            break;
        case remote_exec::mux::EventType::StreamWritable:
            notify_writable(event.stream_id);
            break;
        case remote_exec::mux::EventType::Ping:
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
            log_message(LOG_WARN, "mux", "yamux connection failed: " + core_.last_error());
            close();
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
    if (liveness_timer_ != 0U) {
        loop_->cancel_timer(liveness_timer_);
    }
    const auto delay = waiting_for_pong ? session_options_.config->liveness_timeout_ms
                                        : session_options_.config->liveness_interval_ms;
    const std::weak_ptr<MuxConnection> weak = shared_from_this();
    liveness_timer_ = loop_->add_timer(platform::monotonic_ms() + delay, [weak]() {
        const auto self = weak.lock();
        if (self) {
            self->liveness_timer_ = 0U;
            self->probe_liveness();
        }
    });
}

void MuxConnection::probe_liveness() {
    if (closed_ || session_options_.config == nullptr) {
        return;
    }
    if (pending_ping_ != 0U) {
        pending_ping_ = 0U;
        ++missed_pongs_;
        if (missed_pongs_ >= session_options_.config->liveness_missed_pongs) {
            log_message(LOG_WARN, "mux", "broker native yamux liveness timed out");
            close();
            return;
        }
    }
    ++ping_sequence_;
    if (ping_sequence_ == 0U) {
        ++ping_sequence_;
    }
    pending_ping_ = ping_sequence_;
    if (!core_.ping(pending_ping_)) {
        close();
        return;
    }
    schedule_liveness(true);
    flush();
}

void MuxConnection::update_interest() {
    if (closed_ || loop_ == nullptr || fd_ == INVALID_SOCKET) {
        return;
    }

    int fallback = IO_READ;
    if (!output_.empty()) {
        fallback |= IO_WRITE;
    }
    for (std::map<std::uint32_t, Outbound>::const_iterator it = pending_.begin();
         it != pending_.end();
         ++it) {
        if (it->second.offset < it->second.data.size() && core_.send_window(it->first) > 0U) {
            fallback |= IO_WRITE;
            break;
        }
    }

    const int wanted = stream_ ? stream_->wanted_events() : 0;
    loop_->set_interest(fd_, wanted != 0 ? wanted : fallback);
}

MuxSendResult MuxConnection::send_stream(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& bytes,
    bool finish
) {
    if (closed_ || !core_.has_stream(stream_id)) {
        return MuxSendResult::Closed;
    }
    if (bytes.empty() && !finish) {
        return MuxSendResult::Accepted;
    }

    Outbound& outbound = pending_[stream_id];
    if (outbound.offset > 0U) {
        outbound.data.erase(
            outbound.data.begin(),
            outbound.data.begin() + static_cast<std::ptrdiff_t>(outbound.offset)
        );
        outbound.offset = 0U;
    }

    const std::size_t queued = outbound.data.size();
    if (queued > MAX_STREAM_QUEUED_BYTES || bytes.size() > MAX_STREAM_QUEUED_BYTES - queued) {
        return MuxSendResult::Backpressured;
    }
    outbound.data.insert(outbound.data.end(), bytes.begin(), bytes.end());
    if (finish) {
        outbound.finish = true;
    }
    flush();
    return closed_ ? MuxSendResult::Closed : MuxSendResult::Accepted;
}

void MuxConnection::notify_writable(std::uint32_t stream_id) {
    const std::weak_ptr<MuxConnection> weak = shared_from_this();
    loop_->post([weak, stream_id]() {
        if (const auto self = weak.lock())
            if (!self->closed_ && self->session_)
                self->session_->on_stream_writable(stream_id);
    });
}

void MuxConnection::reset_stream(std::uint32_t stream_id) {
    if (closed_) {
        return;
    }
    pending_.erase(stream_id);
    core_.reset_stream(stream_id);
    if (session_)
        session_->on_stream_reset(stream_id);
    flush();
}

bool MuxConnection::open_stream(std::uint32_t* stream_id) {
    if (closed_ || stream_id == nullptr) {
        return false;
    }
    if (!core_.open_stream(stream_id)) {
        return false;
    }
    flush();
    return !closed_;
}

std::size_t MuxConnection::queued_stream_bytes(std::uint32_t stream_id) const {
    const std::map<std::uint32_t, Outbound>::const_iterator it = pending_.find(stream_id);
    if (it == pending_.end()) {
        return 0U;
    }
    return it->second.data.size() - it->second.offset;
}
