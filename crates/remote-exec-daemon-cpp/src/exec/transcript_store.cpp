#include "exec/transcript_store.h"
#include "platform/platform_macro.h"
#include <cerrno>
#include <mutex>
#include <stdexcept>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <limits>
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
#include <io.h>
#include <windows.h>
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
#include <sys/time.h>
#include <unistd.h>
#endif
#include <vector>

#include "core/exception_message.h"
#include "core/logging.h"
#include "core/stdio_retry.h"
#include "core/utf8_text.h"
#include "generated/store_layouts.h"
#include "platform/path_utils.h"
#include "platform/platform.h"

namespace {

const std::string LOG_SUFFIX(".log");
const std::string METADATA_SUFFIX(".tlv");
std::string marker_reason(const std::string& reason) {
    static const char HEX[] = "0123456789ABCDEF";
    std::string escaped;
    for (std::string::const_iterator it = reason.begin(); it != reason.end(); ++it) {
        const unsigned char byte = static_cast<unsigned char>(*it);
        if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z')
            || (byte >= '0' && byte <= '9') || byte == '_' || byte == '-') {
            escaped.push_back(static_cast<char>(byte));
        } else {
            escaped.push_back('%');
            escaped.push_back(HEX[byte >> 4U]);
            escaped.push_back(HEX[byte & 0x0fU]);
        }
    }
    return escaped;
}

std::string gap_marker(const TranscriptGap& gap) {
    return "\n[remote-exec: output gap " + std::to_string(gap.from_offset) + ".."
           + std::to_string(gap.to_offset) + "; " + std::to_string(gap.to_offset - gap.from_offset)
           + " bytes unavailable; " + marker_reason(gap.reason.stored_value()) + "]\n";
}
// C++ retains private string gap reasons, so its store has a distinct magic.
// Retention age is reconstructed from file times; no process clock is persisted.
namespace layout = remote_exec::store_layouts::cpp_transcript;

std::uint64_t wall_time_ms() {
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    // GetSystemTime is available on the oldest supported Windows versions;
    // avoid a newer clock import through the C++ runtime.
    SYSTEMTIME system;
    FILETIME file;
    GetSystemTime(&system);
    if (!SystemTimeToFileTime(&system, &file))
        return 0U;
    const std::uint64_t ticks =
        (static_cast<std::uint64_t>(file.dwHighDateTime) << 32U) | file.dwLowDateTime;
    const std::uint64_t epoch = 116444736000000000ULL;
    return ticks > epoch ? (ticks - epoch) / 10000U : 0U;
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    struct timeval value;
    if (gettimeofday(&value, nullptr) != 0)
        return 0U;
    return value.tv_sec > 0 ? static_cast<std::uint64_t>(value.tv_sec) * 1000U
                                  + static_cast<std::uint64_t>(value.tv_usec) / 1000U
                            : 0U;
#endif
}

// Own only a file successfully opened by this operation. The stream is
// declared after this guard, so Windows closes it before removing the path.
std::string file_failure(const char* operation, const std::string& path, int error) {
    const auto context = std::string(operation) + " `" + path + "`";
    if (!error)
        return context + " failed without an errno value";
    return errno_error::operation_failed(context, error) + " (errno " + std::to_string(error) + ")";
}

bool failed(std::string* error, const std::string& message) {
    if (error)
        *error = message;
    return false;
}

struct TemporaryFile {
    explicit TemporaryFile(const std::string& value) : path(value), owned(false) {}
    ~TemporaryFile() {
        if (owned && !path_utils::remove_path(path) && errno != ENOENT) {
            const int code = errno;
            REMOTE_EXEC_CPP_LOG(
                LOG_WARN,
                "transcript",
                file_failure("remove temporary transcript", path, code)
            );
        }
    }
    std::string path;
    bool owned;
};

std::string sanitize_component(const std::string& value) {
    std::string output;
    output.reserve(value.size());
    for (std::size_t i = 0U; i < value.size(); ++i) {
        const unsigned char byte = static_cast<unsigned char>(value[i]);
        const bool safe = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z')
                          || (byte >= '0' && byte <= '9') || byte == '-' || byte == '_';
        output.push_back(safe ? static_cast<char>(byte) : '_');
    }
    if (output.empty() || output == "." || output == "..") {
        return "session";
    }
    return output;
}

bool canonical_uuid(const std::string& value) {
    if (value.size() != 36U)
        return false;
    for (std::size_t i = 0U; i < value.size(); ++i) {
        if (i == 8U || i == 13U || i == 18U || i == 23U) {
            if (value[i] != '-')
                return false;
        } else if (!((value[i] >= '0' && value[i] <= '9') || (value[i] >= 'a' && value[i] <= 'f')))
            return false;
    }
    return true;
}

std::string owner_component(const std::string& owner) {
    if (owner.empty() || owner.size() > 120U)
        throw std::invalid_argument("transcript broker ID must contain 1 to 120 bytes");
    if (canonical_uuid(owner))
        return owner;
    const char hex[] = "0123456789abcdef";
    std::string value = "@";
    value.reserve(1U + owner.size() * 2U);
    for (const unsigned char byte : owner) {
        value.push_back(hex[byte >> 4U]);
        value.push_back(hex[byte & 15U]);
    }
    return value;
}

bool decode_owner_component(const std::string& component, std::string* owner) {
    if (canonical_uuid(component)) {
        *owner = component;
        return true;
    }
    const std::size_t prefix = component.compare(0U, 7U, "broker-") == 0U ? 7U : 1U;
    if ((prefix == 1U && (component.empty() || component[0] != '@')) || component.size() <= prefix
        || component.size() > prefix + 240U || (component.size() - prefix) % 2U)
        return false;
    owner->clear();
    const auto digit = [](char byte) -> int {
        if (byte >= '0' && byte <= '9')
            return byte - '0';
        if (byte >= 'a' && byte <= 'f')
            return byte - 'a' + 10;
        return -1;
    };
    for (std::size_t i = prefix; i < component.size(); i += 2U) {
        const int hi = digit(component[i]), lo = digit(component[i + 1U]);
        if (hi < 0 || lo < 0)
            return false;
        owner->push_back(static_cast<char>((hi << 4) | lo));
    }
    return true;
}

std::string owner_path(const TranscriptStore::Config& config, const std::string& owner) {
    return path_utils::join_path(config.dir, owner_component(owner));
}

std::string session_path(
    const TranscriptStore::Config& config,
    const std::string& owner,
    const std::string& id
) {
    return path_utils::join_path(owner_path(config, owner), sanitize_component(id) + LOG_SUFFIX);
}

std::string metadata_path(
    const TranscriptStore::Config& config,
    const std::string& owner,
    const std::string& id
) {
    return path_utils::join_path(
        owner_path(config, owner),
        sanitize_component(id) + METADATA_SUFFIX
    );
}

// Root locking excludes another store while startup shortens the old layout.
// Each rename keeps its source until it succeeds. If interrupted between a
// payload and sidecar rename, the next load accepts that intermediate spelling.
void move_legacy_path(const std::string& source, const std::string& destination) {
    if (source == destination)
        return;
    path_utils::PathMetadata metadata;
    if (!path_utils::path_metadata_no_follow(source, &metadata)) {
        if (errno == ENOENT)
            return;
        const int code = errno;
        throw std::runtime_error(file_failure("inspect legacy transcript", source, code));
    }
    if (path_utils::path_metadata_no_follow(destination, &metadata))
        throw std::runtime_error(
            "both legacy and current transcript paths exist: `" + source + "` and `" + destination
            + "`"
        );
    if (errno != ENOENT || !path_utils::rename_path(source, destination)) {
        const int code = errno;
        throw std::runtime_error(
            file_failure("migrate transcript", source, code) + " to `" + destination + "`"
        );
    }
}

bool read_metadata_bytes(const std::string& path, std::string* text, std::string* error) {
    ScopedFile file(path_utils::open_file(path, "rb"));
    if (!file.valid()) {
        const int code = errno;
        return failed(error, file_failure("open transcript metadata", path, code));
    }
    text->clear();
    char buffer[4096];
    for (;;) {
        errno = 0;
        const auto read = std::fread(buffer, 1U, sizeof(buffer), file.get());
        const int code = errno;
        if (std::ferror(file.get()))
            return failed(error, file_failure("fread transcript metadata", path, code));
        if (text->size() + read > remote_exec::id_tlv::store::MAX_METADATA_BYTES)
            return failed(error, "transcript metadata exceeds size limit `" + path + "`");
        text->append(buffer, read);
        if (read < sizeof(buffer))
            return true;
    }
}

