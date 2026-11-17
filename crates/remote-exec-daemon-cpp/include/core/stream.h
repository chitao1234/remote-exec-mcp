#pragma once

#include <cstddef>
#include <memory>
#include <string>

#include "core/event_loop.h"
#include "platform/socket.h"

enum class MuxSendResult { Accepted, Backpressured, Closed };

enum class IoStatus {
    Ok,
    Eof,
    WouldBlock,
    Error,
};

struct ReadResult {
    ReadResult(IoStatus status_value, std::size_t bytes_value)
        : status(status_value), bytes(bytes_value) {}

    IoStatus status;
    std::size_t bytes;
};

struct WriteResult {
    WriteResult(IoStatus status_value, std::size_t bytes_value)
        : status(status_value), bytes(bytes_value) {}

    IoStatus status;
    std::size_t bytes;
};

// Non-blocking byte stream. Implementations never apply their own timeouts;
// deadlines belong to the event loop that owns the descriptor.
class Stream {
public:
    virtual ~Stream() {}
    virtual SOCKET native_fd() const = 0;
    // Establish the transport before starting an application deadline. Plain
    // streams are ready immediately; TLS returns WouldBlock until peer
    // verification completes, with wanted_events() selecting the next wakeup.
    virtual IoStatus handshake() { return IoStatus::Ok; }
    virtual ReadResult read(char* data, std::size_t size) = 0;
    virtual WriteResult write(const char* data, std::size_t size) = 0;
    virtual void close() = 0;
    // After WouldBlock, the direction this stream needs in order to make
    // progress. Plain sockets return 0; TLS can need the opposite direction
    // from the operation that blocked.
    virtual int wanted_events() const { return 0; }
    // Retry the original operation on this readiness. An idle read waiting for
    // input does not own the write direction. TLS may temporarily suppress a
    // different operation until its required continuation has completed.
    virtual int read_events() const { return IO_READ; }
    virtual int write_events() const { return IO_WRITE; }
    virtual bool buffered_read() const { return false; }
    // Bounded encrypted transport buffering can advance independently of an
    // outstanding SSL operation. Plain streams have no extra transport work.
    virtual int transport_events() const { return 0; }
    virtual WriteResult progress_transport(int) { return WriteResult(IoStatus::Ok, 0U); }
    // Broker id authenticated by TLS, or empty when the peer is self-asserted.
    virtual const std::string& authenticated_broker_id() const {
        static const std::string empty;
        return empty;
    }
};

std::shared_ptr<Stream> make_socket_stream(UniqueSocket socket);
