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

bool MuxOwnership::reserve_session(const std::string& broker_id, std::string* error) {
    BasicLockGuard lock(mutex_);
    unsigned long& count = session_counts_[broker_id];
    if (count >= max_sessions_per_broker_) {
        *error = "broker session quota is exhausted";
        return false;
    }
    ++count;
    return true;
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

void MuxOwnership::record_session(
    const std::string& broker_id,
    const std::string& daemon_session_id
) {
    BasicLockGuard lock(mutex_);
    if (!daemon_session_id.empty()) {
        session_owners_[daemon_session_id] = broker_id;
    }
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

unsigned long MuxOwnership::registered_session_count(const std::string& broker_id) {
    BasicLockGuard lock(mutex_);
    unsigned long count = 0UL;
    for (std::map<std::string, std::string>::const_iterator it = session_owners_.begin();
         it != session_owners_.end();
         ++it) {
        if (it->second == broker_id) {
            ++count;
        }
    }
    return count;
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
    session_transcript_bytes_[public_session_id] += delta;
    if (transcript_owners_.find(public_session_id) == transcript_owners_.end()) {
        transcript_owners_[public_session_id] = broker_id;
    }
    return true;
}

void MuxOwnership::subtract_transcript_bytes(
    const std::string& broker_id,
    const std::string& public_session_id,
    std::uint64_t delta
) {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, std::uint64_t>::iterator current =
        transcript_bytes_.find(broker_id);
    if (current != transcript_bytes_.end()) {
        current->second = current->second > delta ? current->second - delta : 0U;
    }
    const std::map<std::string, std::uint64_t>::iterator session =
        session_transcript_bytes_.find(public_session_id);
    if (session != session_transcript_bytes_.end()) {
        session->second = session->second > delta ? session->second - delta : 0U;
    }
}

void MuxOwnership::subtract_transcript_bytes_for_session(
    const std::string& public_session_id,
    std::uint64_t delta
) {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, std::string>::iterator owner =
        transcript_owners_.find(public_session_id);
    if (owner == transcript_owners_.end()) {
        return;
    }
    const std::map<std::string, std::uint64_t>::iterator current =
        transcript_bytes_.find(owner->second);
    if (current != transcript_bytes_.end()) {
        current->second = current->second > delta ? current->second - delta : 0U;
        if (current->second == 0U) {
            transcript_bytes_.erase(current);
        }
    }
    const std::map<std::string, std::uint64_t>::iterator session =
        session_transcript_bytes_.find(public_session_id);
    if (session != session_transcript_bytes_.end()) {
        session->second = session->second > delta ? session->second - delta : 0U;
    }
}

std::uint64_t MuxOwnership::transcript_bytes_for_session(
    const std::string& public_session_id
) const {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, std::uint64_t>::const_iterator session =
        session_transcript_bytes_.find(public_session_id);
    return session == session_transcript_bytes_.end() ? 0U : session->second;
}

std::uint64_t MuxOwnership::max_transcript_bytes_per_broker() const {
    return max_transcript_bytes_per_broker_;
}

void MuxOwnership::release_transcript(const std::string& public_session_id) {
    BasicLockGuard lock(mutex_);
    const std::map<std::string, std::string>::iterator owner =
        transcript_owners_.find(public_session_id);
    if (owner == transcript_owners_.end()) {
        return;
    }
    const std::string broker_id = owner->second;
    transcript_owners_.erase(owner);
    const std::map<std::string, std::uint64_t>::iterator session =
        session_transcript_bytes_.find(public_session_id);
    if (session == session_transcript_bytes_.end()) {
        return;
    }
    const std::uint64_t bytes = session->second;
    session_transcript_bytes_.erase(session);
    const std::map<std::string, std::uint64_t>::iterator current =
        transcript_bytes_.find(broker_id);
    if (current != transcript_bytes_.end()) {
        current->second = current->second > bytes ? current->second - bytes : 0U;
        if (current->second == 0U) {
            transcript_bytes_.erase(current);
        }
    }
}