bool read_range(
    const std::string& path,
    std::uint64_t offset,
    std::size_t length,
    std::string* bytes,
    std::string* error
) {
    errno = 0;
    std::ifstream input(path.c_str(), std::ios::binary);
    if (!input) {
        const int code = errno;
        return failed(error, file_failure("open transcript for read", path, code));
    }
    errno = 0;
    input.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!input) {
        const int code = errno;
        return failed(
            error,
            file_failure("seek transcript", path, code) + " at offset " + std::to_string(offset)
        );
    }
    if (!length) {
        bytes->clear();
        return true;
    }
    bytes->assign(length, '\0');
    errno = 0;
    input.read(&(*bytes)[0], static_cast<std::streamsize>(length));
    const int code = errno;
    const auto count = static_cast<std::size_t>(input.gcount());
    bytes->resize(count);
    if (input.bad())
        return failed(
            error,
            file_failure("read transcript", path, code) + " at offset " + std::to_string(offset)
        );
    if (count != length)
        return failed(
            error,
            "unexpected EOF reading transcript `" + path + "` at offset " + std::to_string(offset)
                + " (read " + std::to_string(count) + "/" + std::to_string(length) + " bytes)"
        );
    return true;
}

std::uint64_t floor_utf8_boundary(
    const std::string& path,
    std::uint64_t file_offset,
    std::uint64_t earliest_offset
) {
    const std::uint64_t relative =
        file_offset > earliest_offset ? file_offset - earliest_offset : 0U;
    if (relative == 0U) {
        return earliest_offset;
    }
    std::string window;
    const std::uint64_t start = relative > 3U ? relative - 3U : 0U;
    std::string failure;
    if (!read_range(
            path,
            start,
            static_cast<std::size_t>(relative - start + 1U),
            &window,
            &failure
        ))
        throw std::runtime_error(failure);
    std::size_t index = window.size();
    while (index > 0U && (static_cast<unsigned char>(window[index - 1U]) & 0xC0U) == 0x80U) {
        --index;
    }
    if (index == 0U) {
        return earliest_offset + start;
    }
    return earliest_offset + start + static_cast<std::uint64_t>(index - 1U);
}

bool recover_utf8_tail(
    const std::string& path,
    std::uint64_t checkpoint_size,
    std::uint64_t* size
) {
    if (*size <= checkpoint_size)
        return true;
    const auto start = *size > 4U ? *size - 4U : 0U;
    std::string tail;
    std::string failure;
    if (!read_range(path, start, static_cast<std::size_t>(*size - start), &tail, &failure))
        throw std::runtime_error(failure);
    std::size_t lead = tail.size() - 1U;
    while (lead > 0U && utf8_text::is_continuation_byte(static_cast<unsigned char>(tail[lead])))
        --lead;
    const auto length = utf8_text::sequence_length(static_cast<unsigned char>(tail[lead]));
    if (length == 0U)
        return false;
    for (std::size_t i = lead + 1U; i < tail.size(); ++i)
        if (!utf8_text::is_valid_sequence_byte(
                static_cast<unsigned char>(tail[lead]),
                i - lead,
                static_cast<unsigned char>(tail[i])
            ))
            return false;
    if (length <= tail.size() - lead)
        return true;
    const auto complete = start + lead;
    if (complete < checkpoint_size)
        return false;
    ScopedFile file(path_utils::open_file(path, "r+b"));
    if (!file.valid()) {
        const int code = errno;
        throw std::runtime_error(file_failure("open transcript tail recovery", path, code));
    }
#ifdef REMOTE_EXEC_CPP_PLATFORM_WIN32
    if (complete > static_cast<std::uint64_t>(std::numeric_limits<long>::max())
        || _chsize(_fileno(file.get()), static_cast<long>(complete)) != 0) {
        const int code = errno;
        throw std::runtime_error(file_failure("truncate transcript tail", path, code));
    }
#elif defined(REMOTE_EXEC_CPP_PLATFORM_POSIX)
    if (complete > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max())
        || ftruncate(fileno(file.get()), static_cast<off_t>(complete)) != 0) {
        const int code = errno;
        throw std::runtime_error(file_failure("truncate transcript tail", path, code));
    }
#endif
    if (file.close() != 0) {
        const int code = errno;
        throw std::runtime_error(file_failure("close transcript tail recovery", path, code));
    }
    *size = complete;
    return true;
}

} // namespace

TranscriptStore::Entry::Entry()
    : broker_id(), id(), path(), total_bytes(0U), file_bytes(0U), earliest_offset(0U), seal(),
      last_touched_ms(0U), gaps(), gap_markers(0U), schema_minor(layout::CURRENT_MINOR),
      retired(false), retained(0U), touched(0U), inactive(false), initialized(false),
      checkpoint_pending(false) {
}

TranscriptStore::TranscriptStore(const Config& config) : mutex_(), config_(config), entries_() {
    if (config_.dir.empty())
        throw std::invalid_argument("exec_output_dir is not configured");
    path_utils::make_directory_if_missing(config_.dir);
    root_lock_.reset(new StateLock(config_.dir, "transcr.lck"));
    load_existing();
    std::string error;
    (void)maintain(&error);
}

std::shared_ptr<TranscriptStore::Entry> TranscriptStore::find_entry(
    const std::string& broker_id,
    const std::string& id,
    bool create
) const {
    (void)owner_component(broker_id);
    if (id.empty() || id.size() > 120U || sanitize_component(id) != id)
        throw std::invalid_argument("invalid transcript session ID");
    std::lock_guard<std::mutex> lock(mutex_);
    const auto key = std::make_pair(broker_id, id);
    const auto found = entries_.find(key);
    if (found != entries_.end())
        return found->second;
    if (!create)
        return {};
    auto entry = std::make_shared<Entry>();
    entry->broker_id = broker_id;
    entry->id = id;
    entry->path = session_path(config_, broker_id, id);
    auto& stats = owner_stats_[broker_id];
    if (!stats)
        stats = std::make_shared<OwnerStats>();
    entry->owner_stats = stats;
    entries_[key] = entry;
    entry_count_.fetch_add(1U);
    return entry;
}
std::shared_ptr<TranscriptStore::OwnerStats> TranscriptStore::find_owner_stats(
    const std::string& broker_id,
    bool create
) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto found = owner_stats_.find(broker_id);
    if (found != owner_stats_.end())
        return found->second;
    if (!create)
        return {};
    auto stats = std::make_shared<OwnerStats>();
    owner_stats_[broker_id] = stats;
    return stats;
}

std::uint64_t TranscriptStore::retained_bytes_for_broker(const std::string& broker_id) const {
    const auto stats = find_owner_stats(broker_id, false);
    return stats ? stats->retained.load() : 0U;
}

std::vector<std::shared_ptr<TranscriptStore::Entry>> TranscriptStore::owner_entry_snapshot(
    const std::string& broker_id
) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::shared_ptr<Entry>> result;
    auto entry = entries_.lower_bound(std::make_pair(broker_id, std::string()));
    for (; entry != entries_.end() && entry->first.first == broker_id; ++entry)
        result.push_back(entry->second);
    return result;
}

