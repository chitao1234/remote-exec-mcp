#include "mux/mux_ownership.h"

MuxOwnership::MuxOwnership(
    unsigned long max_sessions_per_broker,
    unsigned long max_forward_streams_per_broker,
    std::uint64_t max_transcript_bytes_per_broker
)
    : max_sessions_per_broker_(max_sessions_per_broker),
      max_forward_streams_per_broker_(max_forward_streams_per_broker),
      max_transcript_bytes_per_broker_(max_transcript_bytes_per_broker) {
}

bool MuxOwnership::admit_start(
    const std::string& broker_id,
    const std::string& creation_id,
    StartAdmission* admission,
    std::string* error
) {
    BasicLockGuard lock(mutex_);
    if (!creation_id.empty()) {
        const std::map<std::string, CreationEntry>::const_iterator existing =
            creations_.find(creation_id);
        if (existing != creations_.end()) {
            if (existing->second.broker_id != broker_id) {
                *error = "creation id belongs to another broker";
                return false;
            }
            if (!existing->second.established) {
                *error = "session creation is already in progress";
                return false;
            }
            admission->existing = true;
            admission->daemon_session_id = existing->second.daemon_session_id;
            return true;
        }
    }

    unsigned long& count = session_counts_[broker_id];
    if (count >= max_sessions_per_broker_) {
        *error = "broker session quota is exhausted";
        return false;
    }
    ++count;
    admission->reserved = true;

    if (!creation_id.empty()) {
        CreationEntry entry;
        entry.broker_id = broker_id;
        creations_[creation_id] = entry;
    }
    return true;
}

void MuxOwnership::record_started_session(
    const std::string& broker_id,
    const std::string& creation_id,
    const std::string& daemon_session_id
) {
    BasicLockGuard lock(mutex_);
    if (daemon_session_id.empty()) {
        return;
    }
    session_owners_[daemon_session_id] = broker_id;
    if (!creation_id.empty()) {
        CreationEntry& entry = creations_[creation_id];
        entry.broker_id = broker_id;
        entry.daemon_session_id = daemon_session_id;
        entry.established = true;
    }
}

void MuxOwnership::release_reservation(const std::string& broker_id) {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, unsigned long>::iterator count = session_counts_.find(broker_id);
    if (count == session_counts_.end()) {
        return;
    }
    if (count->second > 0UL) {
        --count->second;
    }
    if (count->second == 0UL) {
        session_counts_.erase(count);
    }
}

void MuxOwnership::abandon_creation(const std::string& creation_id) {
    if (creation_id.empty()) {
        return;
    }
    BasicLockGuard lock(mutex_);
    creations_.erase(creation_id);
}

void MuxOwnership::release_session(const std::string& daemon_session_id) {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, std::string>::iterator owner =
        session_owners_.find(daemon_session_id);
    if (owner == session_owners_.end()) {
        return;
    }
    const std::string broker_id = owner->second;
    session_owners_.erase(owner);
    const std::map<std::string, unsigned long>::iterator count = session_counts_.find(broker_id);
    if (count != session_counts_.end()) {
        if (count->second > 0UL) {
            --count->second;
        }
        if (count->second == 0UL) {
            session_counts_.erase(count);
        }
    }
    std::map<std::string, CreationEntry>::iterator creation = creations_.begin();
    while (creation != creations_.end()) {
        if (creation->second.daemon_session_id == daemon_session_id) {
            creations_.erase(creation++);
        } else {
            ++creation;
        }
    }
}

bool MuxOwnership::session_registered(const std::string& daemon_session_id) {
    BasicLockGuard lock(mutex_);
    return session_owners_.find(daemon_session_id) != session_owners_.end();
}

bool MuxOwnership::check_session(
    const std::string& broker_id,
    const std::string& daemon_session_id
) {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, std::string>::const_iterator owner =
        session_owners_.find(daemon_session_id);
    return owner != session_owners_.end() && owner->second == broker_id;
}

bool MuxOwnership::reserve_forward(const std::string& broker_id, std::string* error) {
    BasicLockGuard lock(mutex_);
    unsigned long& count = forward_counts_[broker_id];
    if (count >= max_forward_streams_per_broker_) {
        *error = "broker forward stream quota is exhausted";
        return false;
    }
    ++count;
    return true;
}

void MuxOwnership::release_forward(const std::string& broker_id) {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, unsigned long>::iterator count = forward_counts_.find(broker_id);
    if (count == forward_counts_.end()) {
        return;
    }
    if (count->second > 0UL) {
        --count->second;
    }
    if (count->second == 0UL) {
        forward_counts_.erase(count);
    }
}

bool MuxOwnership::claim_transcript(
    const std::string& broker_id,
    const std::string& public_session_id,
    std::string* error
) {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, std::string>::iterator owner =
        transcript_owners_.find(public_session_id);
    if (owner != transcript_owners_.end() && owner->second != broker_id) {
        *error = "transcript belongs to another broker";
        return false;
    }
    transcript_owners_[public_session_id] = broker_id;
    return true;
}

bool MuxOwnership::check_transcript(
    const std::string& broker_id,
    const std::string& public_session_id
) {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, std::string>::const_iterator owner =
        transcript_owners_.find(public_session_id);
    return owner != transcript_owners_.end() && owner->second == broker_id;
}

bool MuxOwnership::add_transcript_bytes(
    const std::string& broker_id,
    const std::string& public_session_id,
    std::uint64_t delta,
    std::string* error
) {
    BasicLockGuard lock(mutex_);
    std::uint64_t& current = transcript_bytes_[broker_id];
    if (delta > max_transcript_bytes_per_broker_
        || current > max_transcript_bytes_per_broker_ - delta) {
        *error = "broker transcript byte quota is exhausted";
        return false;
    }
    current += delta;
    if (transcript_owners_.find(public_session_id) == transcript_owners_.end()) {
        transcript_owners_[public_session_id] = broker_id;
    }
    return true;
}

void MuxOwnership::subtract_transcript_bytes(const std::string& broker_id, std::uint64_t delta) {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, std::uint64_t>::iterator current =
        transcript_bytes_.find(broker_id);
    if (current == transcript_bytes_.end()) {
        return;
    }
    current->second = current->second > delta ? current->second - delta : 0U;
}
