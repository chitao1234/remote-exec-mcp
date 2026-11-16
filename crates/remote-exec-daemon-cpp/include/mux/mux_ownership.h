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

// Daemon-owned object ownership and per-broker quota accounting. The Rust and
// C++ daemons must enforce the same isolation rules.
class MuxOwnership {
public:
    MuxOwnership(
        unsigned long max_forward_streams_per_broker,
        std::uint64_t max_transcript_bytes_per_broker
    );

    bool record_session(
        const std::shared_ptr<MuxBrokerOwner>& owner,
        const std::string& daemon_session_id
    );
    void release_session(const std::string& daemon_session_id);
    bool session_registered(const std::string& daemon_session_id);
    bool check_session(
        const std::shared_ptr<MuxBrokerOwner>& owner,
        const std::string& daemon_session_id
    );

    bool reserve_forward(const std::string& broker_id, std::string* error);
    void release_forward(const std::string& broker_id);

    bool check_transcript(
        const std::shared_ptr<MuxBrokerOwner>& owner,
        const std::string& public_session_id,
        std::string* error
    );
    // Production transcript claims belong inside TranscriptStore::perform;
    // this ledger mutex never acquires the store mutex in the other direction.
    bool claim_transcript(
        const std::shared_ptr<MuxBrokerOwner>& owner,
        const std::string& public_session_id,
        std::string* error
    );
    bool add_transcript_bytes(
        const std::shared_ptr<MuxBrokerOwner>& owner,
        const std::string& public_session_id,
        std::uint64_t delta,
        std::string* error
    );
    void subtract_transcript_bytes(
        const std::string& broker_id,
        const std::string& public_session_id,
        std::uint64_t delta
    );
    void subtract_transcript_bytes_for_session(
        const std::string& public_session_id,
        std::uint64_t delta,
        const std::string& expected_token
    );
    void subtract_transcript_bytes_for_session(
        const std::string& public_session_id,
        std::uint64_t delta
    );
    std::string transcript_token(const std::string& public_session_id) const;
    std::uint64_t transcript_bytes_for_session(const std::string& public_session_id) const;
    std::uint64_t max_transcript_bytes_per_broker() const;
    void release_transcript(const std::string& public_session_id);
    void release_transcript(
        const std::string& public_session_id,
        const std::string& expected_token
    );
    void expire_owner(const std::shared_ptr<MuxBrokerOwner>& owner);

    MuxOwnership(const MuxOwnership&) = delete;
    MuxOwnership& operator=(const MuxOwnership&) = delete;

private:
    mutable BasicMutex mutex_;
    unsigned long max_forward_streams_per_broker_;
    std::uint64_t max_transcript_bytes_per_broker_;
    std::map<std::string, std::shared_ptr<MuxBrokerOwner>> session_owners_;
    struct TranscriptOwner {
        std::string principal;
        std::string token;
    };
    std::map<std::string, TranscriptOwner> transcript_owners_;
    std::map<std::string, unsigned long> forward_counts_;
    std::map<std::string, std::uint64_t> transcript_bytes_;
    std::map<std::string, std::uint64_t> session_transcript_bytes_;
};