std::vector<std::shared_ptr<TranscriptStore::Entry>> TranscriptStore::entry_snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::shared_ptr<Entry>> result;
    for (const auto& item : entries_)
        result.push_back(item.second);
    return result;
}
void TranscriptStore::publish_accounting(Entry& entry) {
    const auto bytes = entry.retired.load() ? 0U : retained_bytes(entry);
    const auto previous = entry.retained.exchange(bytes);
    if (bytes >= previous) {
        retained_bytes_.fetch_add(bytes - previous);
        entry.owner_stats->retained.fetch_add(bytes - previous);
    } else {
        retained_bytes_.fetch_sub(previous - bytes);
        entry.owner_stats->retained.fetch_sub(previous - bytes);
    }
    entry.touched.store(entry.last_touched_ms);
    entry.inactive.store(bool(entry.seal) || !entry.io_error.empty());
}
std::uint64_t TranscriptStore::physical_bytes(const Entry& entry) const {
    std::uint64_t bytes = retained_bytes(entry);
    if (entry.gap_markers) {
        for (const auto& gap : entry.gaps) {
            if (gap.to_offset > entry.earliest_offset)
                bytes += gap.marker_bytes;
        }
    }
    return bytes;
}
bool TranscriptStore::flush(Entry& entry, std::string* error) {
    if (entry.io_error.empty() && entry.output.valid() && std::fflush(entry.output.get()) != 0) {
        const int code = errno;
        entry.io_error = file_failure("fflush transcript", entry.path, code);
    }
    if (entry.io_error.empty())
        return true;
    return failed(error, entry.io_error);
}
bool TranscriptStore::close_output(Entry& entry, std::string* error) {
    (void)flush(entry, error);
    if (entry.output.close() != 0) {
        const int code = errno;
        const auto cause = file_failure("fclose transcript", entry.path, code);
        if (entry.io_error.empty())
            entry.io_error = cause;
        else
            REMOTE_EXEC_CPP_LOG(LOG_WARN, "transcript", cause);
    }
    return flush(entry, error);
}
bool TranscriptStore::remove_entry(Entry& entry, std::string* error) {
    // Closing an archive for retirement only releases its writer. Deletion
    // still proceeds, and cleanup cannot rewrite an already published seal.
    if (entry.output.close() != 0) {
        const int code = errno;
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "transcript",
            file_failure("fclose retired transcript", entry.path, code)
        );
    }
    std::string failure;
    const auto sidecar = metadata_path(config_, entry.broker_id, entry.id);
    const std::string paths[] = {entry.path, sidecar, entry.path + ".tmp", sidecar + ".tmp"};
    for (const auto& path : paths) {
        if (!path_utils::remove_path(path) && errno != ENOENT) {
            const int code = errno;
            if (!failure.empty())
                failure += "; ";
            failure += file_failure("remove retained transcript", path, code);
        }
    }
    if (!failure.empty())
        return failed(error, failure);
    entry.retired.store(true);
    publish_accounting(entry);
    // A concurrent archive/owner marker can keep this directory occupied.
    (void)path_utils::remove_directory(owner_path(config_, entry.broker_id));
    return true;
}
bool TranscriptStore::maintain_owner(const std::string& broker_id, std::string* error) {
    const auto stats = find_owner_stats(broker_id, false);
    const auto max = config_.max_transcript_bytes_per_broker;
    if (!stats || stats->retained.load() <= max)
        return true;
    const auto target = max - max / 4U;
    struct Candidate {
        bool inactive;
        std::uint64_t touched;
        std::shared_ptr<Entry> entry;
    };
    std::vector<Candidate> entries;
    for (const auto& entry : owner_entry_snapshot(broker_id))
        entries.push_back({entry->inactive.load(), entry->touched.load(), entry});
    // Reclaim finished history first, then the oldest active prefix. Only this
    // broker's files participate; the global pass remains independent.
    std::sort(entries.begin(), entries.end(), [](const Candidate& a, const Candidate& b) {
        if (a.inactive != b.inactive)
            return a.inactive;
        return a.touched < b.touched;
    });
    bool healthy = true;
    for (const auto& candidate : entries) {
        const auto& entry = candidate.entry;
        if (stats->retained.load() <= target)
            break;
        bool removed = false;
        {
            std::lock_guard<std::mutex> operation(entry->mutex);
            if (entry->retired.load() || stats->retained.load() <= target)
                continue;
            std::string failure;
            const auto before = entry->file_bytes;
            if (entry->seal || !entry->io_error.empty()) {
                removed = remove_entry(*entry, &failure);
            } else {
                const auto current = stats->retained.load();
                const auto release = std::min(before, current > target ? current - target : 0U);
                std::uint64_t freed = 0U;
                const bool rotated = rotate_for_quota_locked(*entry, release, &freed, &failure);
                publish_accounting(*entry);
                if (!rotated)
                    healthy = false;
            }
            if (!failure.empty()) {
                healthy = false;
                if (error && error->empty())
                    *error = failure;
            }
        }
        if (removed) {
            std::lock_guard<std::mutex> catalog(mutex_);
            const auto found = entries_.find(std::make_pair(broker_id, entry->id));
            if (found != entries_.end() && found->second == entry) {
                entries_.erase(found);
                entry_count_.fetch_sub(1U);
            }
        }
    }
    return healthy;
}

bool TranscriptStore::maintain(std::string* error) {
    std::vector<std::string> over_quota;
    {
        std::lock_guard<std::mutex> catalog(mutex_);
        for (const auto& owner : owner_stats_)
            if (owner.second->retained.load() > config_.max_transcript_bytes_per_broker)
                over_quota.push_back(owner.first);
    }
    std::string owner_failure;
    for (const auto& owner : over_quota) {
        std::string current;
        if (!maintain_owner(owner, &current) && owner_failure.empty())
            owner_failure = current;
    }
    return maintenance(error, owner_failure);
}

bool TranscriptStore::maintenance(std::string* error, const std::string& owner_failure) {
    const auto now = wall_time_ms();
    const auto clock = platform::monotonic_ms();
    const auto previous = last_cleanup_ms_.load();
    const bool check_ttl =
        config_.ttl_seconds > 0U && (clock - previous >= 1000U || previous == 0U);
    if (!check_ttl && retained_bytes_.load() <= config_.total_bytes
        && entry_count_.load() <= config_.max_entries && owner_failure.empty())
        return true;
    if (check_ttl)
        last_cleanup_ms_.store(clock);
    typedef std::pair<std::uint64_t, std::shared_ptr<Entry>> Candidate;
    std::vector<Candidate> entries;
    for (const auto& entry : entry_snapshot())
        entries.push_back(Candidate(entry->touched.load(), entry));
    // Concurrent appends may update touched. Sort immutable snapshot keys;
    // re-read the actual state only after locking the selected archive.
    std::sort(entries.begin(), entries.end(), [](const Candidate& a, const Candidate& b) {
        return a.first < b.first;
    });
    bool healthy = owner_failure.empty();
    std::string failure = owner_failure;
    std::size_t count = entries.size();
    for (const auto& candidate : entries) {
        const auto& entry = candidate.second;
        const bool expired = check_ttl && now > candidate.first
                             && now - candidate.first > config_.ttl_seconds * 1000U;
        if (!expired && count <= config_.max_entries
            && retained_bytes_.load() <= config_.total_bytes)
            continue;
        bool removed = false;
        {
            std::lock_guard<std::mutex> operation(entry->mutex);
            if (entry->retired.load())
                continue;
            const bool still_expired =
                expired && now > entry->last_touched_ms
                && now - entry->last_touched_ms > config_.ttl_seconds * 1000U;
            // Count pressure evicts completed or failed archives. An unsealed
            // archive may still have an accepted producer; TTL is the only
            // ownerless reclamation signal for that state.
            if (still_expired || entry->seal || !entry->io_error.empty()) {
                if (!still_expired && count <= config_.max_entries
                    && retained_bytes_.load() <= config_.total_bytes)
                    continue;
                std::string current_error;
                if (!remove_entry(*entry, &current_error)) {
                    healthy = false;
                    if (failure.empty())
                        failure = current_error;
                    continue;
                }
                removed = true;
            } else if (retained_bytes_.load() > config_.total_bytes) {
                const auto over = retained_bytes_.load() - config_.total_bytes;
                const auto retained = retained_bytes(*entry);
                const auto release = std::min(retained, std::max(over, retained / 4U));
                std::uint64_t freed = 0U;
                std::string current_error;
                const bool rotated =
                    rotate_for_quota_locked(*entry, release, &freed, &current_error);
                publish_accounting(*entry);
                if (!rotated) {
                    healthy = false;
                    if (failure.empty())
                        failure = current_error;
                }
            }
        }
        // Never nest the catalog and archive locks. A waiter holding this
        // exact retired entry retries against the catalog before doing I/O.
        if (removed) {
            std::lock_guard<std::mutex> catalog(mutex_);
            const auto found = entries_.find(std::make_pair(entry->broker_id, entry->id));
            if (found != entries_.end() && found->second == entry) {
                entries_.erase(found);
                entry_count_.fetch_sub(1U);
                --count;
            }
        }
    }
    if (!healthy) {
        if (error)
            *error = failure;
    }
    // Reporting state belongs to this store and uses its existing catalog
    // lock; no archive operation lock is held here.
    LogLevel level = LOG_DEBUG;
    ReconnectDiagnostics::Recovery recovery{false, 0U, 0U};
    {
        std::lock_guard<std::mutex> catalog(mutex_);
        if (!healthy)
            level = maintenance_diagnostics_.failed(clock, failure, false);
        else
            recovery = maintenance_diagnostics_.activated(clock);
    }
    if (!healthy)
        REMOTE_EXEC_CPP_LOG(level, "transcript", "maintenance: " + failure);
    else if (recovery.recovered)
        REMOTE_EXEC_CPP_LOG(
            LOG_INFO,
            "transcript",
            "maintenance recovered; suppressed=" + std::to_string(recovery.suppressed)
        );
    return healthy;
}

