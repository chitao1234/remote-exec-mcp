#pragma once

#include <cstdint>
#include <map>
#include <string>

#include "platform/basic_mutex.h"

// Daemon-owned object ownership and per-broker quota accounting. The Rust and
// C++ daemons must enforce the same isolation rules.
class MuxOwnership {
public:
    MuxOwnership(
        unsigned long max_sessions_per_broker,
        unsigned long max_forward_streams_per_broker,
        std::uint64_t max_transcript_bytes_per_broker
    );

    bool reserve_session(const std::string& broker_id, std::string* error);
    void release_reservation(const std::string& broker_id);
    void record_session(const std::string& broker_id, const std::string& daemon_session_id);
    void release_session(const std::string& daemon_session_id);
    bool session_registered(const std::string& daemon_session_id);
    bool check_session(const std::string& broker_id, const std::string& daemon_session_id);
    unsigned long registered_session_count(const std::string& broker_id);

    bool reserve_forward(const std::string& broker_id, std::string* error);
    void release_forward(const std::string& broker_id);

    bool claim_transcript(
        const std::string& broker_id,
        const std::string& public_session_id,
        std::string* error
    );
    bool add_transcript_bytes(
        const std::string& broker_id,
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
        std::uint64_t delta
    );
    std::uint64_t transcript_bytes_for_session(const std::string& public_session_id) const;
    std::uint64_t max_transcript_bytes_per_broker() const;
    void release_transcript(const std::string& public_session_id);

    MuxOwnership(const MuxOwnership&) = delete;
    MuxOwnership& operator=(const MuxOwnership&) = delete;

private:
    mutable BasicMutex mutex_;
    unsigned long max_sessions_per_broker_;
    unsigned long max_forward_streams_per_broker_;
    std::uint64_t max_transcript_bytes_per_broker_;
    std::map<std::string, std::string> session_owners_;
    std::map<std::string, std::string> transcript_owners_;
    std::map<std::string, unsigned long> session_counts_;
    std::map<std::string, unsigned long> forward_counts_;
    std::map<std::string, std::uint64_t> transcript_bytes_;
    std::map<std::string, std::uint64_t> session_transcript_bytes_;
};
