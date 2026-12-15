#pragma once

#include <stdexcept>
#include <string>
#include <vector>

#include "test_assert.h"
#include "tls/tls_peer_policy.h"

namespace tls_policy_test {

typedef std::vector<unsigned char> Bytes;

inline Bytes der(unsigned char tag, const Bytes& value) {
    Bytes result(1U, tag);
    if (value.size() < 128U) {
        result.push_back(static_cast<unsigned char>(value.size()));
    } else {
        Bytes length;
        for (std::size_t remaining = value.size(); remaining; remaining >>= 8U)
            length.insert(length.begin(), static_cast<unsigned char>(remaining & 0xffU));
        result.push_back(static_cast<unsigned char>(0x80U | length.size()));
        result.insert(result.end(), length.begin(), length.end());
    }
    result.insert(result.end(), value.begin(), value.end());
    return result;
}

inline void append(Bytes& into, const Bytes& value) {
    into.insert(into.end(), value.begin(), value.end());
}

// Synthetic envelope tests only the identity walker. TLS integration tests use
// signed certificates and exercise the native chain/name/usage validation too.
inline Bytes certificate(
    const std::vector<std::string>& uris,
    bool duplicate_extension = false,
    const Bytes& other_names = Bytes()
) {
    Bytes names = other_names;
    for (std::size_t i = 0; i < uris.size(); ++i)
        append(names, der(0x86U, Bytes(uris[i].begin(), uris[i].end())));
    const unsigned char oid[] = {0x55U, 0x1dU, 0x11U};
    Bytes extension = der(0x06U, Bytes(oid, oid + sizeof(oid)));
    append(extension, der(0x04U, der(0x30U, names)));
    Bytes extensions = der(0x30U, extension);
    if (duplicate_extension)
        append(extensions, der(0x30U, extension));
    Bytes tbs = der(0xa0U, der(0x02U, Bytes(1U, 2U)));
    append(tbs, der(0x02U, Bytes(1U, 1U)));
    for (unsigned i = 0; i < 5U; ++i)
        append(tbs, der(0x30U, Bytes()));
    append(tbs, der(0xa3U, der(0x30U, extensions)));
    Bytes envelope = der(0x30U, tbs);
    append(envelope, der(0x30U, Bytes()));
    append(envelope, der(0x03U, Bytes(1U, 0U)));
    return der(0x30U, envelope);
}

inline bool rejected(const TlsPeerPolicy& policy, const Bytes& certificate) {
    try {
        (void)authorize_tls_peer(policy, certificate);
        return false;
    } catch (const std::runtime_error&) {
        return true;
    }
}

inline bool ip_rejected(const Bytes& certificate, const Bytes& address) {
    try {
        verify_tls_peer_ip_address(certificate, address);
        return false;
    } catch (const std::runtime_error&) {
        return true;
    }
}

inline bool dns_rejected(const Bytes& certificate, const std::string& name) {
    try {
        verify_tls_peer_dns_name(certificate, name);
        return false;
    } catch (const std::runtime_error&) {
        return true;
    }
}

} // namespace tls_policy_test