bool TranscriptStore::open_session_locked(
    Entry& entry,
    TranscriptOpenResult* result,
    std::string* error,
    OpenMode mode,
    std::uint64_t from_offset,
    bool* already_exists
) {
    if (already_exists)
        *already_exists = false;
    const auto fail = [&](const std::string& message, bool occupied = false) {
        if (already_exists)
            *already_exists = occupied;
        if (error)
            *error = message;
        return false;
    };
    if (entry.initialized && mode == OpenMode::New)
        return fail("transcript already exists", true);
    if (config_.dir.empty())
        return fail("exec_output_dir is not configured");
    if (!entry.initialized) {
        if (mode == OpenMode::Existing)
            return fail("transcript archive is unavailable or expired");
        // A continuation can recreate a wholly absent archive at a known
        // logical cursor. Never reinterpret a damaged half-pair as expiry.
        path_utils::PathMetadata metadata;
        const auto sidecar = metadata_path(config_, entry.broker_id, entry.id);
        const bool payload_exists = path_utils::path_metadata_no_follow(entry.path, &metadata);
        if (!payload_exists && errno != ENOENT)
            return fail(file_failure("inspect transcript payload", entry.path, errno));
        const bool metadata_exists = path_utils::path_metadata_no_follow(sidecar, &metadata);
        if (!metadata_exists && errno != ENOENT)
            return fail(file_failure("inspect transcript metadata", sidecar, errno));
        if (payload_exists || metadata_exists)
            return fail(
                mode == OpenMode::New ? "transcript already exists"
                                      : "transcript archive has an unreadable payload or metadata",
                mode == OpenMode::New
            );
        path_utils::create_parent_directories(entry.path);
        entry.output.reset(path_utils::open_file_exclusive(entry.path));
        if (!entry.output.valid() && errno == ENOENT) {
            // Retention can remove an empty owner directory between mkdir
            // and open while a different archive is being created.
            path_utils::create_parent_directories(entry.path);
            entry.output.reset(path_utils::open_file_exclusive(entry.path));
        }
        if (!entry.output.valid()) {
            const int code = errno;
            return fail(
                file_failure("create transcript", entry.path, code),
                mode == OpenMode::New && code == EEXIST
            );
        }
        entry.total_bytes = entry.earliest_offset = mode == OpenMode::Continue ? from_offset : 0U;
        entry.file_bytes = 0U;
        entry.gap_markers = 1U;
        entry.initialized = true;
        entry.last_touched_ms = wall_time_ms();
        if (!persist(entry, error))
            return false;
    } else if (entry.checkpoint_pending && !persist(entry, error)) {
        return false;
    }
    if (!ensure_gap_markers(entry, error))
        return false;
    if (!flush(entry, error))
        return false;
    if (result) {
        result->path = entry.path;
        result->received_offset = result->total_bytes = entry.total_bytes;
        result->earliest_offset = entry.earliest_offset;
        result->seal = entry.seal;
        result->gaps = entry.gaps;
    }
    return true;
}
bool TranscriptStore::ensure_gap_markers(Entry& entry, std::string* error) {
    path_utils::PathMetadata metadata;
    if (!path_utils::path_metadata(entry.path, &metadata))
        return failed(error, file_failure("inspect transcript gap markers", entry.path, errno));
    const bool old_payload =
        !entry.gap_markers || (!entry.gaps.empty() && metadata.size == retained_bytes(entry));
    const bool markers_were_missing = entry.gap_markers == 0U;
    bool marker_lengths_missing = false;
    for (auto& gap : entry.gaps) {
        if (gap.marker_bytes == 0U) {
            gap.marker_bytes = gap_marker(gap).size();
            marker_lengths_missing = true;
        }
    }
    if (markers_were_missing) {
        entry.gap_markers = 1U;
    }
    if (markers_were_missing || marker_lengths_missing) {
        entry.schema_minor = std::max(entry.schema_minor, layout::CURRENT_MINOR);
        if (!persist(entry, error))
            return false;
    }
    if (old_payload && !entry.gaps.empty()) {
        if (!entry.gaps.empty()) {
            if (!close_output(entry, error))
                return false;
            std::ifstream source(entry.path.c_str(), std::ios::binary);
            if (!source)
                return failed(
                    error,
                    file_failure("open transcript marker migration source", entry.path, errno)
                );
            const auto temporary = entry.path + ".tmp";
            TemporaryFile cleanup(temporary);
            std::ofstream output(temporary.c_str(), std::ios::binary | std::ios::trunc);
            if (!output)
                return failed(
                    error,
                    file_failure("open transcript marker migration", temporary, errno)
                );
            cleanup.owned = true;
            const auto old_physical_offset = [&entry](std::uint64_t logical) {
                const auto end =
                    std::min(std::max(logical, entry.earliest_offset), entry.total_bytes);
                auto physical = end - entry.earliest_offset;
                for (const auto& gap : entry.gaps) {
                    const auto start = std::max(gap.from_offset, entry.earliest_offset);
                    const auto stop = std::min(gap.to_offset, end);
                    if (stop > start)
                        physical -= stop - start;
                }
                return physical;
            };
            auto copy_range = [&](std::uint64_t logical, std::uint64_t length) {
                source.clear();
                source.seekg(static_cast<std::streamoff>(old_physical_offset(logical)));
                if (!source)
                    return false;
                char buffer[64U * 1024U];
                while (length) {
                    const auto count =
                        static_cast<std::size_t>(std::min<std::uint64_t>(length, sizeof(buffer)));
                    source.read(buffer, static_cast<std::streamsize>(count));
                    if (source.gcount() != static_cast<std::streamsize>(count))
                        return false;
                    output.write(buffer, static_cast<std::streamsize>(count));
                    if (!output)
                        return false;
                    length -= count;
                }
                return true;
            };
            auto logical = entry.earliest_offset;
            for (const auto& gap : entry.gaps) {
                if (gap.to_offset <= entry.earliest_offset)
                    continue;
                const auto start = std::max(gap.from_offset, entry.earliest_offset);
                if (start > logical && !copy_range(logical, start - logical))
                    return failed(error, "failed copying transcript during gap marker migration");
                const auto marker = gap_marker(gap);
                output.write(marker.data(), static_cast<std::streamsize>(marker.size()));
                if (!output)
                    return failed(
                        error,
                        file_failure("write transcript gap marker", temporary, errno)
                    );
                logical = gap.to_offset;
            }
            if (logical < entry.total_bytes
                && !copy_range(
                    logical,
                    old_physical_offset(entry.total_bytes) - old_physical_offset(logical)
                ))
                return failed(error, "failed copying transcript tail during gap marker migration");
            output.flush();
            if (!output)
                return failed(
                    error,
                    file_failure("flush transcript marker migration", temporary, errno)
                );
            output.close();
            source.close();
            if (!path_utils::rename_path(temporary, entry.path))
                return failed(
                    error,
                    file_failure("replace transcript after marker migration", entry.path, errno)
                );
            cleanup.owned = false;
        }
        entry.file_bytes = physical_bytes(entry);
        if (!entry.seal) {
            entry.output.reset(path_utils::open_file(entry.path, "ab"));
            if (!entry.output.valid())
                return failed(
                    error,
                    file_failure("reopen transcript after marker migration", entry.path, errno)
                );
        }
        return true;
    }

    const auto expected = physical_bytes(entry);
    if (metadata.size == expected) {
        entry.file_bytes = expected;
        return true;
    }
    const auto last_gap = entry.gaps.empty() ? nullptr : &entry.gaps.back();
    const auto marker = last_gap ? gap_marker(*last_gap) : std::string();
    const auto marker_start = expected >= (last_gap ? last_gap->marker_bytes : 0U)
                                  ? expected - (last_gap ? last_gap->marker_bytes : 0U)
                                  : 0U;
    if (metadata.size >= marker_start && metadata.size < expected && last_gap
        && last_gap->to_offset == entry.total_bytes
        && last_gap->to_offset > entry.earliest_offset) {
        if (!close_output(entry, error))
            return false;
        ScopedFile file(path_utils::open_file(entry.path, "r+b"));
        if (!file.valid())
            return failed(
                error,
                file_failure("open transcript to repair gap marker", entry.path, errno)
            );
        if (std::fseek(file.get(), static_cast<long>(marker_start), SEEK_SET) != 0)
            return failed(error, file_failure("seek transcript gap marker", entry.path, errno));
        if (!stdio_retry::fwrite_all(file.get(), marker.data(), marker.size()))
            return failed(error, file_failure("repair transcript gap marker", entry.path, errno));
        if (std::fflush(file.get()) != 0)
            return failed(error, file_failure("flush repaired gap marker", entry.path, errno));
        entry.file_bytes = expected;
        if (!entry.seal) {
            entry.output.reset(path_utils::open_file(entry.path, "ab"));
            if (!entry.output.valid())
                return failed(
                    error,
                    file_failure("reopen transcript after gap marker repair", entry.path, errno)
                );
        }
        return true;
    }
    return failed(error, "transcript file does not match its gap marker mapping");
}
bool TranscriptStore::append_locked(
    Entry& entry,
    std::uint64_t from_offset,
    ByteView bytes,
    std::string* error,
    const OwnedBytes* fragments
) {
    if (!open_session_locked(entry, nullptr, error, OpenMode::Continue, from_offset))
        return false;
    if (from_offset > entry.total_bytes) {
        if (error)
            *error = "transcript append starts past the current end";
        return false;
    }
    const auto length = fragments ? fragments->size() : bytes.size;
    const auto skip = std::min<std::uint64_t>(entry.total_bytes - from_offset, length);
    if (skip == length)
        return true;
    if (entry.seal) {
        if (error)
            *error = "transcript is sealed";
        return false;
    }
    if (!entry.output.valid())
        entry.output.reset(path_utils::open_file(entry.path, "ab"));
    if (!entry.output.valid()) {
        if (error)
            *error = file_failure("open transcript for append", entry.path, errno);
        return false;
    }
    std::size_t skipped = static_cast<std::size_t>(skip);
    const auto write_part = [&](ByteView part) {
        if (!entry.io_error.empty())
            return;
        auto offset = std::min(skipped, part.size);
        skipped -= offset;
        while (offset < part.size) {
            const auto count = stdio_retry::write_batch_size(part.size - offset);
            errno = 0;
            const auto written = std::fwrite(part.data + offset, 1U, count, entry.output.get());
            const int code = errno;
            entry.total_bytes += written;
            entry.file_bytes += written;
            if (written != count) {
                entry.io_error = file_failure("fwrite transcript", entry.path, code);
                return;
            }
            offset += written;
        }
    };
    if (fragments)
        fragments->for_each(write_part);
    else
        write_part(bytes);
    if (!flush(entry, error))
        return false;
    entry.last_touched_ms = wall_time_ms();
    std::uint64_t freed = 0U;
    if (!enforce_session_cap(&entry, &freed, error))
        return false;
    // A continuous suffix is recoverable from the data file length. Only a
    // mapping change needs an immediate metadata checkpoint.
    if (freed && !persist(entry, error)) {
        return false;
    }
    return true;
}
bool TranscriptStore::record_gap_locked(
    Entry& entry,
    std::uint64_t from_offset,
    std::uint64_t to_offset,
    TranscriptGapReason reason,
    std::string* error
) {
    if (from_offset > to_offset) {
        if (error)
            *error = "invalid transcript gap";
        return false;
    }
    if (!open_session_locked(entry, nullptr, error, OpenMode::Continue, from_offset))
        return false;
    if (from_offset > entry.total_bytes) {
        if (error)
            *error = "invalid transcript gap";
        return false;
    }
    if (to_offset <= entry.total_bytes)
        return true;
    if (entry.seal) {
        if (error)
            *error = "transcript is sealed";
        return false;
    }
    entry.gaps.push_back(TranscriptGap(entry.total_bytes, to_offset, std::move(reason)));
    entry.gaps.back().marker_bytes = gap_marker(entry.gaps.back()).size();
    entry.total_bytes = to_offset;
    entry.last_touched_ms = wall_time_ms();
    entry.gap_markers = 1U;
    if (!persist(entry, error)) {
        return false;
    }
    {
        if (!entry.output.valid())
            entry.output.reset(path_utils::open_file(entry.path, "ab"));
        if (!entry.output.valid())
            return failed(error, file_failure("open transcript for gap marker", entry.path, errno));
        errno = 0;
        const auto marker = gap_marker(entry.gaps.back());
        if (!stdio_retry::fwrite_all(entry.output.get(), marker.data(), marker.size())) {
            entry.io_error = file_failure("write transcript gap marker", entry.path, errno);
            return failed(error, entry.io_error);
        }
        entry.file_bytes += marker.size();
        if (!flush(entry, error))
            return false;
    }
    return true;
}
bool TranscriptStore::rotate_for_quota_locked(
    Entry& entry,
    std::uint64_t max_free,
    std::uint64_t* freed_bytes,
    std::string* error
) {
    if (freed_bytes)
        *freed_bytes = 0U;
    const auto target = logical_payload_offset(entry, max_free);
    std::uint64_t freed = 0U;
    if (!rotate_to(&entry, target, &freed, error))
        return false;
    if (freed_bytes)
        *freed_bytes = freed;
    if (freed && !persist(entry, error)) {
        return false;
    }
    return true;
}
bool TranscriptStore::read_locked(
    Entry& entry,
    std::uint64_t from_offset,
    std::size_t max_bytes,
    std::string* bytes,
    std::uint64_t* from,
    std::uint64_t* total_bytes,
    std::uint64_t* earliest_offset,
    std::string* error,
    std::uint64_t* file_offset
) {
    if (!entry.initialized) {
        if (error)
            *error = "transcript archive is unavailable or expired";
        return false;
    }
    if (!flush(entry, error))
        return false;
    auto start = std::min(std::max(from_offset, entry.earliest_offset), entry.total_bytes);
    auto end = entry.total_bytes;
    for (const auto& gap : entry.gaps) {
        if (start >= gap.from_offset && start < gap.to_offset)
            start = gap.to_offset;
        else if (gap.from_offset > start) {
            end = gap.from_offset;
            break;
        }
    }
    const auto physical = physical_offset(entry, start);
    const auto available = std::min<std::uint64_t>(end - start, max_bytes);
    if (bytes) {
        bytes->clear();
        if (available
            && !read_range(entry.path, physical, static_cast<std::size_t>(available), bytes, error))
            return false;
    }
    if (from)
        *from = start;
    if (file_offset)
        *file_offset = physical;
    if (total_bytes)
        *total_bytes = entry.total_bytes;
    if (earliest_offset)
        *earliest_offset = entry.earliest_offset;
    return true;
}
bool TranscriptStore::seal_locked(
    Entry& entry,
    const remote_exec::wire::TranscriptSeal& value,
    std::string* error
) {
    if (!open_session_locked(entry, nullptr, error, OpenMode::Continue, value.captured_through))
        return false;
    if (value.captured_through != entry.total_bytes) {
        if (error)
            *error = "transcript seal does not match capture cursor";
        return false;
    }
    if (const auto captured = value.completion.as_captured()) {
        if (captured->final_offset < value.captured_through
            || (captured->outcome.as_exited()
                && captured->final_offset != value.captured_through)) {
            if (error)
                *error = "captured terminal does not match source final offset";
            return false;
        }
    }
    if (entry.seal) {
        if (remote_exec::id_tlv::encode(*entry.seal, 0U)
            != remote_exec::id_tlv::encode(value, 0U)) {
            if (error)
                *error = "conflicting transcript seal";
            return false;
        }
        return true;
    }
    if (!close_output(entry, error))
        return false;
    entry.seal = std::make_shared<const remote_exec::wire::TranscriptSeal>(value);
    entry.last_touched_ms = wall_time_ms();
    if (!persist(entry, error)) {
        entry.seal.reset();
        return false;
    }
    return true;
}
bool TranscriptStore::offsets_locked(
    Entry& entry,
    std::uint64_t* earliest_offset,
    std::uint64_t* total_bytes,
    std::string* error
) const {
    if (!entry.initialized) {
        if (error)
            *error = "unknown transcript";
        return false;
    }
    if (earliest_offset)
        *earliest_offset = entry.earliest_offset;
    if (total_bytes)
        *total_bytes = entry.total_bytes;
    return true;
}

