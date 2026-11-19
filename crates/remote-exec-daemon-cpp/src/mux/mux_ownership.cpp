#include "mux/mux_ownership.h"

MuxOwnership::MuxOwnership(unsigned long max_forward_streams_per_broker)
    : max_forward_streams_per_broker_(max_forward_streams_per_broker) {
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

void MuxOwnership::expire_owner(const std::shared_ptr<MuxBrokerOwner>& owner) {
    owner->expired.store(true);
}
