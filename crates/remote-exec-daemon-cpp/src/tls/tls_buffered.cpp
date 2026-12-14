#include "tls/features.h"
#include "tls/tls_connection_transport.h"

#if defined(REMOTE_EXEC_CPP_HAS_MBEDTLS) || defined(REMOTE_EXEC_CPP_HAS_POLARSSL)                  \
    || defined(REMOTE_EXEC_CPP_HAS_WOLFSSL)

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

#include "core/exception_message.h"
#include "platform/socket.h"
#ifdef REMOTE_EXEC_CPP_HAS_WOLFSSL
#include "tls/wolfssl_compat.h"
#else
#include "tls/mbedtls_compat.h"
#endif
#include "tls/tls_peer_policy.h"

namespace {

// The native callbacks only move encrypted bytes between these finite queues.
// Socket progress stays independent of an outstanding TLS read/write so two
// peers under bidirectional backpressure can keep draining each other's data.
class CipherQueue {
public:
    CipherQueue() : begin_(0U), end_(0U) {}
    std::size_t size() const { return end_ - begin_; }
    std::size_t space() const { return sizeof(bytes_) - size(); }
    const unsigned char* data() const { return bytes_ + begin_; }
    void consume(std::size_t count) {
        begin_ += count;
        if (begin_ == end_)
            begin_ = end_ = 0U;
    }
    std::size_t append(const unsigned char* data, std::size_t size) {
        const auto count = std::min(size, space());
        if (sizeof(bytes_) - end_ < count) {
            std::memmove(bytes_, bytes_ + begin_, this->size());
            end_ -= begin_;
            begin_ = 0U;
        }
        std::memcpy(bytes_ + end_, data, count);
        end_ += count;
        return count;
    }

private:
    unsigned char bytes_[64U * 1024U];
    std::size_t begin_;
    std::size_t end_;
};

} // namespace

// The provider prepares certificate material once. Each stream owns its
// native session, and the peer policy is read-only after construction.
class TlsContext {
public:
    TlsContext(const DaemonConfig& config, bool server, bool broker = false)
        : material_(config, server), policy_() {
        const auto identity = require_tls_principal(
            tls_native::load_certificate_der(
                server ? config.tls_cert_pem : config.reverse_tls_cert_pem
            ),
            broker ? TlsPrincipalRole::Broker : TlsPrincipalRole::Daemon
        );
        const std::string own_id =
            broker ? "00000000-0000-4000-8000-0000000000a1" : config.daemon_id;
        if (identity != own_id)
            throw std::runtime_error(
                "TLS certificate principal does not match the configured node ID"
            );
        policy_.expected_role = broker ? TlsPrincipalRole::Daemon : TlsPrincipalRole::Broker;
        if (!broker) {
            policy_.allowed_broker_ids = config.allowed_brokers;
            policy_.expected_broker_id = config.expected_broker_id;
        }
        const auto& pin =
            server ? config.tls_pinned_client_cert_pem : config.reverse_tls_pinned_server_cert_pem;
        if (!pin.empty())
            policy_.pinned_leaf_der = tls_native::load_certificate_der(pin);
    }
    tls_native::Material material_;
    TlsPeerPolicy policy_;
};

namespace {

class BufferedTlsStream : public Stream {
public:
    BufferedTlsStream(
        UniqueSocket socket,
        const std::shared_ptr<TlsContext>& context,
        bool server,
        const std::string& server_name
    )
        : socket_(std::move(socket)), context_(context),
          native_(new tls_native::Session(context->material_, server, server_name)),
          phase_(Phase::Handshake), continuation_(Continuation::None), read_wait_(IO_READ),
          write_wait_(IO_WRITE), want_(0), peer_eof_(false), plaintext_offset_(0U),
          plaintext_length_(0U), write_length_(0U) {
        native_->set_bio(this, send_ciphertext, receive_ciphertext);
    }
    ~BufferedTlsStream() override { close(); }
    SOCKET native_fd() const override { return socket_.get(); }
    IoStatus handshake() override {
        if (progress_transport(IO_READ | IO_WRITE).status == IoStatus::Error)
            return IoStatus::Error;
        return ensure_handshake();
    }
    int wanted_events() const override { return want_ | transport_events(); }
    int read_events() const override {
        return continuation_ == Continuation::Write ? 0 : read_wait_;
    }
    int write_events() const override {
        return continuation_ == Continuation::Read ? 0 : write_wait_;
    }
    int transport_events() const override {
        if (phase_ == Phase::Failed || phase_ == Phase::Closed)
            return 0;
        return (!peer_eof_ && incoming_.space() ? IO_READ : 0) | (outgoing_.size() ? IO_WRITE : 0);
    }
    bool buffered_read() const override {
        return phase_ != Phase::Failed && phase_ != Phase::Closed
               && continuation_ != Continuation::Write
               && (plaintext_offset_ < plaintext_length_ || native_->buffered_read()
                   || incoming_.size() || peer_eof_);
    }
    const std::string& authenticated_broker_id() const override { return authenticated_broker_id_; }