void TranscriptStore::load_existing() {
    for (const auto& owner : path_utils::read_directory_entries(config_.dir)) {
        if (owner.is_regular_file
            && (owner.name.compare(0U, 8U, "session-") == 0U
                || (owner.name.size() > 4U
                    && (owner.name.compare(owner.name.size() - 4U, 4U, ".log") == 0U
                        || owner.name.compare(owner.name.size() - 4U, 4U, ".tlv") == 0U))))
            throw std::runtime_error(
                "flat transcript layout is no longer supported; move or remove old transcript "
                "files before starting"
            );
        if (!owner.is_directory || owner.is_symlink)
            continue;
        if (!canonical_uuid(owner.name) && owner.name.compare(0U, 7U, "broker-") != 0U
            && (owner.name.empty() || owner.name[0] != '@'))
            continue;
        std::string broker_id;
        if (!decode_owner_component(owner.name, &broker_id))
            throw std::runtime_error("invalid transcript broker directory `" + owner.name + "`");
        const auto dir = owner_path(config_, broker_id);
        move_legacy_path(path_utils::join_path(config_.dir, owner.name), dir);
        const auto files = path_utils::read_directory_entries(dir);
        for (const auto& info : files) {
            if (!info.is_regular_file || info.is_symlink)
                continue;
            if (info.name.size() > 8U
                && (info.name.compare(info.name.size() - 8U, 8U, ".log.tmp") == 0
                    || info.name.compare(info.name.size() - 8U, 8U, ".tlv.tmp") == 0)) {
                // Startup owns the root exclusively; no live rewrite can be
                // using an unfinished temporary file from the previous run.
                (void)path_utils::remove_path(path_utils::join_path(dir, info.name));
                continue;
            }
            if (info.name.compare(0U, 8U, "session-") == 0 && info.name.size() >= 5U
                && info.name.compare(info.name.size() - 5U, 5U, ".json") == 0)
                throw std::runtime_error(
                    "unsupported transcript metadata format; explicit migration required"
                );
            if (info.name.size() <= METADATA_SUFFIX.size()
                || info.name.compare(
                       info.name.size() - METADATA_SUFFIX.size(),
                       METADATA_SUFFIX.size(),
                       METADATA_SUFFIX
                   ) != 0)
                continue;
            const std::string path = path_utils::join_path(dir, info.name);
            std::string bytes;
            std::string metadata_error;
            if (!read_metadata_bytes(path, &bytes, &metadata_error))
                throw std::runtime_error(metadata_error);
            const auto holder = std::make_shared<Entry>();
            Entry& entry = *holder;
            layout::Root saved;
            std::string error;
            if (!layout::Root::decode_file(bytes, &entry.schema_minor, &saved, &error))
                throw std::runtime_error(error + " in `" + path + "`");
            if (saved.id.empty() || saved.id.size() > 120U
                || sanitize_component(saved.id) != saved.id)
                throw std::runtime_error("invalid transcript metadata session ID");
            entry.broker_id = broker_id;
            entry.id = std::move(saved.id);
            entry.total_bytes = saved.total_bytes;
            entry.earliest_offset = saved.earliest_offset;
            entry.gap_markers = saved.gap_markers;
            entry.persistent_fields = std::move(saved.persistent_fields);
            // Fields 5 and 6 stored creation and touch timestamps in minor 0.
            // They are retired, so discard them instead of preserving them into later checkpoints.
            entry.persistent_fields.remove(5U);
            entry.persistent_fields.remove(6U);
            entry.path = session_path(config_, broker_id, entry.id);
            const auto current_metadata = metadata_path(config_, entry.broker_id, entry.id);
            const auto legacy_metadata =
                path_utils::join_path(dir, "session-" + entry.id + METADATA_SUFFIX);
            if (current_metadata != path && legacy_metadata != path)
                throw std::runtime_error("transcript metadata ID does not match its filename");
            if (path == legacy_metadata) {
                move_legacy_path(
                    path_utils::join_path(dir, "session-" + entry.id + LOG_SUFFIX),
                    entry.path
                );
                move_legacy_path(legacy_metadata, current_metadata);
            }
            if (saved.seal.has)
                entry.seal = std::make_shared<const remote_exec::wire::TranscriptSeal>(
                    std::move(saved.seal.value)
                );
            std::uint64_t previous = entry.earliest_offset;
            entry.gaps.reserve(saved.gaps.size());
            for (auto& saved_gap : saved.gaps) {
                if (saved_gap.from_offset < previous || saved_gap.to_offset <= saved_gap.from_offset
                    || saved_gap.to_offset > entry.total_bytes)
                    throw std::runtime_error("invalid transcript gap mapping");
                previous = saved_gap.to_offset;
                TranscriptGap gap;
                gap.from_offset = saved_gap.from_offset;
                gap.to_offset = saved_gap.to_offset;
                gap.reason = TranscriptGapReason::from_storage(saved_gap.reason);
                gap.marker_bytes = saved_gap.marker_bytes;
                // Minor 1 can contain rendered markers without persisted
                // lengths. The root flag selects that payload mapping.
                if (gap.marker_bytes == 0U && entry.gap_markers)
                    gap.marker_bytes = gap_marker(gap).size();
                gap.persistent_fields = std::move(saved_gap.persistent_fields);
                entry.gaps.push_back(std::move(gap));
            }
            std::uint64_t file_size = 0U;
            path_utils::PathMetadata file_metadata;
            if (!path_utils::path_metadata(entry.path, &file_metadata)) {
                const int code = errno;
                throw std::runtime_error(
                    "transcript metadata has no readable payload `" + path
                    + "`: " + file_failure("stat transcript payload", entry.path, code)
                );
            }
            if (!file_metadata.is_regular_file) {
                throw std::runtime_error(
                    "transcript metadata has no readable payload `" + path
                    + "`: payload is not a regular file `" + entry.path + "`"
                );
            }
            file_size = file_metadata.size;
            std::uint64_t modified = 0U, sidecar_modified = 0U;
            if (!path_utils::modified_time_ms(entry.path, &modified)) {
                const int code = errno;
                throw std::runtime_error(
                    file_failure("stat transcript modification time", entry.path, code)
                );
            }
            if (!path_utils::modified_time_ms(current_metadata, &sidecar_modified)) {
                const int code = errno;
                throw std::runtime_error(
                    file_failure("stat transcript modification time", current_metadata, code)
                );
            }
            modified = std::max(modified, sidecar_modified);
            entry.last_touched_ms = modified;
            const auto expected_size =
                entry.gap_markers ? physical_bytes(entry) : retained_bytes(entry);
            const bool missing_final_marker =
                entry.gap_markers && file_size < expected_size && !entry.gaps.empty()
                && expected_size - file_size <= entry.gaps.back().marker_bytes
                && entry.gaps.back().to_offset == entry.total_bytes;
            if (entry.earliest_offset > entry.total_bytes
                || (file_size < expected_size && !missing_final_marker)
                || (entry.seal && file_size != expected_size && !missing_final_marker)
                || (!entry.seal && file_size > expected_size
                    && !recover_utf8_tail(entry.path, expected_size, &file_size))) {
                entry.io_error = "transcript data does not match its saved mapping";
            } else {
                // A checkpoint fixes logical gaps and the retained base. Only a
                // continuous data suffix may follow it without another checkpoint.
                if (file_size > expected_size)
                    entry.total_bytes += file_size - expected_size;
            }
            entry.initialized = true;
            entry.file_bytes = file_size;
            entry.owner_stats = find_owner_stats(broker_id, true);
            entry.retained.store(retained_bytes(entry));
            entry.touched.store(entry.last_touched_ms);
            entry.inactive.store(bool(entry.seal) || !entry.io_error.empty());
            retained_bytes_.fetch_add(entry.retained.load());
            entry.owner_stats->retained.fetch_add(entry.retained.load());
            if (!entries_.emplace(std::make_pair(broker_id, entry.id), holder).second)
                throw std::runtime_error("duplicate transcript metadata session ID");
            entry_count_.fetch_add(1U);
        }
        // Every payload needs its offset/gap metadata to be resumable. Never
        // ignore an unaccounted payload merely because its sidecar is missing.
        for (const auto& info : path_utils::read_directory_entries(dir)) {
            if (!info.is_regular_file || info.is_symlink || info.name.size() <= LOG_SUFFIX.size()
                || info.name.compare(
                       info.name.size() - LOG_SUFFIX.size(),
                       LOG_SUFFIX.size(),
                       LOG_SUFFIX
                   ) != 0U)
                continue;
            const auto id = info.name.substr(0U, info.name.size() - LOG_SUFFIX.size());
            const auto found = entries_.find(std::make_pair(broker_id, id));
            const auto path = path_utils::join_path(dir, info.name);
            if (found == entries_.end()) {
                path_utils::PathMetadata payload, metadata;
                if (path_utils::path_metadata_no_follow(path, &payload) && payload.size == 0U
                    && !path_utils::path_metadata_no_follow(
                        metadata_path(config_, broker_id, id),
                        &metadata
                    )
                    && errno == ENOENT) {
                    // A crash before the initial checkpoint cannot have
                    // acknowledged this empty, unpublished archive.
                    (void)path_utils::remove_path(path);
                    continue;
                }
            }
            if (found == entries_.end() || found->second->path != path)
                throw std::runtime_error(
                    "transcript payload has no readable metadata `" + path + "`"
                );
        }
        (void)path_utils::remove_directory(dir);
    }
}

