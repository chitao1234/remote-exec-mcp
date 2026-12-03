#pragma once

#include <mutex>

#include "core/id_tlv_store.h"
#include "core/owned_bytes.h"
#include "core/reconnect_diagnostics.h"
#include "core/state_lock.h"
#include "generated/wire_types.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "platform/scoped_file.h"

struct TranscriptGapReason {
    enum class Kind : std::uint8_t { ReplayOverflow, TranscriptTrim, SinkOutage, Unknown };

    TranscriptGapReason() : kind(Kind::ReplayOverflow), unknown_value() {}
    explicit TranscriptGapReason(const std::string& stored_value) : kind(Kind::Unknown) {
        if (stored_value == "replay_overflow")
            kind = Kind::ReplayOverflow;
        else if (stored_value == "transcript_trim")
            kind = Kind::TranscriptTrim;
        else if (stored_value == "sink_outage")
            kind = Kind::SinkOutage;
        else
            unknown_value = stored_value;
    }

    static TranscriptGapReason from_wire(remote_exec::wire::GapReason reason) {
        switch (reason) {
        case remote_exec::wire::GapReason::ReplayOverflow:
            return TranscriptGapReason(Kind::ReplayOverflow);
        case remote_exec::wire::GapReason::TranscriptTrim:
            return TranscriptGapReason(Kind::TranscriptTrim);
        case remote_exec::wire::GapReason::SinkOutage:
            return TranscriptGapReason(Kind::SinkOutage);
        }
        return TranscriptGapReason(Kind::ReplayOverflow);
    }

    std::string stored_value() const {
        switch (kind) {
        case Kind::ReplayOverflow:
            return "replay_overflow";
        case Kind::TranscriptTrim:
            return "transcript_trim";
        case Kind::SinkOutage:
            return "sink_outage";
        case Kind::Unknown:
            return unknown_value;
        }
        return unknown_value;
    }

    remote_exec::wire::GapReason to_wire() const {
        switch (kind) {
        case Kind::TranscriptTrim:
            return remote_exec::wire::GapReason::TranscriptTrim;
        case Kind::SinkOutage:
            return remote_exec::wire::GapReason::SinkOutage;
        case Kind::ReplayOverflow:
        case Kind::Unknown:
            return remote_exec::wire::GapReason::ReplayOverflow;
        }
        return remote_exec::wire::GapReason::ReplayOverflow;
    }

    Kind kind;
    std::string unknown_value;

private:
    explicit TranscriptGapReason(Kind value) : kind(value), unknown_value() {}
};

struct TranscriptGap {
    TranscriptGap() : from_offset(0U), to_offset(0U), reason(), marker_bytes(0U) {}
    TranscriptGap(std::uint64_t from, std::uint64_t to, TranscriptGapReason why)
        : from_offset(from), to_offset(to), reason(std::move(why)), marker_bytes(0U) {}

    std::uint64_t from_offset;
    std::uint64_t to_offset;
    TranscriptGapReason reason;
    std::uint64_t marker_bytes;
    remote_exec::id_tlv::store::Record persistent_fields;
};

struct TranscriptOpenResult {
    TranscriptOpenResult()
        : path(), received_offset(0U), total_bytes(0U), earliest_offset(0U), seal() {}

    std::string path;
    std::uint64_t received_offset;
    std::uint64_t total_bytes;
    std::uint64_t earliest_offset;
    std::shared_ptr<const remote_exec::wire::TranscriptSeal> seal;
    std::vector<TranscriptGap> gaps;
};

// Bounded agent-facing transcript store for the daemon transcript sink.
class TranscriptStore {
    struct Entry;

public:
    struct Config {
        Config()
            : dir(), per_session_bytes(16U * 1024U * 1024U), max_entries(64U),
              total_bytes(1024U * 1024U * 1024U),
              max_transcript_bytes_per_broker(1024U * 1024U * 1024U), ttl_seconds(24U * 60U * 60U) {
        }

        std::string dir;
        std::uint64_t per_session_bytes;
        std::uint64_t max_entries;
        std::uint64_t total_bytes;
        std::uint64_t max_transcript_bytes_per_broker;
        std::uint64_t ttl_seconds;
    };

