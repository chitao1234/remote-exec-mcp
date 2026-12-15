#pragma once

#include "tls/features.h"

#ifdef REMOTE_EXEC_CPP_HAS_OPENSSL
#include "tls/openssl_compat.h"

#include <openssl/pem.h>
#include <openssl/x509v3.h>

#include "platform/path_utils.h"
#include "platform/scoped_file.h"
#include "test_mux_peer.h"
#include "test_tls_handshake_timeout.h"

namespace tls_mux_principal_test {

inline void write_client_certificate(const std::string& key_path, const test_fs::path& path) {
    // Reuse the bundle's test key and trust only this temporary certificate
    // on the server side. No CA key or OpenSSL executable is needed at runtime.
    ScopedFile key_file(path_utils::open_file(key_path, "rb"));
    TEST_ASSERT(key_file.valid());
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        PEM_read_PrivateKey(key_file.get(), nullptr, nullptr, nullptr),
        &EVP_PKEY_free
    );
    TEST_ASSERT(key);
    std::unique_ptr<X509, decltype(&X509_free)> certificate(X509_new(), &X509_free);
    TEST_ASSERT(certificate);
    X509* cert = certificate.get();
    TEST_ASSERT_EQ((X509_set_version(cert, 2)), (1));
    TEST_ASSERT_EQ((ASN1_INTEGER_set(X509_get_serialNumber(cert), 1)), (1));
    TEST_ASSERT(X509_gmtime_adj(X509_get_notBefore(cert), -86400L));
    TEST_ASSERT(X509_gmtime_adj(X509_get_notAfter(cert), 86400L));
    TEST_ASSERT_EQ((X509_set_pubkey(cert, key.get())), (1));
    auto* subject = X509_get_subject_name(cert);
    const unsigned char common_name[] = "mux-test-broker";
    TEST_ASSERT_EQ(
        (X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC, common_name, -1, -1, 0)),
        (1)
    );
    TEST_ASSERT_EQ((X509_set_issuer_name(cert, subject)), (1));
    char san[] =
        "URI:remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-0000000000a1";
    std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)> names(
        X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name, san),
        &X509_EXTENSION_free
    );
    TEST_ASSERT(names && X509_add_ext(cert, names.get(), -1) == 1);
    TEST_ASSERT(X509_sign(cert, key.get(), EVP_sha256()) > 0);
    ScopedFile pem(path_utils::open_file(path.string(), "wb"));
    TEST_ASSERT(pem.valid());
    TEST_ASSERT_EQ((PEM_write_X509(pem.get(), cert)), (1));
    TEST_ASSERT_EQ((pem.close()), (0));
}

inline void check_hello(
    const std::shared_ptr<TlsContext>& server_context,
    const std::shared_ptr<TlsContext>& client_context,
    const DaemonConfig& config,
    const char* hello_id,
    bool expect_welcome
) {
    using namespace test_mux_peer;
    SOCKET pair[2];
    test_net::connected_pair(pair);
    TEST_ASSERT(socket_set_nonblocking(pair[0], true));
    TEST_ASSERT(socket_set_nonblocking(pair[1], true));
    const auto server = make_tls_server_stream(UniqueSocket(pair[0]), server_context);
    const auto peer = make_tls_client_stream(UniqueSocket(pair[1]), client_context, "localhost");
    AppMetadata metadata;
    metadata.daemon_instance_id = "tls-principal-instance";
    MuxSession::Options options;
    options.config = &config;
    options.metadata = &metadata;
    options.allowed_brokers = config.allowed_brokers;
    EventLoop loop;
    const auto connection = std::make_shared<MuxConnection>(1U, 0U, server, loop, nullptr, options);
    connection->start("");
    std::thread owner([&]() { loop.run(); });

    TEST_ASSERT(tls_timeout_test::native_ping(peer));
    on_loop(loop, [&]() {
        TEST_ASSERT_EQ(
            (server->authenticated_broker_id()),
            ("00000000-0000-4000-8000-0000000000a1")
        );
    });

    Connection client(Mode::Client);
    std::uint32_t control;
    TEST_ASSERT(client.open_stream(&control));
    const auto hello = request_frame(MessageKind::Hello, hello_body(hello_id));
    TEST_ASSERT(client.write_stream(control, hello.data(), hello.size()));
    const auto outgoing = client.take_output();
    std::size_t sent = 0U;
    remote_exec::mux::EnvelopeReader incoming;
    remote_exec::mux::Envelope welcome;
    const bool received = tls_timeout_test::stream_operation(peer, [&]() {
        if (sent < outgoing.size()) {
            const auto write = peer->write(
                reinterpret_cast<const char*>(outgoing.data() + sent),
                outgoing.size() - sent
            );
            if (write.status != IoStatus::Ok)
                return write.status;
            sent += write.bytes;
        }
        char buffer[4096];
        const auto read = peer->read(buffer, sizeof(buffer));
        if (read.status != IoStatus::Ok)
            return read.status;
        client.on_input(reinterpret_cast<const std::uint8_t*>(buffer), read.bytes);
        for (auto& event : client.take_events()) {
            if (event.type == EventType::StreamData && event.stream_id == control)
                TEST_ASSERT(incoming.append(std::move(event.data)));
        }
        const auto status = incoming.next(0U, &welcome);
        TEST_ASSERT_NE((status), (remote_exec::mux::EnvelopeStatus::Invalid));
        return status == remote_exec::mux::EnvelopeStatus::Ok ? IoStatus::Ok : IoStatus::WouldBlock;
    });

    TEST_ASSERT_EQ((sent), (outgoing.size()));
    TEST_ASSERT_EQ((received), (expect_welcome));
    if (received) {
        TEST_ASSERT_EQ((welcome.kind), (MessageKind::Welcome));
        const auto result = decode_welcome(welcome.body.flatten());
        TEST_ASSERT_EQ((result.daemon_id), (config.daemon_id));
    }
    on_loop(loop, [&]() {
        TEST_ASSERT_EQ((connection->closed()), (!expect_welcome));
        connection->close();
        loop.stop();
    });
    owner.join();
}

inline void run() {
    const auto root = test_fs::unique_test_root("cpp-tls-mux-principal");
    const auto certificate = root / "broker.pem";
    auto config = tls_shared_test::configuration();
    write_client_certificate(config.reverse_tls_key_pem, certificate);
    config.tls_ca_pem = certificate.string();
    config.reverse_tls_cert_pem = certificate.string();
    auto client_config = config;
    // Both Hello IDs pass the allowlist. The certificate binds only the first.
    config.allowed_brokers = {
        "00000000-0000-4000-8000-0000000000a1",
        "00000000-0000-4000-8000-0000000000b2"
    };
    const auto server_context = make_tls_server_context(config);
    const auto client_context = make_tls_test_broker_client_context(client_config);
    check_hello(
        server_context,
        client_context,
        config,
        "00000000-0000-4000-8000-0000000000a1",
        true
    );
    check_hello(
        server_context,
        client_context,
        config,
        "00000000-0000-4000-8000-0000000000b2",
        false
    );
    config.allowed_brokers.clear();
    const auto unrestricted_context = make_tls_server_context(config);
    check_hello(
        unrestricted_context,
        client_context,
        config,
        "00000000-0000-4000-8000-0000000000b2",
        false
    );
    test_fs::remove_all(root);
}

} // namespace tls_mux_principal_test
#endif