std::uint64_t TranscriptStore::physical_offset(const Entry& entry, std::uint64_t logical) const {
    const auto end = std::min(std::max(logical, entry.earliest_offset), entry.total_bytes);
    auto result = end - entry.earliest_offset;
    for (const auto& gap : entry.gaps) {
        const auto start = std::max(gap.from_offset, entry.earliest_offset);
        const auto stop = std::min(gap.to_offset, end);
        if (stop > start) {
            result -= stop - start;
        }
    }
    if (entry.gap_markers) {
        for (const auto& gap : entry.gaps) {
            if (gap.to_offset > entry.earliest_offset && gap.to_offset <= end)
                result += gap.marker_bytes;
        }
    }
    return result;
}

std::uint64_t TranscriptStore::logical_offset(const Entry& entry, std::uint64_t physical) const {
    auto logical = entry.earliest_offset;
    std::uint64_t cursor = 0U;
    for (const auto& gap : entry.gaps) {
        if (gap.to_offset <= entry.earliest_offset)
            continue;
        const auto start = std::max(gap.from_offset, entry.earliest_offset);
        const auto marker_start = cursor + start - logical;
        if (physical < marker_start)
            return std::min(logical + physical - cursor, entry.total_bytes);
        cursor = marker_start;
        if (entry.gap_markers) {
            const auto marker_end = cursor + gap.marker_bytes;
            if (physical < marker_end)
                return gap.to_offset;
            cursor = marker_end;
        }
        logical = gap.to_offset;
    }
    return std::min(logical + (physical > cursor ? physical - cursor : 0U), entry.total_bytes);
}

std::uint64_t TranscriptStore::logical_payload_offset(
    const Entry& entry,
    std::uint64_t payload
) const {
    auto result = entry.earliest_offset + std::min(payload, retained_bytes(entry));
    for (const auto& gap : entry.gaps) {
        const auto start = std::max(gap.from_offset, entry.earliest_offset);
        if (gap.to_offset > start && start <= result)
            result += gap.to_offset - start;
    }
    return std::min(result, entry.total_bytes);
}