    explicit TranscriptStore(const Config& config);

    TranscriptStore(const TranscriptStore&) = delete;
    TranscriptStore& operator=(const TranscriptStore&) = delete;

    bool open_session(
        const std::string& broker_id,
        const std::string& id,
        TranscriptOpenResult* result,
        std::string* error
    );
    bool create_session(
        const std::string& broker_id,
        const std::string& id,
        TranscriptOpenResult* result,
        std::string* error,
        bool* already_exists = nullptr
    );
    bool continue_session(
        const std::string& broker_id,
        const std::string& id,
        std::uint64_t from_offset,
        TranscriptOpenResult* result,
        std::string* error
    );
    bool append(
        const std::string& broker_id,
        const std::string& id,
        std::uint64_t from_offset,
        const std::string& bytes,
        std::string* error
    );
    bool record_gap(
        const std::string& broker_id,
        const std::string& id,
        std::uint64_t from_offset,
        std::uint64_t to_offset,
        TranscriptGapReason reason,
        std::string* error
    );
    bool record_gap(
        const std::string& broker_id,
        const std::string& id,
        std::uint64_t from_offset,
        std::uint64_t to_offset,
        TranscriptGapReason reason,
        std::string* error
    );
    bool read(
        const std::string& broker_id,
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
        const std::string& broker_id,
        const std::string& id,
        std::uint64_t max_free,
        std::uint64_t* freed_bytes,
        std::string* error
    );
    bool seal(
        const std::string& broker_id,
        const std::string& id,
        const remote_exec::wire::TranscriptSeal& value,
        std::string* error
    );
    bool offsets(
        const std::string& broker_id,
        const std::string& id,
        std::uint64_t* earliest_offset,
        std::uint64_t* total_bytes,
        std::string* error
    ) const;
    std::uint64_t retained_bytes_for_broker(const std::string& broker_id) const;

    class Locked {
    public:
        // Error-path classification under this archive's operation lock.
        // A missing half-pair is damage, never normal retention expiry.
        bool missing() const;
        bool open_session(const std::string& id, TranscriptOpenResult* result, std::string* error);
        bool create_session(
            const std::string& id,
            TranscriptOpenResult* result,
            std::string* error,
            bool* already_exists = nullptr
        );
        bool continue_session(
            const std::string& id,
            std::uint64_t from_offset,
            TranscriptOpenResult* result,
            std::string* error
        );
        bool append(
            const std::string& id,
            std::uint64_t from_offset,
            const std::string& bytes,
            std::string* error
        );
        bool append(
            const std::string& id,
            std::uint64_t from_offset,
            ByteView bytes,
            std::string* error
        );
        bool append(
            const std::string& id,
            std::uint64_t from_offset,
            const OwnedBytes& bytes,
            std::string* error
        );
        bool record_gap(
            const std::string& id,
            std::uint64_t from_offset,
            std::uint64_t to_offset,
            const std::string& reason,
            std::string* error
        );
        bool record_gap(
            const std::string& id,
            std::uint64_t from_offset,
            std::uint64_t to_offset,
            TranscriptGapReason reason,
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
        Locked(TranscriptStore& store, Entry& entry) : store_(store), entry_(entry) {}
        TranscriptStore& store_;
        Entry& entry_;
    };

    // One archive owns its entire synchronous operation, including claims and
    // accounting. Never acquire the catalog or another archive lock in this view.
    bool maintain(std::string* error);

    // True means the archive callback ran. Its own result/error belongs to
    // that callback; subsequent retention maintenance never replaces it.
    bool perform(
        const std::string& broker_id,
        const std::string& id,
        const std::function<bool()>& active,
        const std::function<void(Locked&)>& operation,
        std::string* error = nullptr
    );

private:
    struct OwnerStats {
        OwnerStats() : retained(0U) {}
        std::atomic<std::uint64_t> retained;
    };

    struct Entry {
        Entry();

