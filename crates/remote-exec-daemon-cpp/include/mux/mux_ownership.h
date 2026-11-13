#pragma once

#include <cstdint>
#include <map>
#include <string>

#include "platform/basic_mutex.h"

// Daemon-owned object ownership and per-broker quota accounting. The Rust and
// C++ daemons must enforce the same isolation rules.
class MuxOwnership {
public:
    struct StartAdmission {
        StartAdmission() : existing(false), daemon_session_id(), reserved(false) {}

        bool existing;
        std::string daemon_session_id;
        bool reserved;
    };

    MuxOwnership(
        unsigned long max_sessions_per_broker,
        unsigned long max_forward_streams_per_broker,
        std::uint64_t max_transcript_bytes_per_broker
    );

    bool admit_start(
        const std::string& broker_id,
        const std::string& creation_id,
        StartAdmission* admission,
        std::string* error
    );
    void record_started_session(
        const std::string& broker_id,
        const std::string& creation_id,
        const std::string& daemon_session_id
    );
    void abandon_creation(const std::string& creation_id);
    void release_reservation(const std::string& broker_id);
    void release_session(const std::string& daemon_session_id);
    bool session_registered(const std::string& daemon_session_id);
    bool check_session(const std::string& broker_id, const std::string& daemon_session_id);

    bool reserve_forward(const std::string& broker_id, std::string* error);
    void release_forward(const std::string& broker_id);

    bool claim_transcript(
        const std::string& broker_id,
        const std::string& public_session_id,
        std::string* error
    );
    bool check_transcript(const std::string& broker_id, const std::string& public_session_id);
    bool add_transcript_bytes(
        const std::string& broker_id,
        const std::string& public_session_id,
        std::uint64_t delta,
        std::string* error
    );
    void subtract_transcript_bytes(const std::string& broker_id, std::uint64_t delta);

    MuxOwnership(const MuxOwnership&) = delete;
    MuxOwnership& operator=(const MuxOwnership&) = delete;

private:
    struct CreationEntry {
        CreationEntry() : broker_id(), daemon_session_id(), established(false) {}

        std::string broker_id;
        std::string daemon_session_id;
        bool established;
    };

    mutable BasicMutex mutex_;
    unsigned long max_sessions_per_broker_;
    unsigned long max_forward_streams_per_broker_;
    std::uint64_t max_transcript_bytes_per_broker_;
    std::map<std::string, std::string> session_owners_;
    std::map<std::string, CreationEntry> creations_;
    std::map<std::string, std::string> transcript_owners_;
    std::map<std::string, unsigned long> session_counts_;
    std::map<std::string, unsigned long> forward_counts_;
    std::map<std::string, std::uint64_t> transcript_bytes_;
};