    WriteResult progress_transport(int events) override {
        if (phase_ == Phase::Failed || phase_ == Phase::Closed)
            return WriteResult(IoStatus::Error, 0U);
        std::size_t progress = 0U;
        if ((events & IO_WRITE) && outgoing_.size()) {
            const int sent = send_bounded(
                socket_.get(),
                reinterpret_cast<const char*>(outgoing_.data()),
                outgoing_.size(),
                0
            );
            if (sent > 0) {
                outgoing_.consume(static_cast<std::size_t>(sent));
                progress += static_cast<std::size_t>(sent);
            } else {
                const int error = sent < 0 ? last_socket_error() : 0;
                if (sent == 0 || !would_block_error(error)) {
                    fail(
                        sent == 0 ? "TLS transport send made no progress"
                                  : socket_error_message("TLS transport send", error)
                    );
                    return WriteResult(IoStatus::Error, 0U);
                }
            }
        }
        if ((events & IO_READ) && !peer_eof_ && incoming_.space()) {
            unsigned char bytes[16384];
            const int received = recv_bounded(
                socket_.get(),
                reinterpret_cast<char*>(bytes),
                std::min(sizeof(bytes), incoming_.space()),
                0
            );
            if (received > 0) {
                incoming_.append(bytes, static_cast<std::size_t>(received));
                progress += static_cast<std::size_t>(received);
            } else if (received == 0) {
                // Drain already-received encrypted/plain bytes before surfacing
                // EOF. Reconnect belongs to the connection owner, not this TLS context.
                peer_eof_ = true;
            } else {
                const int error = last_socket_error();
                if (!would_block_error(error)) {
                    fail(socket_error_message("TLS transport recv", error));
                    return WriteResult(IoStatus::Error, 0U);
                }
            }
        }
        return WriteResult(IoStatus::Ok, progress);
    }

    ReadResult read(char* data, std::size_t size) override {
        if (!size)
            return ReadResult(IoStatus::Ok, 0U);
        if (phase_ == Phase::Closed || phase_ == Phase::Failed)
            return ReadResult(IoStatus::Error, 0U);
        if (plaintext_offset_ < plaintext_length_)
            return copy_plaintext(data, size);
        if (progress_transport(IO_READ | IO_WRITE).status == IoStatus::Error)
            return ReadResult(IoStatus::Error, 0U);
        if (continuation_ == Continuation::Write)
            return ReadResult(IoStatus::WouldBlock, 0U);
        const auto handshake = ensure_handshake();
        if (handshake != IoStatus::Ok) {
            read_wait_ = want_;
            continuation_ = want_ == IO_WRITE ? Continuation::Read : Continuation::None;
            return ReadResult(handshake, 0U);
        }
        const int received = native_->read(plaintext_, sizeof(plaintext_));
        if (received > 0) {
            want_ = 0;
            read_wait_ = IO_READ;
            continuation_ = Continuation::None;
            plaintext_offset_ = 0U;
            plaintext_length_ = static_cast<std::size_t>(received);
            return copy_plaintext(data, size);
        }
        if (tls_native::retry(received)) {
            want_ = tls_native::needs_write(received) ? IO_WRITE : IO_READ;
            read_wait_ = want_;
            continuation_ = want_ == IO_WRITE ? Continuation::Read : Continuation::None;
            return ReadResult(IoStatus::WouldBlock, 0U);
        }
        want_ = 0;
        read_wait_ = IO_READ;
        continuation_ = Continuation::None;
        if (tls_native::eof(received))
            return ReadResult(IoStatus::Eof, 0U);
        fail(tls_native::error_string("TLS read", received));
        return ReadResult(IoStatus::Error, 0U);
    }