std::uint64_t TranscriptStore::retained_bytes(const Entry& entry) const {
    const std::uint64_t span =
        entry.total_bytes > entry.earliest_offset ? entry.total_bytes - entry.earliest_offset : 0U;
    std::uint64_t gaps = 0U;
    for (std::size_t i = 0U; i < entry.gaps.size(); ++i) {
        const std::uint64_t start = entry.gaps[i].from_offset > entry.earliest_offset
                                        ? entry.gaps[i].from_offset
                                        : entry.earliest_offset;
        const std::uint64_t end = entry.gaps[i].to_offset < entry.total_bytes
                                      ? entry.gaps[i].to_offset
                                      : entry.total_bytes;
        if (end > start) {
            gaps += end - start;
        }
    }
    return span > gaps ? span - gaps : 0U;
}

bool TranscriptStore::rotate_to(
    Entry* entry,
    std::uint64_t target,
    std::uint64_t* freed_bytes,
    std::string* error
) {
    if (freed_bytes != nullptr) {
        *freed_bytes = 0U;
    }
    std::uint64_t aligned;
    try {
        aligned = aligned_offset(*entry, target);
    } catch (...) {
        return failed(error, exception_message(std::current_exception()));
    }
    if (aligned <= entry->earliest_offset) {
        return true;
    }
    const std::uint64_t before = physical_bytes(*entry);
    if (!rewrite_suffix(entry, aligned, error)) {
        return false;
    }
    std::vector<TranscriptGap> remaining;
    for (std::size_t i = 0U; i < entry->gaps.size(); ++i) {
        if (entry->gaps[i].to_offset <= aligned) {
            continue;
        }
        TranscriptGap gap = entry->gaps[i];
        if (gap.from_offset < aligned) {
            gap.from_offset = aligned;
        }
        remaining.push_back(gap);
    }
    entry->gaps.swap(remaining);
    entry->earliest_offset = aligned;
    const std::uint64_t after = physical_bytes(*entry);
    entry->file_bytes = physical_bytes(*entry);
    if (freed_bytes != nullptr) {
        *freed_bytes = before > after ? before - after : 0U;
    }
    return true;
}

bool TranscriptStore::persist(Entry& entry, std::string* error) const {
    entry.checkpoint_pending = true;
    std::string bytes;
    try {
        // Borrow known values from the operation owner. Generated code owns
        // the disk layout and keeps only unknown fields plus immutable raw seal.
        std::vector<std::string> gap_reasons;
        gap_reasons.reserve(entry.gaps.size());
        for (const auto& gap : entry.gaps)
            gap_reasons.push_back(gap.reason.stored_value());

        std::vector<layout::GapRef> gaps;
        gaps.reserve(entry.gaps.size());
        for (std::size_t index = 0U; index < entry.gaps.size(); ++index) {
            const auto& gap = entry.gaps[index];
            gaps.push_back(
                layout::GapRef{
                    gap.from_offset,
                    gap.to_offset,
                    gap_reasons[index],
                    gap.marker_bytes,
                    gap.persistent_fields
                }
            );
        }
        bytes =
            layout::RootRef{
                entry.id,
                entry.total_bytes,
                entry.earliest_offset,
                entry.seal.get(),
                gaps,
                entry.gap_markers,
                entry.persistent_fields
            }
                .encode_file(entry.schema_minor);
    } catch (...) {
        return failed(
            error,
            "encode transcript metadata `" + metadata_path(config_, entry.broker_id, entry.id)
                + "`: " + exception_message(std::current_exception())
        );
    }
    const auto path = metadata_path(config_, entry.broker_id, entry.id);
    const auto temp = path + ".tmp";
    TemporaryFile cleanup(temp);
    ScopedFile metadata(path_utils::open_file(temp, "wb"));
    if (!metadata.valid()) {
        const int code = errno;
        return failed(error, file_failure("open transcript metadata", temp, code));
    }
    cleanup.owned = true;
    errno = 0;
    if (!stdio_retry::fwrite_all(metadata.get(), bytes.data(), bytes.size())) {
        const int code = errno;
        return failed(error, file_failure("fwrite transcript metadata", temp, code));
    }
    if (metadata.close() != 0) {
        const int code = errno;
        return failed(error, file_failure("fclose transcript metadata", temp, code));
    }
    if (!path_utils::rename_path(temp, path)) {
        const int code = errno;
        return failed(error, file_failure("replace transcript metadata", path, code));
    }
    cleanup.owned = false;
    entry.checkpoint_pending = false;
    return true;
}

bool TranscriptStore::enforce_session_cap(
    Entry* entry,
    std::uint64_t* freed_bytes,
    std::string* error
) {
    if (freed_bytes)
        *freed_bytes = 0U;
    const auto retained = retained_bytes(*entry);
    if (retained <= config_.per_session_bytes)
        return true;
    // Ordinary output is append-only. Oversized output pays for one large
    // prefix trim, leaving a quarter-window for subsequent append-only writes.
    const auto keep = config_.per_session_bytes - config_.per_session_bytes / 4U;
    return rotate_to(entry, logical_offset(*entry, retained - keep), freed_bytes, error);
}
bool TranscriptStore::rewrite_suffix(Entry* entry, std::uint64_t from_offset, std::string* error) {
    if (!close_output(*entry, error))
        return false;
    errno = 0;
    std::ifstream source(entry->path.c_str(), std::ios::binary);
    if (!source) {
        const int code = errno;
        return failed(error, file_failure("open transcript rotation source", entry->path, code));
    }
    errno = 0;
    source.seekg(static_cast<std::streamoff>(physical_offset(*entry, from_offset)));
    if (!source) {
        const int code = errno;
        return failed(error, file_failure("seek transcript rotation source", entry->path, code));
    }
    const auto temp = entry->path + ".tmp";
    TemporaryFile cleanup(temp);
    errno = 0;
    std::ofstream output(temp.c_str(), std::ios::binary | std::ios::trunc);
    if (!output) {
        const int code = errno;
        return failed(error, file_failure("open transcript rotation destination", temp, code));
    }
    cleanup.owned = true;
    auto remaining = physical_bytes(*entry) - physical_offset(*entry, from_offset);
    char buffer[64U * 1024U];
    while (remaining) {
        const auto chunk =
            static_cast<std::size_t>(std::min<std::uint64_t>(remaining, sizeof(buffer)));
        errno = 0;
        source.read(buffer, static_cast<std::streamsize>(chunk));
        const int read_code = errno;
        if (source.gcount() != static_cast<std::streamsize>(chunk))
            return failed(
                error,
                (source.bad()
                     ? file_failure("read transcript rotation source", entry->path, read_code)
                     : "unexpected EOF reading transcript rotation source `" + entry->path + "`")
                    + " (expected " + std::to_string(chunk) + " bytes)"
            );
        errno = 0;
        output.write(buffer, static_cast<std::streamsize>(chunk));
        if (!output) {
            const int code = errno;
            return failed(error, file_failure("write transcript rotation destination", temp, code));
        }
        remaining -= chunk;
    }
    source.close();
    errno = 0;
    output.flush();
    if (!output) {
        const int code = errno;
        return failed(error, file_failure("flush transcript rotation destination", temp, code));
    }
    errno = 0;
    output.close();
    if (!output) {
        const int code = errno;
        return failed(error, file_failure("close transcript rotation destination", temp, code));
    }
    if (!path_utils::rename_path(temp, entry->path)) {
        const int code = errno;
        return failed(error, file_failure("replace transcript after rotation", entry->path, code));
    }
    cleanup.owned = false;
    return true;
}

std::uint64_t TranscriptStore::aligned_offset(const Entry& entry, std::uint64_t offset) const {
    if (offset >= entry.total_bytes)
        return entry.total_bytes;
    if (offset <= entry.earliest_offset)
        return entry.earliest_offset;
    return logical_offset(
        entry,
        floor_utf8_boundary(entry.path, physical_offset(entry, offset), 0U)
    );
}

