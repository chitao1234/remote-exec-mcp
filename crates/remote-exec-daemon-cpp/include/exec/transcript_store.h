#pragma once

#include "generated/wire_types.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "platform/basic_mutex.h"

struct TranscriptGap {
    TranscriptGap() : from_offset(0U), to_offset(0U), reason() {}
    TranscriptGap(std::uint64_t from, std::uint64_t to, const std::string& why)
        : from_offset(from), to_offset(to), reason(why) {}

    std::uint64_t from_offset;
    std::uint64_t to_offset;
    std::string reason;
};

struct TranscriptOpenResult {
    TranscriptOpenResult()
        : path(), received_offset(0U), total_bytes(0U), earliest_offset(0U), seal() {}

    std::string path;
    std::uint64_t received_offset;
    std::uint64_t total_bytes;
    std::uint64_t earliest_offset;
    std::shared_ptr<const remote_exec::wire::TranscriptSeal> seal;
};

struct TranscriptRotation {
    TranscriptRotation() : session_id(), freed_bytes(0U), removed(false) {}
    TranscriptRotation(const std::string& id, std::uint64_t freed, bool was_removed = false)
        : session_id(id), freed_bytes(freed), removed(was_removed) {}

    std::string session_id;
    std::uint64_t freed_bytes;
    bool removed;
};

// Bounded agent-facing transcript store for the daemon transcript sink.
class TranscriptStore {
public:
    struct Config {
        Config()
            : dir(), per_session_bytes(16U * 1024U * 1024U), max_entries(64U),
              total_bytes(1024U * 1024U * 1024U), ttl_seconds(24U * 60U * 60U) {}

        std::string dir;
        std::uint64_t per_session_bytes;
        std::uint64_t max_entries;
        std::uint64_t total_bytes;
        std::uint64_t ttl_seconds;
    };

    explicit TranscriptStore(const Config& config);

    TranscriptStore(const TranscriptStore&) = delete;
    TranscriptStore& operator=(const TranscriptStore&) = delete;

    bool open_session(const std::string& id, TranscriptOpenResult* result, std::string* error);
    bool append(
        const std::string& id,
        std::uint64_t from_offset,
        const std::string& bytes,
        std::vector<TranscriptRotation>* rotations,
        std::string* error
    );
    bool record_gap(
        const std::string& id,
        std::uint64_t from_offset,
        std::uint64_t to_offset,
        const std::string& reason,
        std::string* error
    );
    bool read(
        const std::string& id,
        std::uint64_t from_offset,
        std::size_t max_bytes,
        std::string* bytes,
        std::uint64_t* from,
        std::uint64_t* total_bytes,
        std::uint64_t* earliest_offset,
        std::string* error,
        std::uint64_t* file_offset = nullptr
    );
    bool rotate_for_quota(
        const std::string& id,
        std::uint64_t max_free,
        std::uint64_t* freed_bytes,
        std::string* error
    );
    bool seal(
        const std::string& id,
        const remote_exec::wire::TranscriptSeal& value,
        std::string* error
    );
    bool offsets(
        const std::string& id,
        std::uint64_t* earliest_offset,
        std::uint64_t* total_bytes,
        std::string* error
    ) const;

    class Locked {
    public:
        bool open_session(const std::string& id, TranscriptOpenResult* result, std::string* error);
        bool append(
            const std::string& id,
            std::uint64_t from_offset,
            const std::string& bytes,
            std::vector<TranscriptRotation>* rotations,
            std::string* error
        );
        bool record_gap(
            const std::string& id,
            std::uint64_t from_offset,
            std::uint64_t to_offset,
            const std::string& reason,
            std::string* error
        );
        bool read(
            const std::string& id,
            std::uint64_t from_offset,
            std::size_t max_bytes,
            std::string* bytes,
            std::uint64_t* from,
            std::uint64_t* total_bytes,
            std::uint64_t* earliest_offset,
            std::string* error,
            std::uint64_t* file_offset = nullptr
        );
        bool rotate_for_quota(
            const std::string& id,
            std::uint64_t max_free,
            std::uint64_t* freed_bytes,
            std::string* error
        );
        bool seal(
            const std::string& id,
            const remote_exec::wire::TranscriptSeal& value,
            std::string* error
        );
        bool offsets(
            const std::string& id,
            std::uint64_t* earliest_offset,
            std::uint64_t* total_bytes,
            std::string* error
        ) const;

