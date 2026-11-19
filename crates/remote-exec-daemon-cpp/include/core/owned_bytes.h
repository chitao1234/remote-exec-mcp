#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

// Views never outlive the call or job which owns their backing.
struct ByteView {
    ByteView() : data(nullptr), size(0U) {}
    ByteView(const std::uint8_t* value, std::size_t length) : data(value), size(length) {}
    const std::uint8_t* data;
    std::size_t size;
};

// An owned, immutable byte sequence. A single consumer moves it; slicing is an
// explicit sharing operation. Headers and payloads can stay separate in memory.
class OwnedBytes {
public:
    OwnedBytes() = default;
    explicit OwnedBytes(std::vector<std::uint8_t>&& bytes) {
        if (bytes.empty())
            return;
        const auto storage = std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
        parts_.push_back(Part{storage, storage->data(), storage->size(), storage->capacity()});
        size_ = storage->size();
    }
    explicit OwnedBytes(std::string&& bytes) {
        if (bytes.empty())
            return;
        const auto storage = std::make_shared<const std::string>(std::move(bytes));
        parts_.push_back(
            Part{
                storage,
                reinterpret_cast<const std::uint8_t*>(storage->data()),
                storage->size(),
                storage->capacity()
            }
        );
        size_ = storage->size();
    }
    OwnedBytes(OwnedBytes&& other) noexcept
        : parts_(std::move(other.parts_)), size_(other.size_),
          keep_alive_(std::move(other.keep_alive_)) {
        other.parts_.clear();
        other.size_ = 0U;
    }
    OwnedBytes& operator=(OwnedBytes&& other) noexcept {
        if (this != &other) {
            parts_ = std::move(other.parts_);
            size_ = other.size_;
            keep_alive_ = std::move(other.keep_alive_);
            other.parts_.clear();
            other.size_ = 0U;
        }
        return *this;
    }
    OwnedBytes(const OwnedBytes&) = delete;
    OwnedBytes& operator=(const OwnedBytes&) = delete;

    static OwnedBytes copy(ByteView bytes) {
        return bytes.size
                   ? OwnedBytes(std::vector<std::uint8_t>(bytes.data, bytes.data + bytes.size))
                   : OwnedBytes();
    }
    // A short read does not hand its whole reusable socket allocation to a
    // delayed consumer. Full blocks still move without copying their payload.
    static OwnedBytes from_read(std::vector<std::uint8_t>& buffer, std::size_t length) {
        assert(length <= buffer.size());
        if (sparse_backing(length, buffer.capacity()))
            return copy(ByteView(buffer.data(), length));
        buffer.resize(length);
        return OwnedBytes(std::move(buffer));
    }
    bool empty() const { return size_ == 0U; }
    std::size_t size() const { return size_; }
    ByteView front() const {
        return parts_.empty() ? ByteView() : ByteView(parts_.front().data, parts_.front().size);
    }
    void copy_to(std::uint8_t* destination, std::size_t length) const {
        assert(length <= size_);
        for (const auto& part : parts_) {
            const auto take = std::min(length, part.size);
            std::copy(part.data, part.data + take, destination);
            destination += take;
            length -= take;
            if (!length)
                break;
        }
    }
    template <typename Visitor> void for_each(Visitor visitor) const {
        for (const auto& part : parts_)
            visitor(ByteView(part.data, part.size));
    }
    bool contiguous() const { return parts_.size() <= 1U; }
    void make_contiguous() {
        if (!contiguous())
            *this = OwnedBytes(flatten());
    }
    std::size_t retained_size() const {
        std::size_t total = 0U;
        for (std::size_t i = 0; i < parts_.size(); ++i) {
            bool seen = false;
            for (std::size_t j = 0; j < i; ++j)
                if (parts_[i].owner == parts_[j].owner)
                    seen = true;
            if (!seen)
                total += parts_[i].retained;
        }
        return total;
    }
    // Apply only at ingress queue handoff. Already retained output has a
    // separate release obligation which slicing/consumption must preserve.
    void compact_ingress() {
        if (!keep_alive_ && sparse_backing(size_, retained_size()))
            *this = OwnedBytes(flatten());
    }
    OwnedBytes slice(std::size_t offset, std::size_t length) const {
        assert(offset <= size_ && length <= size_ - offset);
        OwnedBytes result;
        if (!length)
            return result;
        result.keep_alive_ = keep_alive_;
        for (const auto& part : parts_) {
            if (offset >= part.size) {
                offset -= part.size;
                continue;
            }
            const auto take = std::min(length, part.size - offset);
            if (take) {
                result.parts_.push_back(Part{part.owner, part.data + offset, take, part.retained});
                result.size_ += take;
                length -= take;
            }
            offset = 0U;
            if (!length)
                break;
        }
        return result;
    }
    OwnedBytes take_prefix(std::size_t length) {
        if (length == size_)
            return std::move(*this);
        auto result = slice(0U, length);
        consume(length);
        return result;
    }
    void consume(std::size_t length) {
        assert(length <= size_);
        size_ -= length;
        while (length && !parts_.empty()) {
            auto& part = parts_.front();
            const auto take = std::min(length, part.size);
            part.data += take;
            part.size -= take;
            length -= take;
            if (!part.size)
                parts_.erase(parts_.begin());
        }
        if (!size_)
            keep_alive_.reset();
    }
    void append(OwnedBytes bytes) {
        // Slices of the same retained allocation may be assembled again.
        // Independent queue charges must still be joined before retention.
        assert(
            (!bytes.keep_alive_ || bytes.keep_alive_ == keep_alive_)
            && "join independent fragments before attaching queue retention"
        );
        size_ += bytes.size_;
        if (!parts_.empty() && !bytes.parts_.empty()
            && parts_.back().owner == bytes.parts_.front().owner
            && parts_.back().data + parts_.back().size == bytes.parts_.front().data) {
            parts_.back().size += bytes.parts_.front().size;
            bytes.parts_.erase(bytes.parts_.begin());
        }
        parts_.insert(
            parts_.end(),
            std::make_move_iterator(bytes.parts_.begin()),
            std::make_move_iterator(bytes.parts_.end())
        );
        bytes.clear();
    }
    void retain(std::shared_ptr<void> value) { keep_alive_ = std::move(value); }
    void clear() {
        parts_.clear();
        size_ = 0U;
        keep_alive_.reset();
    }
    // Contiguous codecs can borrow a single segment. A fragmented message is
    // assembled once, by its reader, rather than copied at every layer.
    std::vector<std::uint8_t> flatten() const {
        std::vector<std::uint8_t> result;
        result.reserve(size_);
        for (const auto& part : parts_)
            result.insert(result.end(), part.data, part.data + part.size);
        return result;
    }

private:
    static bool sparse_backing(std::size_t length, std::size_t retained) {
        return retained >= 16U * 1024U && length <= retained / 8U;
    }

