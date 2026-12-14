#include "tls/tls_peer_policy.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <utility>

#include "core/text_utils.h"
#include "core/uuid.h"

namespace {

// Only walk the DER certificate envelope and URI GeneralNames. Native TLS
// libraries still own all X.509 validation. Older PolarSSL/mbedTLS parsers
// discard URI SANs, so their parsed SAN lists cannot enforce our ID policy.
class DerReader {
public:
    DerReader(const unsigned char* data, std::size_t size) : data_(data), size_(size) {}

    bool empty() const { return size_ == 0U; }

    DerReader next(unsigned char& tag) {
        if (size_ < 2U)
            malformed();
        tag = *data_++;
        --size_;
        if ((tag & 0x1fU) == 0x1fU)
            malformed();
        std::size_t length = *data_++;
        --size_;
        if (length & 0x80U) {
            const std::size_t bytes = length & 0x7fU;
            if (!bytes || bytes > sizeof(std::size_t) || bytes > size_ || !*data_)
                malformed();
            length = 0U;
            for (std::size_t i = 0; i < bytes; ++i)
                length = (length << 8U) | *data_++;
            size_ -= bytes;
            if (length < 128U)
                malformed();
        }
        if (length > size_)
            malformed();
        DerReader value(data_, length);
        data_ += length;
        size_ -= length;
        return value;
    }

    DerReader expect(unsigned char expected) {
        unsigned char tag;
        DerReader value = next(tag);
        if (tag != expected)
            malformed();
        return value;
    }

    void end() const {
        if (!empty())
            malformed();
    }

    bool matches(const unsigned char* bytes, std::size_t length) const {
        return size_ == length && std::memcmp(data_, bytes, length) == 0;
    }

    std::vector<unsigned char> bytes() const {
        return std::vector<unsigned char>(data_, data_ + size_);
    }

