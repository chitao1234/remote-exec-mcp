#include "mux/mux_ownership.h"

MuxOwnership::MuxOwnership(
    unsigned long max_forward_streams_per_broker,
    std::uint64_t max_transcript_bytes_per_broker
)
    : max_forward_streams_per_broker_(max_forward_streams_per_broker),
      max_transcript_bytes_per_broker_(max_transcript_bytes_per_broker) {
}

bool MuxOwnership::record_session(
    const std::shared_ptr<MuxBrokerOwner>& owner,
    const std::string& daemon_session_id
) {
    BasicLockGuard lock(mutex_);
    if (!owner || owner->expired.load() || daemon_session_id.empty()) {
        return false;
    }
    session_owners_[daemon_session_id] = owner;
    return true;
}

void MuxOwnership::release_session(const std::string& daemon_session_id) {
    BasicLockGuard lock(mutex_);
    session_owners_.erase(daemon_session_id);
}

bool MuxOwnership::session_registered(const std::string& daemon_session_id) {
    BasicLockGuard lock(mutex_);
    const auto found = session_owners_.find(daemon_session_id);
    return found != session_owners_.end() && !found->second->expired.load();
}

bool MuxOwnership::check_session(
    const std::shared_ptr<MuxBrokerOwner>& owner,
    const std::string& daemon_session_id
) {
    BasicLockGuard lock(mutex_);
    const auto found = session_owners_.find(daemon_session_id);
    return owner && !owner->expired.load() && found != session_owners_.end()
           && found->second == owner;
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

bool MuxOwnership::check_transcript(
    const std::shared_ptr<MuxBrokerOwner>& resource_owner,
    const std::string& public_session_id,
    std::string* error
) {
    BasicLockGuard lock(mutex_);
    if (!resource_owner || resource_owner->expired.load()) {
        *error = "broker resource owner has expired";
        return false;
    }
    const auto& broker_id = resource_owner->token;
    const auto owner = transcript_owners_.find(public_session_id);
    if (owner != transcript_owners_.end()
        && (owner->second.principal != resource_owner->principal
            || (!owner->second.token.empty() && owner->second.token != broker_id))) {
        *error = "transcript belongs to another broker";
        return false;
    }
    return true;
}

bool MuxOwnership::claim_transcript(
    const std::shared_ptr<MuxBrokerOwner>& resource_owner,
    const std::string& public_session_id,
    std::string* error
) {
    BasicLockGuard lock(mutex_);
    if (!resource_owner || resource_owner->expired.load()) {
        *error = "broker resource owner has expired";
        return false;
    }
    const auto& broker_id = resource_owner->token;
    const auto owner = transcript_owners_.find(public_session_id);
    if (owner != transcript_owners_.end()
        && (owner->second.principal != resource_owner->principal
            || (!owner->second.token.empty() && owner->second.token != broker_id))) {
        *error = "transcript belongs to another broker";
        return false;
    }
    transcript_owners_[public_session_id] = {resource_owner->principal, broker_id};
    return true;
}

bool MuxOwnership::add_transcript_bytes(
    const std::shared_ptr<MuxBrokerOwner>& resource_owner,
    const std::string& public_session_id,
    std::uint64_t delta,
    std::string* error
) {
    BasicLockGuard lock(mutex_);
    if (!resource_owner || resource_owner->expired.load()) {
        *error = "broker resource owner has expired";
        return false;
    }
    const auto& broker_id = resource_owner->token;
    const auto owner = transcript_owners_.find(public_session_id);
    if (owner != transcript_owners_.end()
        && (owner->second.principal != resource_owner->principal
            || (!owner->second.token.empty() && owner->second.token != broker_id))) {
        *error = "transcript belongs to another broker";
        return false;
    }
    std::uint64_t& current = transcript_bytes_[broker_id];
    if (delta > max_transcript_bytes_per_broker_
        || current > max_transcript_bytes_per_broker_ - delta) {
        *error = "broker transcript byte quota is exhausted";
        return false;
    }
    current += delta;
    session_transcript_bytes_[public_session_id] += delta;
    transcript_owners_[public_session_id] = {resource_owner->principal, broker_id};
    return true;
}

void MuxOwnership::subtract_transcript_bytes(
    const std::string& broker_id,
    const std::string& public_session_id,
    std::uint64_t delta
) {
    BasicLockGuard lock(mutex_);
    const auto owner = transcript_owners_.find(public_session_id);
    if (owner == transcript_owners_.end() || owner->second.token != broker_id)
        return;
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
    std::uint64_t delta,
    const std::string& expected_token
) {
    BasicLockGuard lock(mutex_);
    const auto owner = transcript_owners_.find(public_session_id);
    if (owner == transcript_owners_.end() || owner->second.token != expected_token) {
        return;
    }
    const std::map<std::string, std::uint64_t>::iterator current =
        transcript_bytes_.find(owner->second.token);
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

void MuxOwnership::release_transcript(
    const std::string& public_session_id,
    const std::string& expected_token
) {
    BasicLockGuard lock(mutex_);
    const auto owner = transcript_owners_.find(public_session_id);
    if (owner == transcript_owners_.end() || owner->second.token != expected_token) {
        return;
    }
    const std::string broker_id = owner->second.token;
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

void MuxOwnership::expire_owner(const std::shared_ptr<MuxBrokerOwner>& owner) {
    BasicLockGuard lock(mutex_);
    owner->expired.store(true);
    const auto& owner_token = owner->token;
    for (auto& entry : transcript_owners_) {
        if (entry.second.token == owner_token) {
            session_transcript_bytes_.erase(entry.first);
            // The archive survives runtime expiry. Its stable principal keeps
            // authorization; only the retired runtime token/quota is released.
            entry.second.token.clear();
        }
    }
    transcript_bytes_.erase(owner_token);
}

std::string MuxOwnership::transcript_token(const std::string& id) const {
    BasicLockGuard lock(mutex_);
    const auto found = transcript_owners_.find(id);
    return found == transcript_owners_.end() ? std::string() : found->second.token;
}

void MuxOwnership::subtract_transcript_bytes_for_session(
    const std::string& id,
    std::uint64_t delta
) {
    subtract_transcript_bytes_for_session(id, delta, transcript_token(id));
}
void MuxOwnership::release_transcript(const std::string& id) {
    release_transcript(id, transcript_token(id));
}
