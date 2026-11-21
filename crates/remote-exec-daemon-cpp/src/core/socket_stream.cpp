#include "core/stream.h"

#include <utility>

namespace {

class SocketStream : public Stream {
public:
    explicit SocketStream(UniqueSocket socket) : socket_(std::move(socket)) {}

    SOCKET native_fd() const override { return socket_.get(); }

    ReadResult read(char* data, std::size_t size) override {
        if (!size)
            return ReadResult(IoStatus::Ok, 0U);
        if (!socket_.valid()) {
            record_failure("recv on a closed socket");
            return ReadResult(IoStatus::Error, 0U);
        }
        const int received = recv_bounded(socket_.get(), data, size, 0);
        if (received > 0) {
            return ReadResult(IoStatus::Ok, static_cast<std::size_t>(received));
        }
        if (received == 0) {
            return ReadResult(IoStatus::Eof, 0U);
        }
        const int error = last_socket_error();
        if (would_block_error(error)) {
            return ReadResult(IoStatus::WouldBlock, 0U);
        }
        record_failure(socket_error_message("recv", error));
        return ReadResult(IoStatus::Error, 0U);
    }

    WriteResult write(const char* data, std::size_t size) override {
        if (!size)
            return WriteResult(IoStatus::Ok, 0U);
        if (!socket_.valid()) {
            record_failure("send on a closed socket");
            return WriteResult(IoStatus::Error, 0U);
        }
        const int sent = send_bounded(socket_.get(), data, size, 0);
        if (sent > 0) {
            return WriteResult(IoStatus::Ok, static_cast<std::size_t>(sent));
        }
        const int error = sent < 0 ? last_socket_error() : 0;
        if (sent < 0 && would_block_error(error)) {
            return WriteResult(IoStatus::WouldBlock, 0U);
        }
        record_failure(sent == 0 ? "send made no progress" : socket_error_message("send", error));
        return WriteResult(IoStatus::Error, 0U);
    }

    void close() override { socket_.reset(); }

private:
    UniqueSocket socket_;
};

} // namespace

std::shared_ptr<Stream> make_socket_stream(UniqueSocket socket) {
    return std::shared_ptr<Stream>(new SocketStream(std::move(socket)));
}
