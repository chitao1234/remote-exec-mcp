#pragma once

#include <atomic>
#include <memory>

#include <cstdint>
#include <map>
#include <string>

#include "core/state_lock.h"
#include "platform/basic_mutex.h"

// The lifetime of one principal's retained resources, shared across reconnects.
// A connection after expiry receives a different owner object.
struct MuxBrokerOwner {
    explicit MuxBrokerOwner(const std::string& value)
        : principal(value), token(generate_uuid()), expired(false) {}
    const std::string principal;
    const std::string token;
    std::atomic<bool> expired;
};

// The lifetime of one installed transport. Queued work must hold this lease,
// not merely the principal's longer retained-resource owner.
struct MuxConnectionLease {
    MuxConnectionLease(std::uint64_t value, const std::shared_ptr<MuxBrokerOwner>& broker)
        : id(value), owner(broker), valid(true) {}
    const std::uint64_t id;
    const std::shared_ptr<MuxBrokerOwner> owner;
    std::atomic<bool> valid;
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
    mutable BasicMutex mutex_;
    unsigned long max_forward_streams_per_broker_;
    std::map<std::string, unsigned long> forward_counts_;
};
