#pragma once

#include <string>
#include <vector>

struct TlsPeerPolicy {
    std::vector<unsigned char> pinned_leaf_der;
    std::vector<std::string> allowed_broker_ids;
    std::string expected_broker_id;
};

// The provider must first validate the certificate chain, time, usage, and
// (for clients) server name. This only enforces the configured leaf pin and
// broker principal policy. An identity is optional when no ID policy is set.
std::string authorize_tls_peer(
    const TlsPeerPolicy& policy,
    const std::vector<unsigned char>& leaf_der
);
