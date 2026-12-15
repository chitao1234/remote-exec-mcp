#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class TlsPrincipalRole : std::uint8_t { Broker, Daemon };

struct TlsPeerPolicy {
    std::vector<unsigned char> pinned_leaf_der;
    std::vector<std::string> allowed_broker_ids;
    std::string expected_broker_id;
    TlsPrincipalRole expected_role = TlsPrincipalRole::Broker;
};

// The provider must first validate the certificate chain, time, usage, and
// any configured endpoint name. Every TLS peer has exactly one authenticated
// application identity, independently of optional pins and ID constraints.
std::string authorize_tls_peer(
    const TlsPeerPolicy& policy,
    const std::vector<unsigned char>& leaf_der
);

std::string require_tls_principal(
    const std::vector<unsigned char>& leaf_der,
    TlsPrincipalRole expected_role
);

void validate_tls_daemon_identity(
    const std::vector<unsigned char>& leaf_der,
    const std::string& daemon_id
);

// Parse numeric server names without newer Winsock APIs or DNS lookups. A DNS
// name returns an empty vector; a valid literal returns 4 or 16 network bytes.
std::vector<unsigned char> tls_server_name_ip_address(const std::string& server_name);

// Require a DNS SAN, with an optional whole-label wildcard in the certificate.
void verify_tls_peer_dns_name(
    const std::vector<unsigned char>& leaf_der,
    const std::string& expected_name
);

// Numeric names match only an iPAddress SAN, never a DNS SAN or the subject CN.
void verify_tls_peer_ip_address(
    const std::vector<unsigned char>& leaf_der,
    const std::vector<unsigned char>& expected_ip
);
