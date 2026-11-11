#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "core/stream.h"
#include "platform/socket.h"

class EventLoop;

// Reads the first bytes of an accepted stream and hands the stream and those
// bytes to the selected protocol implementation. It deliberately knows nothing
// about HTTP or yamux so either protocol can be removed without touching the
// other.
class ConnectionDispatch : public std::enable_shared_from_this<ConnectionDispatch> {
public:
    typedef std::function<void(const std::shared_ptr<Stream>&, const std::string&)> Ready;
    typedef std::function<void()> Failed;

    ConnectionDispatch(std::shared_ptr<Stream> stream, EventLoop* loop, Ready ready, Failed failed);
    ~ConnectionDispatch();

    void start();

    ConnectionDispatch(const ConnectionDispatch&) = delete;
    ConnectionDispatch& operator=(const ConnectionDispatch&) = delete;

private:
    void on_events(int bits);
    void update_interest();
    void fail();

    SOCKET fd_;
    std::shared_ptr<Stream> stream_;
    EventLoop* loop_;
    Ready ready_;
    Failed failed_;
    bool done_;
};
