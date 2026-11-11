#include "runtime/connection_dispatch.h"

#include <utility>

#include "core/event_loop.h"
#include "core/logging.h"

namespace {
const std::size_t DETECT_READ_SIZE = 4096U;
}

ConnectionDispatch::ConnectionDispatch(
    std::shared_ptr<Stream> stream,
    EventLoop* loop,
    Ready ready,
    Failed failed
)
    : fd_(stream ? stream->native_fd() : INVALID_SOCKET), stream_(std::move(stream)), loop_(loop),
      ready_(std::move(ready)), failed_(std::move(failed)), done_(false) {
}

ConnectionDispatch::~ConnectionDispatch() {
    if (!done_ && stream_) {
        if (loop_ != nullptr && fd_ != INVALID_SOCKET) {
            loop_->remove(fd_);
        }
        stream_->close();
    }
}

void ConnectionDispatch::start() {
    if (done_) {
        return;
    }
    if (!stream_ || loop_ == nullptr || fd_ == INVALID_SOCKET) {
        fail();
        return;
    }
    std::shared_ptr<ConnectionDispatch> self = shared_from_this();
    if (!loop_->add(fd_, IO_READ, [self](int bits) { self->on_events(bits); })) {
        fail();
    }
}

void ConnectionDispatch::on_events(int bits) {
    (void)bits;
    if (done_ || !stream_) {
        return;
    }
    char buffer[DETECT_READ_SIZE];
    const ReadResult result = stream_->read(buffer, sizeof(buffer));
    if (result.status == IoStatus::Ok) {
        if (result.bytes == 0U) {
            fail();
            return;
        }
        std::string initial(buffer, result.bytes);
        loop_->remove(fd_);
        done_ = true;
        std::shared_ptr<Stream> stream = stream_;
        stream_.reset();
        ready_(stream, initial);
        return;
    }
    if (result.status == IoStatus::WouldBlock) {
        update_interest();
        return;
    }
    fail();
}

void ConnectionDispatch::update_interest() {
    if (done_ || loop_ == nullptr || fd_ == INVALID_SOCKET) {
        return;
    }
    const int wanted = stream_ ? stream_->wanted_events() : 0;
    loop_->set_interest(fd_, wanted != 0 ? wanted : IO_READ);
}

void ConnectionDispatch::fail() {
    if (done_) {
        return;
    }
    done_ = true;
    if (loop_ != nullptr && fd_ != INVALID_SOCKET) {
        loop_->remove(fd_);
    }
    if (stream_) {
        stream_->close();
        stream_.reset();
    }
    if (failed_) {
        failed_();
    }
}