    std::string uri() const {
        for (std::size_t i = 0; i < size_; ++i) {
            if (!data_[i] || data_[i] > 0x7fU)
                malformed();
        }
        return std::string(reinterpret_cast<const char*>(data_), size_);
    }

private:
    static void malformed() { throw std::runtime_error("malformed TLS certificate identity DER"); }
    const unsigned char* data_;
    std::size_t size_;
};

struct SubjectAlternativeNames {
    std::vector<std::pair<TlsPrincipalRole, std::string>> principals;
    std::vector<std::string> dns_names;
    std::vector<std::vector<unsigned char>> ip_addresses;
};

void append_names(DerReader extensions, SubjectAlternativeNames& result) {
    DerReader sequence = extensions.expect(0x30U);
    extensions.end();
    const unsigned char san_oid[] = {0x55U, 0x1dU, 0x11U};
    const std::string broker_prefix = "remote-exec://remote-exec.invalid/broker/";
    const std::string daemon_prefix = "remote-exec://remote-exec.invalid/daemon/";
    while (!sequence.empty()) {
        DerReader extension = sequence.expect(0x30U);
        const DerReader oid = extension.expect(0x06U);
        unsigned char tag;
        DerReader value = extension.next(tag);
        if (tag == 0x01U)
            value = extension.next(tag);
        if (tag != 0x04U)
            throw std::runtime_error("malformed TLS certificate extension");
        extension.end();
        if (!oid.matches(san_oid, sizeof(san_oid)))
            continue;
        DerReader names = value.expect(0x30U);
        value.end();
        while (!names.empty()) {
            DerReader name = names.next(tag);
            if (tag == 0x87U) {
                const auto address = name.bytes();
                if (address.size() != 4U && address.size() != 16U)
                    throw std::runtime_error("malformed TLS certificate IP address SAN");
                result.ip_addresses.push_back(address);
                continue;
            }
            if (tag == 0x82U) {
                result.dns_names.push_back(name.uri());
                continue;
            }
            if (tag != 0x86U)
                continue;
            const std::string uri = name.uri();
            const bool broker = uri.compare(0U, broker_prefix.size(), broker_prefix) == 0;
            if (broker || uri.compare(0U, daemon_prefix.size(), daemon_prefix) == 0) {
                const auto id = uri.substr(broker ? broker_prefix.size() : daemon_prefix.size());
                if (!is_canonical_uuid(id))
                    throw std::runtime_error("invalid TLS principal id");
                result.principals.push_back(
                    std::make_pair(broker ? TlsPrincipalRole::Broker : TlsPrincipalRole::Daemon, id)
                );
            }
        }
    }
}

SubjectAlternativeNames certificate_names(const std::vector<unsigned char>& der) {
    DerReader input(der.data(), der.size());
    DerReader certificate = input.expect(0x30U);
    input.end();
    DerReader tbs = certificate.expect(0x30U);
    (void)certificate.expect(0x30U); // Signature algorithm and signature are native-verified.
    (void)certificate.expect(0x03U);
    certificate.end();
    unsigned char tag;
    (void)tbs.next(tag);
    if (tag == 0xa0U)
        (void)tbs.expect(0x02U); // Explicit version, then serial number.
    else if (tag != 0x02U)
        throw std::runtime_error("malformed TLS certificate serial number");
    for (unsigned i = 0; i < 5U; ++i)
        (void)tbs.expect(0x30U); // Signature, issuer, validity, subject, public key.
    SubjectAlternativeNames names;
    bool extensions_seen = false;
    while (!tbs.empty()) {
        DerReader field = tbs.next(tag);
        if (tag == 0xa3U && !extensions_seen) {
            append_names(field, names);
            extensions_seen = true;
            tbs.end();
        } else if ((tag != 0x81U && tag != 0x82U) || extensions_seen) {
            throw std::runtime_error("malformed TLS certificate optional field");
        }
    }
    return names;
}

std::vector<unsigned char> ipv4_bytes(const std::string& name) {
    std::vector<unsigned char> result;
    std::size_t position = 0U;
    while (position < name.size() && result.size() < 4U) {
        const std::size_t start = position;
        unsigned value = 0U;
        while (position < name.size() && name[position] >= '0' && name[position] <= '9') {
            value = value * 10U + static_cast<unsigned>(name[position++] - '0');
            if (position - start > 3U || value > 255U)
                return std::vector<unsigned char>();
        }
        if (position == start || (position - start > 1U && name[start] == '0'))
            return std::vector<unsigned char>();
        result.push_back(static_cast<unsigned char>(value));
        if (position == name.size())
            return result.size() == 4U ? result : std::vector<unsigned char>();
        if (name[position++] != '.')
            return std::vector<unsigned char>();
    }
    return std::vector<unsigned char>();
}

} // namespace

std::string require_tls_principal(
    const std::vector<unsigned char>& leaf_der,
    TlsPrincipalRole expected_role
) {
    const auto principals = certificate_names(leaf_der).principals;
    if (principals.size() != 1U)
        throw std::runtime_error("TLS certificate must carry exactly one remote-exec principal");
    if (principals.front().first != expected_role)
        throw std::runtime_error("TLS certificate principal has the wrong application role");
    return principals.front().second;
}

void validate_tls_daemon_identity(
    const std::vector<unsigned char>& leaf_der,
    const std::string& daemon_id
) {
    if (require_tls_principal(leaf_der, TlsPrincipalRole::Daemon) != daemon_id)
        throw std::runtime_error("TLS certificate daemon principal does not match daemon_id");
}

std::string authorize_tls_peer(
    const TlsPeerPolicy& policy,
    const std::vector<unsigned char>& leaf_der
) {
    if (!policy.pinned_leaf_der.empty() && policy.pinned_leaf_der != leaf_der)
        throw std::runtime_error("pinned TLS peer certificate mismatch");
    const std::string principal = require_tls_principal(leaf_der, policy.expected_role);
    if (!policy.allowed_broker_ids.empty()
        && std::find(policy.allowed_broker_ids.begin(), policy.allowed_broker_ids.end(), principal)
               == policy.allowed_broker_ids.end())
        throw std::runtime_error("TLS client broker principal is not allowlisted");
    if (!policy.expected_broker_id.empty() && principal != policy.expected_broker_id)
        throw std::runtime_error("TLS server broker principal does not match expected id");
    return principal;
}

