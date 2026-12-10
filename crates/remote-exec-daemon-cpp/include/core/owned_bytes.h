#pragma once

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <new>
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
private:
    struct Part {
        Part() : owner(), data(nullptr), size(0U), retained(0U) {}
        Part(
            std::shared_ptr<const void> owner_value,
            const std::uint8_t* data_value,
            std::size_t size_value,
            std::size_t retained_value
        )
            : owner(std::move(owner_value)), data(data_value), size(size_value),
              retained(retained_value) {}

        std::shared_ptr<const void> owner;
        const std::uint8_t* data;
        std::size_t size;
        std::size_t retained;
    };

    struct MultiParts {
        MultiParts() : parts(), total_size(0U) {}
        MultiParts(MultiParts&& other) noexcept
            : parts(std::move(other.parts)), total_size(other.total_size) {
            other.total_size = 0U;
        }

        std::vector<Part> parts;
        std::size_t total_size;
    };

    union Storage {
        Storage() {}
        ~Storage() {}
        Part single;
        MultiParts multiple;
    };

public:
    OwnedBytes() : storage_(), multiple_(false), keep_alive_() { new (&storage_.single) Part(); }
    explicit OwnedBytes(std::vector<std::uint8_t>&& bytes) : OwnedBytes() {
        if (bytes.empty())
            return;
        const auto storage = std::make_shared<const std::vector<std::uint8_t>>(std::move(bytes));
        storage_.single = Part(storage, storage->data(), storage->size(), storage->capacity());
    }
    explicit OwnedBytes(std::string&& bytes) : OwnedBytes() {
        if (bytes.empty())
            return;
        const auto storage = std::make_shared<const std::string>(std::move(bytes));
        storage_.single = Part(
            storage,
            reinterpret_cast<const std::uint8_t*>(storage->data()),
            storage->size(),
            storage->capacity()
        );
    }
    OwnedBytes(OwnedBytes&& other) noexcept : OwnedBytes() { move_from(std::move(other)); }
    OwnedBytes& operator=(OwnedBytes&& other) noexcept {
        if (this != &other) {
            destroy_storage();
            multiple_ = false;
            new (&storage_.single) Part();
            keep_alive_.reset();
            move_from(std::move(other));
        }
        return *this;
    }
    OwnedBytes(const OwnedBytes&) = delete;
    OwnedBytes& operator=(const OwnedBytes&) = delete;
    ~OwnedBytes() { destroy_storage(); }

    static OwnedBytes copy(ByteView bytes) {
        if (!bytes.size)
            return OwnedBytes();
        assert(bytes.data != nullptr);
        std::vector<std::uint8_t> copy(bytes.size);
        std::memcpy(copy.data(), bytes.data, bytes.size);
        return OwnedBytes(std::move(copy));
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
    bool empty() const { return size() == 0U; }
    std::size_t size() const {
        return multiple_ ? storage_.multiple.total_size : storage_.single.size;
    }
    ByteView front() const {
        return !part_count() ? ByteView() : ByteView(part_at(0U).data, part_at(0U).size);
    }
    void copy_to(std::uint8_t* destination, std::size_t length) const {
        assert(length <= size());
        for (std::size_t index = 0U; index < part_count(); ++index) {
            const auto& part = part_at(index);
            const auto take = std::min(length, part.size);
            std::copy(part.data, part.data + take, destination);
            destination += take;
            length -= take;
            if (!length)
                break;
        }
    }
    template <typename Visitor> void for_each(Visitor visitor) const {
        for (std::size_t index = 0U; index < part_count(); ++index) {
            const auto& part = part_at(index);
            visitor(ByteView(part.data, part.size));
        }
    }
    bool contiguous() const { return part_count() <= 1U; }
    void make_contiguous() {
        if (!contiguous())
            *this = OwnedBytes(flatten());
    }
    std::size_t retained_size() const {
        // Contiguous slices of one backing are already joined by append_part().
        // Counting the remaining parts separately keeps this estimate cheap.
        std::size_t total = 0U;
        for (std::size_t i = 0U; i < part_count(); ++i)
            total += part_at(i).retained;
        return total;
    }
    // Apply only at ingress queue handoff. Already retained output has a
    // separate release obligation which slicing/consumption must preserve.
    void compact_ingress() {
        if (!keep_alive_ && sparse_backing(size(), retained_size()))
            *this = OwnedBytes(flatten());
    }
    OwnedBytes slice(std::size_t offset, std::size_t length) const {
        assert(offset <= size() && length <= size() - offset);
        OwnedBytes result;
        if (!length)
            return result;
        result.keep_alive_ = keep_alive_;
        for (std::size_t index = 0U; index < part_count(); ++index) {
            const auto& part = part_at(index);
            if (offset >= part.size) {
                offset -= part.size;
                continue;
            }
            const auto take = std::min(length, part.size - offset);
            if (take)
                result.append_part(Part(part.owner, part.data + offset, take, part.retained));
            length -= take;
            offset = 0U;
            if (!length)
                break;
        }
        return result;
    }
    OwnedBytes take_prefix(std::size_t length) {
        if (length == size())
            return std::move(*this);
        auto result = slice(0U, length);
        consume(length);
        return result;
    }
    void consume(std::size_t length) {
        assert(length <= size());
        while (length && part_count()) {
            auto& part = part_at(0U);
            const auto take = std::min(length, part.size);
            part.data += take;
            part.size -= take;
            length -= take;
            if (multiple_) {
                storage_.multiple.total_size -= take;
                if (!part.size)
                    storage_.multiple.parts.erase(storage_.multiple.parts.begin());
            } else if (!part.size) {
                part = Part();
            }
        }
        if (!size())
            keep_alive_.reset();
    }
    void append(OwnedBytes bytes) {
        // Slices of the same retained allocation may be assembled again.
        // Independent queue charges must still be joined before retention.
        assert(
            (!bytes.keep_alive_ || bytes.keep_alive_ == keep_alive_)
            && "join independent fragments before attaching queue retention"
        );
        if (bytes.multiple_) {
            for (auto& part : bytes.storage_.multiple.parts)
                append_part(std::move(part));
        } else if (bytes.storage_.single.size) {
            append_part(std::move(bytes.storage_.single));
        }
        bytes.clear();
    }
    void retain(std::shared_ptr<void> value) { keep_alive_ = std::move(value); }
    void clear() {
        if (multiple_) {
            storage_.multiple.parts.clear();
            storage_.multiple.total_size = 0U;
        } else {
            storage_.single = Part();
        }
        keep_alive_.reset();
    }
    // Contiguous codecs can borrow a single segment. A fragmented message is
    // assembled once, by its reader, rather than copied at every layer.
    std::vector<std::uint8_t> flatten() const {
        std::vector<std::uint8_t> result;
        result.reserve(size());
        for (std::size_t index = 0U; index < part_count(); ++index) {
            const auto& part = part_at(index);
            result.insert(result.end(), part.data, part.data + part.size);
        }
        return result;
    }

private:
    static bool sparse_backing(std::size_t length, std::size_t retained) {
        return retained >= 16U * 1024U && length <= retained / 8U;
    }

    std::size_t part_count() const {
        if (multiple_)
            return storage_.multiple.parts.size();
        return storage_.single.size ? 1U : 0U;
    }
    const Part& part_at(std::size_t index) const {
        assert(index < part_count());
        return multiple_ ? storage_.multiple.parts[index] : storage_.single;
    }
    Part& part_at(std::size_t index) {
        assert(index < part_count());
        return multiple_ ? storage_.multiple.parts[index] : storage_.single;
    }
    void append_part(Part&& part) {
        if (!part.size)
            return;
        if (!multiple_) {
            if (!storage_.single.size) {
                storage_.single = std::move(part);
                return;
            }
            if (storage_.single.owner == part.owner
                && storage_.single.data + storage_.single.size == part.data) {
                storage_.single.size += part.size;
                return;
            }

            const std::size_t combined_size = storage_.single.size + part.size;
            MultiParts expanded;
            expanded.parts.reserve(2U);
            expanded.parts.push_back(std::move(storage_.single));
            expanded.parts.push_back(std::move(part));
            expanded.total_size = combined_size;
            storage_.single.~Part();
            new (&storage_.multiple) MultiParts(std::move(expanded));
            multiple_ = true;
            return;
        }

        const std::size_t appended_size = part.size;
        auto& parts = storage_.multiple.parts;
        if (!parts.empty() && parts.back().owner == part.owner
            && parts.back().data + parts.back().size == part.data) {
            parts.back().size += part.size;
        } else {
            parts.push_back(std::move(part));
        }
        storage_.multiple.total_size += appended_size;
    }
    void destroy_storage() {
        if (multiple_)
            storage_.multiple.~MultiParts();
        else
            storage_.single.~Part();
    }
    void move_from(OwnedBytes&& other) noexcept {
        keep_alive_ = std::move(other.keep_alive_);
        if (other.multiple_) {
            storage_.single.~Part();
            new (&storage_.multiple) MultiParts(std::move(other.storage_.multiple));
            multiple_ = true;
            other.storage_.multiple.~MultiParts();
            new (&other.storage_.single) Part();
            other.multiple_ = false;
        } else {
            storage_.single = std::move(other.storage_.single);
            other.storage_.single = Part();
        }
    }

    Storage storage_;
    bool multiple_;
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
