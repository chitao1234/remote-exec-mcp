#pragma once
#include "platform/platform_macro.h"

#include "tls/features.h"

#if defined(REMOTE_EXEC_CPP_HAS_TLS)
#include <condition_variable>
#include <future>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef REMOTE_EXEC_CPP_PLATFORM_POSIX
#include <sys/socket.h>
#endif

#include "platform/platform.h"
#include "platform/socket.h"
#include "test_assert.h"
#include "test_filesystem.h"
#include "test_socket.h"
#include "tls/tls_connection_transport.h"

namespace tls_shared_test {

inline DaemonConfig configuration() {
    DaemonConfig config;
    config.daemon_id = "00000000-0000-4000-8000-0000000000d1";
    config.tls_cert_pem = test_fs::bundle_fixture("tests/fixtures/tls/server.pem").string();
    config.tls_key_pem = test_fs::bundle_fixture("tests/fixtures/tls/server.key").string();
    config.tls_ca_pem = test_fs::bundle_fixture("tests/fixtures/tls/ca.pem").string();
    config.reverse_tls_cert_pem = test_fs::bundle_fixture("tests/fixtures/tls/client.pem").string();
    config.reverse_tls_key_pem = test_fs::bundle_fixture("tests/fixtures/tls/client.key").string();
    config.reverse_tls_ca_pem = test_fs::bundle_fixture("tests/fixtures/tls/ca.pem").string();
    return config;
}

inline void local_identity_is_required() {
    auto config = configuration();
    config.daemon_id = "00000000-0000-4000-8000-0000000000d2";
    bool rejected = false;
    try {
        (void)make_tls_server_context(config);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);
    config = configuration();
    config.tls_cert_pem = config.reverse_tls_cert_pem;
    config.tls_key_pem = config.reverse_tls_key_pem;
    rejected = false;
    try {
        (void)make_tls_server_context(config);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    TEST_ASSERT(rejected);
}

inline const char* status_name(IoStatus status) {
    switch (status) {
    case IoStatus::Ok:
        return "ok";
    case IoStatus::WouldBlock:
        return "would-block";
    case IoStatus::Eof:
        return "eof";
    case IoStatus::Error:
        return "error";
    }
    return "unknown";
}

inline std::string exchange(const std::shared_ptr<Stream>& stream, char sent, char expected) {
    const std::string payload(32U * 1024U, sent);
    std::size_t written = 0U;
    std::size_t received = 0U;
    std::size_t attempt = 4096U;
    const std::uint64_t deadline = platform::monotonic_ms() + 5000U;
    char buffer[4096];
    const auto failure = [&](const char* stage, IoStatus status) {
        std::ostringstream message;
        message << stage << " status=" << status_name(status) << " written=" << written
                << " received=" << received << " cause=" << stream->failure();
        return message.str();
    };
    while ((written < payload.size() || received < payload.size())
           && platform::monotonic_ms() < deadline) {
        if (written < payload.size() && stream->write_events()) {
            const WriteResult result = stream->write(payload.data() + written, attempt);
            if (result.status != IoStatus::Ok && result.status != IoStatus::WouldBlock)
                return failure("TLS write", result.status);
            if (result.status == IoStatus::Ok) {
                written += result.bytes;
                attempt = std::min<std::size_t>(4096U, payload.size() - written);
            }
        }
        const WriteResult transport = stream->progress_transport(IO_READ | IO_WRITE);
        if (transport.status == IoStatus::Error || transport.status == IoStatus::Eof)
            return failure("TLS transport", transport.status);
        if (stream->read_events() || stream->buffered_read()) {
            const ReadResult result = stream->read(buffer, sizeof(buffer));
            if (result.status != IoStatus::Ok && result.status != IoStatus::WouldBlock)
                return failure("TLS read", result.status);
            for (std::size_t i = 0U; i < result.bytes; ++i)
                if (buffer[i] != expected) {
                    std::ostringstream message;
                    message << "TLS data mismatch offset=" << (received + i) << " expected="
                            << static_cast<unsigned>(static_cast<unsigned char>(expected))
                            << " actual="
                            << static_cast<unsigned>(static_cast<unsigned char>(buffer[i]))
                            << " written=" << written << " received=" << received;
                    return message.str();
                }
            received += result.bytes;
        }
        std::this_thread::yield();
    }
    if (written != payload.size() || received != payload.size())
        return failure("TLS exchange deadline", IoStatus::WouldBlock);

    // SSL_write may accept plaintext while the final ciphertext is still in
    // the bounded BIO/socket queue. The real connection loop keeps servicing
    // transport_events; do the same before closing this test stream.
    while (stream->transport_events() & IO_WRITE) {
        if (platform::monotonic_ms() >= deadline)
            return failure("TLS transport drain deadline", IoStatus::WouldBlock);
        const WriteResult result = stream->progress_transport(IO_WRITE);
        if (result.status == IoStatus::Error || result.status == IoStatus::Eof)
            return failure("TLS transport drain", result.status);
        if (!result.bytes && (stream->transport_events() & IO_WRITE)) {
            const auto remaining = deadline - platform::monotonic_ms();
            if (wait_socket_writable(stream->native_fd(), static_cast<unsigned long>(remaining))
                <= 0)
                return failure("TLS transport drain wait", IoStatus::WouldBlock);
        }
    }
    return std::string();
}

} // namespace tls_shared_test

inline void test_tls_context_shared_across_connection_threads() {
    using namespace tls_shared_test;
    const DaemonConfig config = configuration();
    // The listener creates all sessions from the same immutable material. Each
    // session then moves to its own connection thread before any handshake I/O.
    std::shared_ptr<TlsContext> server_context = make_tls_server_context(config);
    std::shared_ptr<TlsContext> client_context = make_tls_test_broker_client_context(config);
    std::vector<std::shared_ptr<Stream>> servers;
    std::vector<std::shared_ptr<Stream>> clients;
    for (unsigned i = 0U; i < 8U; ++i) {
        SOCKET sockets[2];
        test_net::connected_pair(sockets);
        for (unsigned side = 0U; side < 2U; ++side) {
            TEST_ASSERT(socket_set_nonblocking(sockets[side], true));
            const int small = 4096;
            TEST_ASSERT_EQ(
                (setsockopt(
                    sockets[side],
                    SOL_SOCKET,
                    SO_SNDBUF,
                    reinterpret_cast<const char*>(&small),
                    sizeof(small)
                )),
                (0)
            );
        }
        servers.push_back(make_tls_server_stream(UniqueSocket(sockets[0]), server_context));
        clients.push_back(make_tls_client_stream(
            UniqueSocket(sockets[1]),
            client_context,
            i % 3U == 0U   ? ""
            : i % 3U == 1U ? "127.0.0.1"
                           : "localhost"
        ));
    }
    // Streams retain the immutable material after the listener gives up its
    // references; their connection threads own native session teardown.
    server_context.reset();
    client_context.reset();
    std::mutex mutex;
    std::condition_variable ready;
    unsigned waiting = 0U;
    bool start = false;
    std::vector<std::future<std::string>> workers;
    for (unsigned i = 0U; i < servers.size(); ++i) {
        const std::shared_ptr<Stream> streams[] = {servers[i], clients[i]};
        for (unsigned side = 0U; side < 2U; ++side) {
            const std::shared_ptr<Stream> stream = streams[side];
            workers.push_back(std::async(std::launch::async, [&, stream, side, i]() {
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    ++waiting;
                    ready.notify_all();
                    ready.wait(lock, [&]() { return start; });
                }
                const std::string result = exchange(stream, side ? 'c' : 's', side ? 's' : 'c');
                // Teardown, including native SSL/key/RNG ownership, also occurs
                // on the thread that ran this connection, not the listener.
                stream->close();
                if (result.empty())
                    return result;
                std::ostringstream message;
                message << "pair=" << i << " side=" << (side ? "client" : "server") << ' '
                        << result;
                return message.str();
            }));
        }
    }
    {
        std::unique_lock<std::mutex> lock(mutex);
        ready.wait(lock, [&]() { return waiting == workers.size(); });
        start = true;
        ready.notify_all();
    }
    std::string failures;
    for (std::size_t i = 0U; i < workers.size(); ++i) {
        const std::string failure = workers[i].get();
        if (!failure.empty()) {
            if (!failures.empty())
                failures += "; ";
            failures += failure;
        }
    }
    if (!failures.empty())
        TEST_FAIL_MESSAGE("shared TLS contexts failed: " + failures);
}
#endif