    private:
        friend class TranscriptStore;
        Locked(
            TranscriptStore& store,
            const std::function<void(const std::vector<TranscriptRotation>&)>& on_rotations
        )
            : store_(store), on_rotations_(on_rotations) {}
        void reconcile();
        TranscriptStore& store_;
        const std::function<void(const std::vector<TranscriptRotation>&)>& on_rotations_;
        std::vector<TranscriptRotation> rotations_;
    };

    // Execute a single synchronous operation after its cancellation/lease check.
    // No caller may retain the stack view or invoke locking public APIs here.
    bool perform(
        const std::function<bool()>& active,
        const std::function<void(const std::vector<TranscriptRotation>&)>& on_rotations,
        const std::function<void(Locked&)>& operation
    );

private:
    struct Entry {
        Entry()
            : id(), path(), total_bytes(0U), earliest_offset(0U), seal(), created_at_ms(0U),
              last_touched_ms(0U), gaps() {}

        std::string id;
        std::string path;
        std::uint64_t total_bytes;
        std::uint64_t earliest_offset;
        std::shared_ptr<const remote_exec::wire::TranscriptSeal> seal;
        std::uint64_t created_at_ms;
        std::uint64_t last_touched_ms;
        std::vector<TranscriptGap> gaps;
    };

    bool open_session_locked(
        const std::string& id,
        TranscriptOpenResult* result,
        std::string* error,
        std::vector<TranscriptRotation>* rotations = nullptr
    );
    bool append_locked(
        const std::string& id,
        std::uint64_t from_offset,
        const std::string& bytes,
        std::vector<TranscriptRotation>* rotations,
        std::string* error
    );
    bool record_gap_locked(
        const std::string& id,
        std::uint64_t from_offset,
        std::uint64_t to_offset,
        const std::string& reason,
        std::string* error
    );
    bool read_locked(
        const std::string& id,
        std::uint64_t from_offset,
        std::size_t max_bytes,
        std::string* bytes,
        std::uint64_t* from,
        std::uint64_t* total_bytes,
        std::uint64_t* earliest_offset,
        std::string* error,
        std::uint64_t* file_offset = nullptr
    );
    bool rotate_for_quota_locked(
        const std::string& id,
        std::uint64_t max_free,
        std::uint64_t* freed_bytes,
        std::string* error
    );
    bool seal_locked(
        const std::string& id,
        const remote_exec::wire::TranscriptSeal& value,
        std::string* error,
        std::vector<TranscriptRotation>* rotations = nullptr
    );
    bool offsets_locked(
        const std::string& id,
        std::uint64_t* earliest_offset,
        std::uint64_t* total_bytes,
        std::string* error
    ) const;

    bool cleanup_expired(
        std::vector<TranscriptRotation>* rotations = nullptr,
        std::string* error = nullptr
    );
    void load_existing();
    bool enforce_total_cap(std::vector<TranscriptRotation>* rotations, std::string* error);
    bool enforce_session_cap(Entry* entry, std::uint64_t* freed_bytes, std::string* error);
    bool rewrite_suffix(Entry* entry, std::uint64_t from_offset, std::string* error);
    std::uint64_t aligned_offset(const Entry& entry, std::uint64_t offset) const;
    std::uint64_t retained_bytes(const Entry& entry) const;
    std::uint64_t physical_offset(const Entry& entry, std::uint64_t logical) const;
    std::uint64_t logical_offset(const Entry& entry, std::uint64_t physical) const;
    bool rotate_to(
        Entry* entry,
        std::uint64_t target,
        std::uint64_t* freed_bytes,
        std::string* error
    );
    bool persist(const Entry& entry) const;

    mutable BasicMutex mutex_;
    Config config_;
    std::map<std::string, Entry> entries_;
};