inline void run_tls_peer_policy_tests() {
    using namespace tls_policy_test;
    const unsigned char ipv4[] = {127U, 0U, 0U, 1U};
    const Bytes loopback4(ipv4, ipv4 + sizeof(ipv4));
    Bytes loopback6(16U, 0U);
    loopback6.back() = 1U;
    TEST_ASSERT_EQ((tls_server_name_ip_address("127.0.0.1")), (loopback4));
    TEST_ASSERT_EQ((tls_server_name_ip_address("::1")), (loopback6));
    TEST_ASSERT_EQ((tls_server_name_ip_address("0:0:0:0:0:0:0:1")), (loopback6));
    TEST_ASSERT_EQ((tls_server_name_ip_address("::")), (Bytes(16U, 0U)));
    const Bytes mapped = tls_server_name_ip_address("::ffff:192.0.2.128");
    TEST_ASSERT_EQ((mapped), (tls_server_name_ip_address("0:0:0:0:0:FFFF:c000:0280")));
    TEST_ASSERT(mapped.size() == 16U && mapped[10] == 255U && mapped[15] == 128U);
    const char* non_ip[] = {
        "localhost",
        "",
        "1.2.3",
        "256.1.2.3",
        "1.2.3.4.",
        "01.2.3.4",
        ":1",
        "1:",
        "1:::2",
        "1::2::3",
        "1:2:3:4:5:6:7:8:9",
        "1:2:3:4:5:6:7",
        "1:2:3:4:5:6:7:8::",
        "::gg",
        "::12345",
        "::ffff:300.1.1.1",
        "::1%eth0"
    };
    for (std::size_t i = 0; i < sizeof(non_ip) / sizeof(non_ip[0]); ++i)
        TEST_ASSERT(tls_server_name_ip_address(non_ip[i]).empty());
    const Bytes ip_certificate =
        certificate(std::vector<std::string>(), false, der(0x87U, loopback4));
    verify_tls_peer_ip_address(ip_certificate, loopback4);
    TEST_ASSERT(ip_rejected(ip_certificate, loopback6));
    const Bytes ipv6_certificate =
        certificate(std::vector<std::string>(), false, der(0x87U, loopback6));
    verify_tls_peer_ip_address(ipv6_certificate, loopback6);
    const std::string ip_text = "127.0.0.1";
    const Bytes dns_only = certificate(
        std::vector<std::string>(),
        false,
        der(0x82U, Bytes(ip_text.begin(), ip_text.end()))
    );
    TEST_ASSERT(ip_rejected(dns_only, loopback4));
    TEST_ASSERT(ip_rejected(certificate(std::vector<std::string>()), loopback4));
    TEST_ASSERT(ip_rejected(ip_certificate, Bytes()));
    const std::string wildcard = "*.example.test";
    const Bytes wildcard_certificate = certificate(
        std::vector<std::string>(),
        false,
        der(0x82U, Bytes(wildcard.begin(), wildcard.end()))
    );
    verify_tls_peer_dns_name(wildcard_certificate, "NODE.example.test");
    TEST_ASSERT(dns_rejected(wildcard_certificate, "nested.node.example.test"));
    TEST_ASSERT(dns_rejected(wildcard_certificate, "node.example.test.invalid"));
    TEST_ASSERT(dns_rejected(ip_certificate, "localhost"));
    const std::string prefix = "remote-exec://remote-exec.invalid/broker/";
    const std::string broker = prefix + "00000000-0000-4000-8000-0000000000a1";
    const Bytes good = certificate(std::vector<std::string>(1U, broker));
    const Bytes anonymous = certificate(std::vector<std::string>());
    TlsPeerPolicy policy;
    TEST_ASSERT(rejected(policy, anonymous));
    TEST_ASSERT_EQ((authorize_tls_peer(policy, good)), ("00000000-0000-4000-8000-0000000000a1"));
    TEST_ASSERT(rejected(
        policy,
        certificate(
            {broker,
             "remote-exec://remote-exec.invalid/daemon/00000000-0000-4000-8000-0000000000d1"}
        )
    ));
    validate_tls_daemon_identity(
        certificate(
            {"remote-exec://remote-exec.invalid/daemon/00000000-0000-4000-8000-0000000000d1"}
        ),
        "00000000-0000-4000-8000-0000000000d1"
    );
    policy.pinned_leaf_der = good;
    TEST_ASSERT_EQ((authorize_tls_peer(policy, good)), ("00000000-0000-4000-8000-0000000000a1"));
    TEST_ASSERT(rejected(policy, anonymous));
    policy.pinned_leaf_der.clear();
    policy.expected_broker_id = "00000000-0000-4000-8000-0000000000a1";
    TEST_ASSERT_EQ((authorize_tls_peer(policy, good)), ("00000000-0000-4000-8000-0000000000a1"));
    TEST_ASSERT(rejected(policy, anonymous));
    TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(2U, broker))));
    TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(1U, broker), true)));
    TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(1U, "urn:other:broker-a"))));
    const char* unrelated[] = {
        "urn:remote-exec:broker:broker-a",
        "remote-exec://other.invalid/broker/broker-a",
        "remote-exec://remote-exec.invalid.evil/broker/broker-a",
        "remote-exec://remote-exec.invalid:443/broker/broker-a",
        "remote-exec://user@remote-exec.invalid/broker/broker-a",
        "remote-exec://REMOTE-EXEC.INVALID/broker/broker-a",
        "remote-exec://remote-exec.invalid/daemon/00000000-0000-4000-8000-0000000000b2",
        "remote-exec://remote-exec.invalid/broker-a",
        "https://remote-exec.invalid/broker/broker-a"
    };
    for (const auto uri : unrelated)
        TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(1U, uri))));
    const char* invalid_ids[] = {
        "",
        ".",
        "..",
        "a/b",
        "a?query",
        "a#fragment",
        "%61",
        "a%2fb",
        "a:b",
        "a@b",
        "a b",
        "a\\b",
        "a\tb",
        "a\nb",
        "a+b",
        "a=b",
        "broker-a",
        "a",
        "A-Z_a.z~09-",
        ".a",
        "a.",
        "...",
        "~",
        "000000000000400080000000000000a1",
        "00000000-0000-4000-8000-0000000000A1",
        "{00000000-0000-4000-8000-0000000000a1}",
        "urn:uuid:00000000-0000-4000-8000-0000000000a1",
        "00000000-0000-4000-8000-0000000000g1",
        "00000000_0000-4000-8000-0000000000a1",
        "00000000-0000-4000-8000-0000000000a1/"
    };
    for (const auto id : invalid_ids) {
        policy.expected_broker_id = id;
        // Even a policy which happens to match malformed text cannot turn it
        // into a principal. A valid companion must not conceal that error.
        policy.allowed_broker_ids = {"00000000-0000-4000-8000-0000000000a1"};
        const auto malformed = prefix + id;
        TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(1U, malformed))));
        policy.expected_broker_id = "00000000-0000-4000-8000-0000000000a1";
        TEST_ASSERT(rejected(policy, certificate({broker, malformed})));
    }
    policy.allowed_broker_ids.clear();
    const char* valid_ids[] = {
        "00000000-0000-4000-8000-0000000000a1",
        "00000000-0000-4000-8000-0000000000b2",
        "ffffffff-ffff-ffff-ffff-ffffffffffff",
        "00000000-0000-0000-0000-000000000000"
    };
    for (const auto id : valid_ids) {
        policy.expected_broker_id = id;
        TEST_ASSERT_EQ((authorize_tls_peer(policy, certificate({prefix + id}))), (id));
    }
    policy.expected_broker_id = "00000000-0000-4000-8000-0000000000a1";
    TEST_ASSERT(rejected(policy, certificate({broker, unrelated[6]})));
    TEST_ASSERT(
        rejected(policy, certificate({broker, "remote-exec://remote-exec.invalid/daemon/.."}))
    );
    std::string invalid = broker;
    invalid.push_back('\0');
    invalid += "suffix";
    TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(1U, invalid))));
    invalid = broker + static_cast<char>(0xffU);
    TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(1U, invalid))));
    policy.allowed_broker_ids.push_back("00000000-0000-4000-8000-0000000000b2");
    TEST_ASSERT(rejected(policy, good));
    policy.expected_broker_id.clear();
    TEST_ASSERT(rejected(policy, good));
    policy.allowed_broker_ids.push_back("00000000-0000-4000-8000-0000000000a1");
    TEST_ASSERT_EQ((authorize_tls_peer(policy, good)), ("00000000-0000-4000-8000-0000000000a1"));
    policy.expected_broker_id = "00000000-0000-4000-8000-0000000000b2";
    TEST_ASSERT(rejected(policy, good));
    policy.allowed_broker_ids.clear();
    policy.expected_broker_id = std::string(200U, 'b');
    const Bytes long_id =
        certificate(std::vector<std::string>(1U, prefix + policy.expected_broker_id));
    TEST_ASSERT(rejected(policy, long_id));
    policy.expected_broker_id = "00000000-0000-4000-8000-0000000000a1";
    // Every truncated certificate, including a partial long-form length, fails
    // without reading beyond the bytes supplied by the TLS provider.
    for (std::size_t size = 0; size < good.size(); ++size)
        TEST_ASSERT(rejected(policy, Bytes(good.begin(), good.begin() + size)));
    for (std::size_t size = 0; size < long_id.size(); ++size)
        TEST_ASSERT(rejected(policy, Bytes(long_id.begin(), long_id.begin() + size)));
    Bytes trailing = good;
    trailing.push_back(0U);
    TEST_ASSERT(rejected(policy, trailing));
    const unsigned char indefinite[] = {0x30U, 0x80U, 0U, 0U};
    TEST_ASSERT(rejected(policy, Bytes(indefinite, indefinite + sizeof(indefinite))));
    const unsigned char oversized[] =
        {0x30U, 0x88U, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU};
    TEST_ASSERT(rejected(policy, Bytes(oversized, oversized + sizeof(oversized))));
}