        std::string broker_id;
        std::string id;
        std::string path;
        std::uint64_t total_bytes;
        std::uint64_t file_bytes;
        std::uint64_t earliest_offset;
        std::shared_ptr<const remote_exec::wire::TranscriptSeal> seal;
        std::uint64_t last_touched_ms;
        std::vector<TranscriptGap> gaps;
        std::uint8_t gap_markers;
        std::uint16_t schema_minor;
        remote_exec::id_tlv::store::Record persistent_fields;
        std::mutex mutex;
        ScopedFile output;
        std::string io_error;
        std::atomic<bool> retired;
        std::atomic<std::uint64_t> retained;
        std::atomic<std::uint64_t> touched;
        std::atomic<bool> inactive;
        std::shared_ptr<OwnerStats> owner_stats;
        bool initialized;
        bool checkpoint_pending;
    };

    enum class OpenMode { Existing, New, Continue };

    bool open_session_locked(
        Entry& entry,
        TranscriptOpenResult* result,
        std::string* error,
        OpenMode mode,
        std::uint64_t from_offset,
        bool* already_exists = nullptr
    );
    bool append_locked(
        Entry& entry,
        std::uint64_t from_offset,
        ByteView bytes,
        std::string* error,
        const OwnedBytes* fragments = nullptr
    );
    bool record_gap_locked(
        Entry& entry,
        std::uint64_t from_offset,
        std::uint64_t to_offset,
        const std::string& reason,
        std::string* error
    );
    bool read_locked(
        Entry& entry,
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
        Entry& entry,
        std::uint64_t max_free,
        std::uint64_t* freed_bytes,
        std::string* error
    );
    bool seal_locked(
        Entry& entry,
        const remote_exec::wire::TranscriptSeal& value,
        std::string* error
    );
    bool offsets_locked(
        Entry& entry,
        std::uint64_t* earliest_offset,
        std::uint64_t* total_bytes,
        std::string* error
    ) const;

    std::shared_ptr<Entry> find_entry(
        const std::string& broker_id,
        const std::string& id,
        bool create
    ) const;
    std::shared_ptr<OwnerStats> find_owner_stats(const std::string& broker_id, bool create) const;
    std::vector<std::shared_ptr<Entry>> entry_snapshot() const;
    std::vector<std::shared_ptr<Entry>> owner_entry_snapshot(const std::string& broker_id) const;
    void publish_accounting(Entry& entry);
    bool ensure_gap_markers(Entry& entry, std::string* error);
    std::uint64_t physical_bytes(const Entry& entry) const;
    bool maintenance(std::string* error, const std::string& owner_failure = {});
    bool maintain_owner(const std::string& broker_id, std::string* error);
    bool flush(Entry& entry, std::string* error);
    bool close_output(Entry& entry, std::string* error);
    bool remove_entry(Entry& entry, std::string* error);
    void load_existing();
    bool enforce_session_cap(Entry* entry, std::uint64_t* freed_bytes, std::string* error);
    bool rewrite_suffix(Entry* entry, std::uint64_t from_offset, std::string* error);
    std::uint64_t aligned_offset(const Entry& entry, std::uint64_t offset) const;
    std::uint64_t retained_bytes(const Entry& entry) const;
    std::uint64_t physical_offset(const Entry& entry, std::uint64_t logical) const;
    std::uint64_t logical_offset(const Entry& entry, std::uint64_t physical) const;
    std::uint64_t logical_payload_offset(const Entry& entry, std::uint64_t payload) const;
    bool rotate_to(
        Entry* entry,
        std::uint64_t target,
        std::uint64_t* freed_bytes,
        std::string* error
    );
    bool persist(Entry& entry, std::string* error) const;

    // Declared first so the lifetime lock outlives all open payload files.
    std::unique_ptr<StateLock> root_lock_;
    mutable std::mutex mutex_;
    ReconnectDiagnostics maintenance_diagnostics_;
    Config config_;
    // Catalog lock never nests with Entry::mutex; cached statistics are only
    // maintenance hints, rechecked under the selected archive's operation lock.
    mutable std::map<std::pair<std::string, std::string>, std::shared_ptr<Entry>> entries_;
    mutable std::map<std::string, std::shared_ptr<OwnerStats>> owner_stats_;
    std::atomic<std::uint64_t> retained_bytes_{0U};
    std::atomic<std::uint64_t> last_cleanup_ms_{0U};
    mutable std::atomic<std::size_t> entry_count_{0U};
};