std::vector<unsigned char> tls_server_name_ip_address(const std::string& name) {
    typedef std::vector<unsigned char> Bytes;
    if (name.size() > 45U)
        return Bytes();
    if (name.find(':') == std::string::npos)
        return ipv4_bytes(name);
    Bytes address;
    std::size_t compressed = std::string::npos;
    std::size_t position = 0U;
    if (!name.empty() && name[0] == ':') {
        if (name.size() < 2U || name[1] != ':')
            return Bytes();
        compressed = 0U;
        position = 2U;
    }
    while (position < name.size()) {
        const std::size_t colon = name.find(':', position);
        const std::string group = name.substr(position, colon - position);
        if (group.find('.') != std::string::npos) {
            if (colon != std::string::npos)
                return Bytes();
            const Bytes tail = ipv4_bytes(group);
            if (tail.empty())
                return Bytes();
            address.insert(address.end(), tail.begin(), tail.end());
            break;
        }
        if (group.empty() || group.size() > 4U)
            return Bytes();
        unsigned value = 0U;
        for (std::size_t i = 0; i < group.size(); ++i) {
            const char c = group[i];
            const unsigned digit = c >= '0' && c <= '9'   ? static_cast<unsigned>(c - '0')
                                   : c >= 'a' && c <= 'f' ? static_cast<unsigned>(c - 'a') + 10U
                                   : c >= 'A' && c <= 'F' ? static_cast<unsigned>(c - 'A') + 10U
                                                          : 16U;
            if (digit == 16U)
                return Bytes();
            value = (value << 4U) | digit;
        }
        address.push_back(static_cast<unsigned char>(value >> 8U));
        address.push_back(static_cast<unsigned char>(value & 0xffU));
        if (address.size() > 16U)
            return Bytes();
        if (colon == std::string::npos)
            break;
        position = colon + 1U;
        if (position == name.size())
            return Bytes();
        if (name[position] == ':') {
            if (compressed != std::string::npos)
                return Bytes();
            compressed = address.size();
            ++position;
        }
    }
    if (compressed != std::string::npos) {
        if (address.size() >= 16U)
            return Bytes();
        address.insert(address.begin() + compressed, 16U - address.size(), 0U);
    }
    return address.size() == 16U ? address : Bytes();
}

void verify_tls_peer_dns_name(
    const std::vector<unsigned char>& leaf_der,
    const std::string& expected_name
) {
    const auto expected = lowercase_ascii(expected_name);
    const auto names = certificate_names(leaf_der);
    for (const auto& name : names.dns_names) {
        const auto pattern = lowercase_ascii(name);
        if (pattern.find('*') == std::string::npos && pattern == expected)
            return;
        const auto dot = expected.find('.');
        if (pattern.compare(0U, 2U, "*.") == 0 && pattern.find('*', 1U) == std::string::npos
            && pattern.find('.', 2U) != std::string::npos && dot != std::string::npos && dot != 0U
            && expected.compare(dot, std::string::npos, pattern, 1U, std::string::npos) == 0)
            return;
    }
    throw std::runtime_error("TLS peer certificate DNS SAN mismatch");
}

void verify_tls_peer_ip_address(
    const std::vector<unsigned char>& leaf_der,
    const std::vector<unsigned char>& expected_ip
) {
    if (expected_ip.size() != 4U && expected_ip.size() != 16U)
        throw std::runtime_error("invalid expected TLS peer IP address");
    const auto names = certificate_names(leaf_der);
    if (std::find(names.ip_addresses.begin(), names.ip_addresses.end(), expected_ip)
        == names.ip_addresses.end())
        throw std::runtime_error("TLS peer certificate IP address SAN mismatch");
}
