#pragma once

#include <mutex>

#include <atomic>
#include <memory>

#include <cstdint>
#include <map>
#include <string>

#include "core/uuid.h"

// The lifetime of one principal's retained resources, shared across reconnects.
// A connection after expiry receives a different owner object.
struct MuxBrokerOwner {
    explicit MuxBrokerOwner(const std::string& value)
        : principal(value), token(generate_uuid()), expired_(false) {}
    bool is_expired() const { return expired_.load(); }
    void expire() { expired_.store(true); }
    const std::string principal;
    const std::string token;

private:
    std::atomic<bool> expired_;
};

// The lifetime of one installed transport. Queued work must hold this lease,
// not merely the principal's longer retained-resource owner.
struct MuxConnectionLease {
    // A query result derived from the lease and its retained-resource owner,
    // never a separately maintained lifecycle.
    enum class Availability { Available, Disconnected, OwnerExpired };

    MuxConnectionLease(std::uint64_t value, const std::shared_ptr<MuxBrokerOwner>& broker)
        : id(value), owner(broker), valid_(true) {}
    Availability availability() const {
        if (!owner || owner->is_expired())
            return Availability::OwnerExpired;
        return valid_.load() ? Availability::Available : Availability::Disconnected;
    }
    bool available() const { return availability() == Availability::Available; }
    void revoke() { valid_.store(false); }
    const std::uint64_t id;
    const std::shared_ptr<MuxBrokerOwner> owner;

private:
    std::atomic<bool> valid_;
};

// Per-owner forward admission. Transcript storage and retained-byte accounting
// belong entirely to TranscriptStore.
class MuxOwnership {
public:
    explicit MuxOwnership(unsigned long max_forward_streams_per_broker);

    bool reserve_forward(const std::string& broker_id, std::string* error);
    void release_forward(const std::string& broker_id);

    void expire_owner(const std::shared_ptr<MuxBrokerOwner>& owner);

    MuxOwnership(const MuxOwnership&) = delete;
    MuxOwnership& operator=(const MuxOwnership&) = delete;

private:
    mutable std::mutex mutex_;
    unsigned long max_forward_streams_per_broker_;
    std::map<std::string, unsigned long> forward_counts_;
};
