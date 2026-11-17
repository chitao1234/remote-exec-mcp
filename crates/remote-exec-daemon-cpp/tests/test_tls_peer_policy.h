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
inline Bytes certificate(const std::vector<std::string>& uris, bool duplicate_extension = false) {
    Bytes names;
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

} // namespace tls_policy_test

inline void run_tls_peer_policy_tests() {
    using namespace tls_policy_test;
    const std::string broker = "urn:remote-exec:broker:broker-a";
    const Bytes good = certificate(std::vector<std::string>(1U, broker));
    const Bytes anonymous = certificate(std::vector<std::string>());
    TlsPeerPolicy policy;
    TEST_ASSERT(authorize_tls_peer(policy, anonymous).empty());
    policy.pinned_leaf_der = good;
    TEST_ASSERT(authorize_tls_peer(policy, good).empty());
    TEST_ASSERT(rejected(policy, anonymous));
    policy.pinned_leaf_der.clear();
    policy.expected_broker_id = "broker-a";
    TEST_ASSERT(authorize_tls_peer(policy, good) == "broker-a");
    TEST_ASSERT(rejected(policy, anonymous));
    TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(2U, broker))));
    TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(1U, broker), true)));
    TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(1U, "urn:other:broker-a"))));
    TEST_ASSERT(
        rejected(policy, certificate(std::vector<std::string>(1U, "urn:remote-exec:broker:")))
    );
    std::string invalid = broker;
    invalid.push_back('\0');
    invalid += "suffix";
    TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(1U, invalid))));
    invalid = broker + static_cast<char>(0xffU);
    TEST_ASSERT(rejected(policy, certificate(std::vector<std::string>(1U, invalid))));
    policy.allowed_broker_ids.push_back("broker-b");
    TEST_ASSERT(rejected(policy, good));
    policy.expected_broker_id.clear();
    TEST_ASSERT(rejected(policy, good));
    policy.allowed_broker_ids.push_back("broker-a");
    TEST_ASSERT(authorize_tls_peer(policy, good) == "broker-a");
    policy.expected_broker_id = "broker-b";
    TEST_ASSERT(rejected(policy, good));
    policy.allowed_broker_ids.clear();
    policy.expected_broker_id = std::string(200U, 'b');
    const Bytes long_id = certificate(
        std::vector<std::string>(1U, "urn:remote-exec:broker:" + policy.expected_broker_id)
    );
    TEST_ASSERT(authorize_tls_peer(policy, long_id) == policy.expected_broker_id);
    policy.expected_broker_id = "broker-a";
    // Every truncated certificate, including a partial long-form length, fails
    // without reading beyond the bytes supplied by the TLS provider.
    for (std::size_t size = 0; size < good.size(); ++size)
        TEST_ASSERT(rejected(policy, Bytes(good.begin(), good.begin() + size)));
    Bytes trailing = good;
    trailing.push_back(0U);
    TEST_ASSERT(rejected(policy, trailing));
    const unsigned char indefinite[] = {0x30U, 0x80U, 0U, 0U};
    TEST_ASSERT(rejected(policy, Bytes(indefinite, indefinite + sizeof(indefinite))));
    const unsigned char oversized[] =
        {0x30U, 0x88U, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU, 0xffU};
    TEST_ASSERT(rejected(policy, Bytes(oversized, oversized + sizeof(oversized))));
}