bool TranscriptStore::perform(
    const std::string& broker_id,
    const std::string& id,
    const std::function<bool()>& active,
    const std::function<void(Locked&)>& operation,
    std::string*
) {
    if (active && !active())
        return false;
    std::string error;
    (void)maintenance(&error);
    for (;;) {
        const auto entry = find_entry(broker_id, id, true);
        bool retired;
        bool cancelled = false;
        bool completed = false;
        {
            std::lock_guard<std::mutex> lock(entry->mutex);
            retired = entry->retired.load();
            if (!retired) {
                cancelled = active && !active();
                if (cancelled) {
                    if (!entry->initialized) {
                        entry->retired.store(true);
                        retired = true;
                    }
                } else {
                    Locked view(*this, *entry);
                    try {
                        operation(view);
                    } catch (...) {
                        publish_accounting(*entry);
                        throw;
                    }
                    publish_accounting(*entry);
                    completed = true;
                    if (!entry->initialized) {
                        entry->retired.store(true);
                        retired = true;
                    }
                }
            }
        }
        if (retired) {
            std::lock_guard<std::mutex> catalog(mutex_);
            const auto current = entries_.find(std::make_pair(broker_id, id));
            if (current != entries_.end() && current->second == entry) {
                entries_.erase(current);
                entry_count_.fetch_sub(1U);
            }
            if (cancelled)
                return false;
            if (completed)
                return true;
            continue;
        }
        if (cancelled)
            return false;
        break;
    }
    std::string owner_error;
    (void)maintain_owner(broker_id, &owner_error);
    // The archive callback has already determined its operation result.
    // Soft-waterline reclamation can fail on another archive; retain its
    // cleanup ownership and diagnostics without replacing that result.
    (void)maintenance(&error, owner_error);
    return true;
}

bool TranscriptStore::Locked::missing() const {
    if (entry_.initialized)
        return false;
    path_utils::PathMetadata metadata;
    if (path_utils::path_metadata_no_follow(entry_.path, &metadata) || errno != ENOENT)
        return false;
    return !path_utils::path_metadata_no_follow(
               metadata_path(store_.config_, entry_.broker_id, entry_.id),
               &metadata
           )
           && errno == ENOENT;
}

bool TranscriptStore::Locked::open_session(
    const std::string& id,
    TranscriptOpenResult* result,
    std::string* error
) {
    if (id != entry_.id)
        throw std::logic_error("transcript operation crossed archive ownership");
    return store_.open_session_locked(entry_, result, error, OpenMode::Existing, 0U);
}
bool TranscriptStore::Locked::create_session(
    const std::string& id,
    TranscriptOpenResult* result,
    std::string* error,
    bool* already_exists
) {
    if (id != entry_.id)
        throw std::logic_error("transcript operation crossed archive ownership");
    return store_.open_session_locked(entry_, result, error, OpenMode::New, 0U, already_exists);
}
bool TranscriptStore::Locked::continue_session(
    const std::string& id,
    std::uint64_t from_offset,
    TranscriptOpenResult* result,
    std::string* error
) {
    if (id != entry_.id)
        throw std::logic_error("transcript operation crossed archive ownership");
    return store_.open_session_locked(entry_, result, error, OpenMode::Continue, from_offset);
}
bool TranscriptStore::Locked::append(
    const std::string& id,
    std::uint64_t from,
    const std::string& bytes,
    std::string* error
) {
    return append(
        id,
        from,
        ByteView(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size()),
        error
    );
}
bool TranscriptStore::Locked::append(
    const std::string& id,
    std::uint64_t from,
    ByteView bytes,
    std::string* error
) {
    if (id != entry_.id)
        throw std::logic_error("transcript operation crossed archive ownership");
    return store_.append_locked(entry_, from, bytes, error);
}
bool TranscriptStore::Locked::append(
    const std::string& id,
    std::uint64_t from,
    const OwnedBytes& bytes,
    std::string* error
) {
    if (id != entry_.id)
        throw std::logic_error("transcript operation crossed archive ownership");
    return store_.append_locked(entry_, from, ByteView(), error, &bytes);
}
bool TranscriptStore::Locked::record_gap(
    const std::string& id,
    std::uint64_t from,
    std::uint64_t to,
    TranscriptGapReason reason,
    std::string* error
) {
    if (id != entry_.id)
        throw std::logic_error("transcript operation crossed archive ownership");
    return store_.record_gap_locked(entry_, from, to, std::move(reason), error);
}
bool TranscriptStore::Locked::read(
    const std::string& id,
    std::uint64_t from,
    std::size_t max,
    std::string* bytes,
    std::uint64_t* actual_from,
    std::uint64_t* total,
    std::uint64_t* earliest,
    std::string* error,
    std::uint64_t* physical
) {
    if (id != entry_.id)
        throw std::logic_error("transcript operation crossed archive ownership");
    return store_
        .read_locked(entry_, from, max, bytes, actual_from, total, earliest, error, physical);
}
bool TranscriptStore::Locked::rotate_for_quota(
    const std::string& id,
    std::uint64_t max,
    std::uint64_t* freed,
    std::string* error
) {
    if (id != entry_.id)
        throw std::logic_error("transcript operation crossed archive ownership");
    std::uint64_t reclaimed = 0U;
    const bool ok = store_.rotate_for_quota_locked(entry_, max, &reclaimed, error);
    if (freed)
        *freed = reclaimed;
    return ok;
}
bool TranscriptStore::Locked::seal(
    const std::string& id,
    const remote_exec::wire::TranscriptSeal& value,
    std::string* error
) {
    if (id != entry_.id)
        throw std::logic_error("transcript operation crossed archive ownership");
    return store_.seal_locked(entry_, value, error);
}
bool TranscriptStore::Locked::offsets(
    const std::string& id,
    std::uint64_t* earliest,
    std::uint64_t* total,
    std::string* error
) const {
    if (id != entry_.id)
        throw std::logic_error("transcript operation crossed archive ownership");
    return store_.offsets_locked(entry_, earliest, total, error);
}
bool TranscriptStore::open_session(
    const std::string& broker_id,
    const std::string& id,
    TranscriptOpenResult* result,
    std::string* error
) {
    bool ok = false;
    const bool performed = perform(
        broker_id,
        id,
        {},
        [&](Locked& view) { ok = view.open_session(id, result, error); },
        error
    );
    return performed && ok;
}
bool TranscriptStore::create_session(
    const std::string& broker_id,
    const std::string& id,
    TranscriptOpenResult* result,
    std::string* error,
    bool* already_exists
) {
    bool ok = false;
    const bool performed = perform(
        broker_id,
        id,
        {},
        [&](Locked& view) { ok = view.create_session(id, result, error, already_exists); },
        error
    );
    return performed && ok;
}
bool TranscriptStore::continue_session(
    const std::string& broker_id,
    const std::string& id,
    std::uint64_t from_offset,
    TranscriptOpenResult* result,
    std::string* error
) {
    bool ok = false;
    const bool performed = perform(
        broker_id,
        id,
        {},
        [&](Locked& view) { ok = view.continue_session(id, from_offset, result, error); },
        error
    );
    return performed && ok;
}
bool TranscriptStore::append(
    const std::string& broker_id,
    const std::string& id,
    std::uint64_t from,
    const std::string& bytes,
    std::string* error
) {
    bool ok = false;
    const bool performed = perform(
        broker_id,
        id,
        {},
        [&](Locked& view) { ok = view.append(id, from, bytes, error); },
        error
    );
    return performed && ok;
}
bool TranscriptStore::record_gap(
    const std::string& broker_id,
    const std::string& id,
    std::uint64_t from,
    std::uint64_t to,
    TranscriptGapReason reason,
    std::string* error
) {
    bool ok = false;
    const bool performed = perform(
        broker_id,
        id,
        {},
        [&](Locked& view) { ok = view.record_gap(id, from, to, std::move(reason), error); },
        error
    );
    return performed && ok;
}
bool TranscriptStore::read(
    const std::string& broker_id,
    const std::string& id,
    std::uint64_t from,
    std::size_t max,
    std::string* bytes,
    std::uint64_t* actual_from,
    std::uint64_t* total,
    std::uint64_t* earliest,
    std::string* error,
    std::uint64_t* physical
) {
    bool ok = false;
    const bool performed = perform(
        broker_id,
        id,
        {},
        [&](Locked& view) {
            ok = view.read(id, from, max, bytes, actual_from, total, earliest, error, physical);
        },
        error
    );
    return performed && ok;
}
bool TranscriptStore::rotate_for_quota(
    const std::string& broker_id,
    const std::string& id,
    std::uint64_t max,
    std::uint64_t* freed,
    std::string* error
) {
    bool ok = false;
    const bool performed = perform(
        broker_id,
        id,
        {},
        [&](Locked& view) { ok = view.rotate_for_quota(id, max, freed, error); },
        error
    );
    return performed && ok;
}
bool TranscriptStore::seal(
    const std::string& broker_id,
    const std::string& id,
    const remote_exec::wire::TranscriptSeal& value,
    std::string* error
) {
    bool ok = false;
    const bool performed =
        perform(broker_id, id, {}, [&](Locked& view) { ok = view.seal(id, value, error); }, error);
    return performed && ok;
}
bool TranscriptStore::offsets(
    const std::string& broker_id,
    const std::string& id,
    std::uint64_t* earliest,
    std::uint64_t* total,
    std::string* error
) const {
    const auto entry = find_entry(broker_id, id, false);
    if (!entry) {
        if (error)
            *error = "unknown transcript";
        return false;
    }
    std::lock_guard<std::mutex> lock(entry->mutex);
    return !entry->retired.load() && offsets_locked(*entry, earliest, total, error);
}
