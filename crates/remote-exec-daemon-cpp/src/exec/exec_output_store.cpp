#include "exec/exec_output_store.h"

#include <algorithm>

namespace {

const std::size_t MAX_RETAINED_GAPS = 64U;

std::size_t floor_utf8_boundary(const std::string& text, std::size_t index) {
    if (index >= text.size()) {
        return text.size();
    }
    while (index > 0U && (static_cast<unsigned char>(text[index]) & 0xC0U) == 0x80U) {
        --index;
    }
    return index;
}

} // namespace

ExecOutputStore::ExecOutputStore(std::size_t window_bytes)
    : mutex_(), buffer_(), earliest_offset_(0U), total_bytes_(0U), window_bytes_(window_bytes),
      finished_(false), exit_code_(0), signaled_(false), wall_time_ms_(0U), gaps_(),
      retention_active_(false), retention_floor_(0U) {
}

void ExecOutputStore::append(const std::string& text) {
    if (text.empty()) {
        return;
    }
    BasicLockGuard lock(mutex_);
    buffer_.append(text);
    total_bytes_ += static_cast<std::uint64_t>(text.size());
    if (buffer_.size() <= window_bytes_) {
        return;
    }
    std::size_t drop = buffer_.size() - window_bytes_;
    drop = floor_utf8_boundary(buffer_, drop);
    if (drop == 0U) {
        return;
    }
    record_gap(earliest_offset_, earliest_offset_ + drop);
    buffer_.erase(0U, drop);
    earliest_offset_ += static_cast<std::uint64_t>(drop);
}

void ExecOutputStore::trim_to(std::uint64_t through_offset) {
    BasicLockGuard lock(mutex_);
    if (through_offset <= earliest_offset_) {
        return;
    }
    std::uint64_t target = std::min(through_offset, total_bytes_);
    if (retention_active_) {
        target = std::min(target, retention_floor_);
    }
    if (target <= earliest_offset_) {
        return;
    }
    std::size_t drop = static_cast<std::size_t>(target - earliest_offset_);
    drop = std::min(drop, buffer_.size());
    drop = floor_utf8_boundary(buffer_, drop);
    if (drop == 0U) {
        return;
    }
    buffer_.erase(0U, drop);
    earliest_offset_ += static_cast<std::uint64_t>(drop);
}

void ExecOutputStore::finish(int exit_code, bool signaled, std::uint64_t wall_time_ms) {
    BasicLockGuard lock(mutex_);
    finished_ = true;
    exit_code_ = exit_code;
    signaled_ = signaled;
    wall_time_ms_ = wall_time_ms;
}

void ExecOutputStore::set_retention_floor(std::uint64_t offset) {
    BasicLockGuard lock(mutex_);
    retention_active_ = true;
    retention_floor_ = std::min(std::max(offset, earliest_offset_), total_bytes_);
}

void ExecOutputStore::clear_retention_floor() {
    BasicLockGuard lock(mutex_);
    retention_active_ = false;
    retention_floor_ = total_bytes_;
}

std::uint64_t ExecOutputStore::earliest_offset() const {
    BasicLockGuard lock(mutex_);
    return earliest_offset_;
}

std::uint64_t ExecOutputStore::total_bytes() const {
    BasicLockGuard lock(mutex_);
    return total_bytes_;
}

bool ExecOutputStore::finished() const {
    BasicLockGuard lock(mutex_);
    return finished_;
}

ExecOutputStore::Snapshot ExecOutputStore::snapshot() const {
    BasicLockGuard lock(mutex_);
    Snapshot result;
    result.earliest_offset = earliest_offset_;
    result.total_bytes = total_bytes_;
    result.finished = finished_;
    result.exit_code = exit_code_;
    result.signaled = signaled_;
    result.wall_time_ms = wall_time_ms_;
    result.gaps = gaps_;
    return result;
}

ExecOutputStore::ReadResult ExecOutputStore::read(
    std::uint64_t from_offset,
    std::size_t max_bytes
) const {
    BasicLockGuard lock(mutex_);
    ReadResult result;
    const std::uint64_t from = std::max(from_offset, earliest_offset_);
    if (from >= total_bytes_ || max_bytes == 0U) {
        result.from_offset = std::min(from, total_bytes_);
        return result;
    }
    const std::size_t start = static_cast<std::size_t>(from - earliest_offset_);
    if (start >= buffer_.size()) {
        result.from_offset = total_bytes_;
        return result;
    }
    std::size_t end = std::min(buffer_.size(), start + max_bytes);
    if (end < buffer_.size()) {
        end = floor_utf8_boundary(buffer_, end);
    }
    if (end < start) {
        end = start;
    }
    result.bytes.assign(buffer_, start, end - start);
    result.from_offset = earliest_offset_ + static_cast<std::uint64_t>(start);
    return result;
}

void ExecOutputStore::record_gap(std::uint64_t from_offset, std::uint64_t to_offset) {
    if (from_offset >= to_offset) {
        return;
    }
    if (!gaps_.empty() && gaps_.back().to_offset == from_offset) {
        gaps_.back().to_offset = to_offset;
    } else {
        gaps_.push_back(ExecOutputGap(from_offset, to_offset));
    }
    if (gaps_.size() > MAX_RETAINED_GAPS) {
        gaps_.erase(
            gaps_.begin(),
            gaps_.begin() + static_cast<std::ptrdiff_t>(gaps_.size() - MAX_RETAINED_GAPS)
        );
    }
}