    WriteResult write(const char* data, std::size_t size) override {
        if (!size)
            return WriteResult(IoStatus::Ok, 0U);
        if (progress_transport(IO_READ | IO_WRITE).status == IoStatus::Error)
            return WriteResult(IoStatus::Error, 0U);
        if (continuation_ == Continuation::None && outgoing_.size()) {
            write_wait_ = IO_WRITE;
            return WriteResult(IoStatus::WouldBlock, 0U);
        }
        if (continuation_ == Continuation::Read)
            return WriteResult(IoStatus::WouldBlock, 0U);
        const auto handshake = ensure_handshake();
        if (handshake != IoStatus::Ok) {
            write_wait_ = want_;
            continuation_ = Continuation::Write;
            return WriteResult(handshake, 0U);
        }
        // Native TLS retries require identical plaintext and length. Keep one
        // bounded owned record until the operation accepts it; caller buffers
        // may move while network progress drains the encrypted queues.
        if (!write_length_) {
            write_length_ = std::min(size, sizeof(write_plaintext_));
            std::memcpy(write_plaintext_, data, write_length_);
        }
        const int sent = native_->write(write_plaintext_, write_length_);
        if (sent > 0) {
            write_length_ = 0U;
            want_ = 0;
            write_wait_ = IO_WRITE;
            continuation_ = Continuation::None;
            return WriteResult(IoStatus::Ok, static_cast<std::size_t>(sent));
        }
        if (tls_native::retry(sent)) {
            want_ = tls_native::needs_write(sent) ? IO_WRITE : IO_READ;
            write_wait_ = want_;
            continuation_ = Continuation::Write;
            return WriteResult(IoStatus::WouldBlock, 0U);
        }
        fail(tls_native::error_string("TLS write", sent));
        return WriteResult(IoStatus::Error, 0U);
    }
    void close() override {
        if (phase_ == Phase::Closed)
            return;
        // Never wait for close_notify or keep an owner-loop continuation alive.
        native_->close();
        native_.reset(); // Release native TLS/key/certificate resources on the owner loop.
        phase_ = Phase::Closed;
        socket_.reset();
    }

private:
    enum class Phase { Handshake, Active, Failed, Closed };
    enum class Continuation { None, Read, Write };
    void fail(std::string failure) {
        record_failure(std::move(failure));
        phase_ = Phase::Failed;
        want_ = 0;
    }
    static int send_ciphertext(void* user, const unsigned char* data, std::size_t size) {
        auto& self = *static_cast<BufferedTlsStream*>(user);
        const auto accepted = self.outgoing_.append(data, size);
        return accepted ? static_cast<int>(accepted) : tls_native::want_write;
    }
    static int receive_ciphertext(void* user, unsigned char* data, std::size_t size) {
        auto& self = *static_cast<BufferedTlsStream*>(user);
        const auto received = std::min(size, self.incoming_.size());
        if (received) {
            std::memcpy(data, self.incoming_.data(), received);
            self.incoming_.consume(received);
            return static_cast<int>(received);
        }
        return self.peer_eof_ ? 0 : tls_native::want_read;
    }
    IoStatus ensure_handshake() {
        if (phase_ == Phase::Active)
            return IoStatus::Ok;
        if (phase_ != Phase::Handshake)
            return IoStatus::Error;
        const int result = native_->handshake();
        if (result == 0) {
            try {
                authenticated_broker_id_ =
                    authorize_tls_peer(context_->policy_, native_->verified_peer_der());
            } catch (...) {
                fail("TLS peer authorization: " + exception_message(std::current_exception()));
                return IoStatus::Error;
            }
            phase_ = Phase::Active;
            want_ = 0;
            return IoStatus::Ok;
        }
        if (tls_native::retry(result)) {
            want_ = tls_native::needs_write(result) ? IO_WRITE : IO_READ;
            return IoStatus::WouldBlock;
        }
        fail(tls_native::error_string("TLS handshake", result));
        return IoStatus::Error;
    }
    ReadResult copy_plaintext(char* data, std::size_t size) {
        const auto count = std::min(size, plaintext_length_ - plaintext_offset_);
        std::memcpy(data, plaintext_ + plaintext_offset_, count);
        plaintext_offset_ += count;
        return ReadResult(IoStatus::Ok, count);
    }
    UniqueSocket socket_;
    std::shared_ptr<TlsContext> context_;
    std::unique_ptr<tls_native::Session> native_;
    Phase phase_;
    Continuation continuation_;
    int read_wait_;
    int write_wait_;
    int want_;
    bool peer_eof_;
    CipherQueue incoming_;
    CipherQueue outgoing_;
    unsigned char plaintext_[16384];
    std::size_t plaintext_offset_;
    std::size_t plaintext_length_;
    unsigned char write_plaintext_[16384];
    std::size_t write_length_;
    std::string authenticated_broker_id_;
};

} // namespace

std::shared_ptr<TlsContext> make_tls_server_context(const DaemonConfig& config) {
    return std::make_shared<TlsContext>(config, true);
}
std::shared_ptr<TlsContext> make_tls_client_context(const DaemonConfig& config) {
    return std::make_shared<TlsContext>(config, false);
}
#ifdef REMOTE_EXEC_CPP_TESTING
std::shared_ptr<TlsContext> make_tls_test_broker_client_context(const DaemonConfig& config) {
    return std::make_shared<TlsContext>(config, false, true);
}
std::shared_ptr<TlsContext> make_tls_test_broker_server_context(const DaemonConfig& config) {
    auto broker = config;
    broker.tls_cert_pem = config.reverse_tls_cert_pem;
    broker.tls_key_pem = config.reverse_tls_key_pem;
    broker.tls_ca_pem = config.reverse_tls_ca_pem;
    return std::make_shared<TlsContext>(broker, true, true);
}
#endif
std::shared_ptr<Stream> make_tls_server_stream(
    UniqueSocket socket,
    const std::shared_ptr<TlsContext>& context
) {
    return std::make_shared<BufferedTlsStream>(std::move(socket), context, true, std::string());
}
std::shared_ptr<Stream> make_tls_client_stream(
    UniqueSocket socket,
    const std::shared_ptr<TlsContext>& context,
    const std::string& server_name
) {
    return std::make_shared<BufferedTlsStream>(std::move(socket), context, false, server_name);
}

#endif