    struct Part {
        std::shared_ptr<const void> owner;
        const std::uint8_t* data;
        std::size_t size;
        std::size_t retained;
    };
    std::vector<Part> parts_;
    std::size_t size_ = 0U;
    std::shared_ptr<void> keep_alive_;
};

// Stream-private ingress. Tiny reads accumulate in mutable storage rather than
// creating one immutable metadata node per byte. Once a frame spans reads, its
// known size selects a single assembly allocation; published views never borrow
// this mutable scratch.
class OwnedByteQueue {
public:
    void append(OwnedBytes bytes) {
        bytes.compact_ingress();
        if (ready_.empty() && tail_.empty() && !assembly_size_) {
            ready_ = std::move(bytes);
            return;
        }
        while (!bytes.empty()) {
            const auto part = bytes.front();
            if (tail_.empty() && !assembly_size_ && part.size >= BLOCK_SIZE) {
                ready_.append(bytes.take_prefix(part.size));
                continue;
            }
            const auto target = assembly_size_ ? assembly_size_ : BLOCK_SIZE;
            if (tail_.capacity() < target)
                tail_.reserve(target);
            const auto take = std::min(target - tail_.size(), part.size);
            tail_.insert(tail_.end(), part.data, part.data + take);
            bytes.consume(take);
            if (tail_.size() == target)
                freeze_tail();
        }
    }
    void begin_assembly(std::size_t frame_size) {
        assert(size() < frame_size);
        if (assembly_size_)
            return;
        std::vector<std::uint8_t> assembled;
        assembled.reserve(frame_size);
        ready_.for_each([&](ByteView part) {
            assembled.insert(assembled.end(), part.data, part.data + part.size);
        });
        assembled.insert(assembled.end(), tail_.begin(), tail_.end());
        ready_.clear();
        tail_.swap(assembled);
        assembly_size_ = frame_size;
    }
    std::size_t size() const { return ready_.size() + tail_.size(); }
    bool empty() const { return size() == 0U; }
    void copy_to(std::uint8_t* output, std::size_t length) const {
        assert(length <= size());
        const auto first = std::min(length, ready_.size());
        ready_.copy_to(output, first);
        if (length > first)
            std::copy(tail_.begin(), tail_.begin() + (length - first), output + first);
    }
    OwnedBytes take(std::size_t length) {
        assert(length <= size());
        if (length > ready_.size())
            freeze_tail();
        auto bytes = ready_.take_prefix(length);
        bytes.compact_ingress();
        // A small partial header must not pin the previous receive block.
        ready_.compact_ingress();
        return bytes;
    }
    OwnedBytes take_all() {
        freeze_tail();
        auto bytes = std::move(ready_);
        bytes.compact_ingress();
        return bytes;
    }
    void clear() {
        ready_.clear();
        tail_.clear();
        assembly_size_ = 0U;
    }

private:
    void freeze_tail() {
        if (!tail_.empty())
            ready_.append(OwnedBytes(std::move(tail_)));
        tail_.clear();
        assembly_size_ = 0U;
    }
    static constexpr std::size_t BLOCK_SIZE = 16U * 1024U;
    OwnedBytes ready_;
    std::vector<std::uint8_t> tail_;
    std::size_t assembly_size_ = 0U;
};
