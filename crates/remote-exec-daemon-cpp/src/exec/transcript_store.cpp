#include "exec/transcript_store.h"
#include <cerrno>
#include <stdexcept>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <vector>

#include "core/json_value.h"
#include "generated/wire_codecs.h"
#include "platform/path_utils.h"
#include "platform/platform.h"

namespace {

const std::string LOG_SUFFIX(".log");
const std::string METADATA_SUFFIX(".json");

std::string sanitize_component(const std::string& value) {
    std::string output;
    output.reserve(value.size());
    for (std::size_t i = 0U; i < value.size(); ++i) {
        const unsigned char byte = static_cast<unsigned char>(value[i]);
        const bool safe = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z')
                          || (byte >= '0' && byte <= '9') || byte == '-' || byte == '_'
                          || byte == '.';
        output.push_back(safe ? static_cast<char>(byte) : '_');
    }
    if (output.empty() || output == "." || output == "..") {
        return "session";
    }
    return output;
}

std::string session_path(const TranscriptStore::Config& config, const std::string& id) {
    return path_utils::join_path(config.dir, "session-" + sanitize_component(id) + LOG_SUFFIX);
}

std::string metadata_path(const TranscriptStore::Config& config, const std::string& id) {
    return path_utils::join_path(config.dir, "session-" + sanitize_component(id) + METADATA_SUFFIX);
}

std::string json_escape(const std::string& value) {
    std::string output;
    output.reserve(value.size() + 8U);
    for (std::size_t i = 0U; i < value.size(); ++i) {
        const char ch = value[i];
        switch (ch) {
        case '\\':
            output += "\\\\";
            break;
        case '"':
            output += "\\\"";
            break;
        case '\n':
            output += "\\n";
            break;
        case '\r':
            output += "\\r";
            break;
        case '\t':
            output += "\\t";
            break;
        default:
            output.push_back(ch);
            break;
        }
    }
    return output;
}

bool read_file_size(const std::string& path, std::uint64_t* size) {
    path_utils::PathMetadata metadata;
    if (!path_utils::path_metadata(path, &metadata)) {
        if (errno != ENOENT)
            return false;
        *size = 0U;
        return true;
    }
    *size = metadata.is_regular_file ? metadata.size : 0U;
    return true;
}

bool read_metadata_text(const std::string& path, std::string* text) {
    FILE* file = path_utils::open_file(path, "rb");
    if (file == nullptr) {
        return false;
    }
    text->clear();
    char buffer[4096];
    for (;;) {
        const std::size_t read = std::fread(buffer, 1U, sizeof(buffer), file);
        text->append(buffer, read);
        if (read < sizeof(buffer)) {
            break;
        }
    }
    const bool failed = std::ferror(file) != 0;
    std::fclose(file);
    return !failed;
}

bool read_range(
    const std::string& path,
    std::uint64_t offset,
    std::size_t length,
    std::string* bytes
) {
    std::ifstream input(path.c_str(), std::ios::binary);
    if (!input) {
        return false;
    }
    input.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!input) {
        return false;
    }
    if (length == 0U) {
        bytes->clear();
        return true;
    }
    bytes->assign(length, '\0');
    input.read(&(*bytes)[0], static_cast<std::streamsize>(length));
    bytes->resize(static_cast<std::size_t>(input.gcount()));
    return !input.bad() && bytes->size() == length;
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
    if (!read_range(path, start, static_cast<std::size_t>(relative - start + 1U), &window)) {
        return earliest_offset + start;
    }
    std::size_t index = window.size();
    while (index > 0U && (static_cast<unsigned char>(window[index - 1U]) & 0xC0U) == 0x80U) {
        --index;
    }
    if (index == 0U) {
        return earliest_offset + start;
    }
    return earliest_offset + start + static_cast<std::uint64_t>(index - 1U);
}

} // namespace

TranscriptStore::TranscriptStore(const Config& config) : mutex_(), config_(config), entries_() {
    if (!config_.dir.empty()) {
        path_utils::make_directory_if_missing(config_.dir);
    }
    BasicLockGuard lock(mutex_);
    load_existing();
    std::string error;
    if (!cleanup_expired(nullptr, &error))
        throw std::runtime_error(error);
}

bool TranscriptStore::open_session_locked(
    const std::string& id,
    TranscriptOpenResult* result,
    std::string* error,
    std::vector<TranscriptRotation>* rotations
) {
    if (config_.dir.empty()) {
        if (error != nullptr) {
            *error = "exec_output_dir is not configured";
        }
        return false;
    }
    if (!cleanup_expired(rotations, error))
        return false;
    std::map<std::string, Entry>::iterator it = entries_.find(id);
    if (it == entries_.end()) {
        Entry entry;
        entry.id = id;
        entry.path = session_path(config_, id);
        entry.created_at_ms = platform::monotonic_ms();
        entry.last_touched_ms = entry.created_at_ms;
        std::uint64_t size = 0U;
        if (!read_file_size(entry.path, &size)) {
            if (error != nullptr) {
                *error = "failed to stat transcript";
            }
            return false;
        }
        entry.total_bytes = size;
        path_utils::create_parent_directories(entry.path);
        std::ofstream create(entry.path.c_str(), std::ios::binary | std::ios::app);
        if (!create) {
            if (error != nullptr) {
                *error = "failed to create transcript";
            }
            return false;
        }
        create.close();
        if (!create) {
            if (error)
                *error = "failed to close transcript";
            return false;
        }
        it = entries_.insert(std::make_pair(id, entry)).first;
        if (!persist(it->second)) {
            if (error)
                *error = "failed to persist transcript metadata";
            return false;
        }
    } else {
        it->second.last_touched_ms = platform::monotonic_ms();
        if (!persist(it->second)) {
            if (error)
                *error = "failed to persist transcript metadata";
            return false;
        }
    }
    if (result != nullptr) {
        result->path = it->second.path;
        result->received_offset = it->second.total_bytes;
        result->total_bytes = it->second.total_bytes;
        result->earliest_offset = it->second.earliest_offset;
        result->seal = it->second.seal;
    }
    return true;
}

bool TranscriptStore::append_locked(
    const std::string& id,
    std::uint64_t from_offset,
    const std::string& bytes,
    std::vector<TranscriptRotation>* rotations,
    std::string* error
) {
    std::map<std::string, Entry>::iterator it = entries_.find(id);
    if (it == entries_.end()) {
        if (error != nullptr) {
            *error = "unknown transcript";
        }
        return false;
    }
    Entry& entry = it->second;
    if (from_offset > entry.total_bytes) {
        if (error != nullptr) {
            *error = "transcript append starts past the current end";
        }
        return false;
    }
    const std::uint64_t skip = std::min<std::uint64_t>(
        entry.total_bytes - from_offset,
        static_cast<std::uint64_t>(bytes.size())
    );
    if (entry.seal && skip < static_cast<std::uint64_t>(bytes.size())) {
        if (error)
            *error = "transcript is sealed";
        return false;
    }
    if (skip < static_cast<std::uint64_t>(bytes.size())) {
        std::ofstream output(entry.path.c_str(), std::ios::binary | std::ios::app);
        if (!output) {
            if (error != nullptr) {
                *error = "failed to open transcript for append";
            }
            return false;
        }
        const auto before_physical = retained_bytes(entry);
        output.write(
            bytes.data() + static_cast<std::ptrdiff_t>(skip),
            static_cast<std::streamsize>(bytes.size() - skip)
        );
        output.flush();
        output.close();
        if (!output) {
            // A failed write/close may have committed a prefix. Keep the live
            // cursor truthful for a later retry without claiming an Ack.
            std::uint64_t physical = before_physical;
            if (read_file_size(entry.path, &physical) && physical > before_physical)
                entry.total_bytes += physical - before_physical;
            if (error)
                *error = "failed to flush or close transcript append";
            return false;
        }
        entry.total_bytes += static_cast<std::uint64_t>(bytes.size()) - skip;
    }
    entry.last_touched_ms = platform::monotonic_ms();
    std::uint64_t session_freed = 0U;
    if (!enforce_session_cap(&entry, &session_freed, error)) {
        return false;
    }
    if (session_freed > 0U && rotations != nullptr) {
        rotations->push_back(TranscriptRotation(entry.id, session_freed));
    }
    if (!persist(entry)) {
        if (error)
            *error = "failed to persist transcript metadata";
        return false;
    }
    return enforce_total_cap(rotations, error);
}

bool TranscriptStore::record_gap_locked(
    const std::string& id,
    std::uint64_t from_offset,
    std::uint64_t to_offset,
    const std::string& reason,
    std::string* error
) {
    const auto found = entries_.find(id);
    if (found == entries_.end() || from_offset > to_offset
        || from_offset > found->second.total_bytes) {
        if (error != nullptr) {
            *error = "invalid transcript gap";
        }
        return false;
    }
    Entry& entry = found->second;
    if (to_offset <= entry.total_bytes) {
        if (!persist(entry)) {
            if (error)
                *error = "failed to persist transcript gap";
            return false;
        }
        return true;
    }
    if (entry.seal) {
        if (error)
            *error = "transcript is sealed";
        return false;
    }
    const auto start = entry.total_bytes;
    if (!entry.gaps.empty() && entry.gaps.back().to_offset == start
        && entry.gaps.back().reason == reason) {
        entry.gaps.back().to_offset = to_offset;
    } else {
        entry.gaps.push_back(TranscriptGap(start, to_offset, reason));
    }
    entry.total_bytes = to_offset;
    entry.last_touched_ms = platform::monotonic_ms();
    if (!persist(entry)) {
        if (error)
            *error = "failed to persist transcript gap";
        return false;
    }
    return true;
}

bool TranscriptStore::rotate_for_quota_locked(
    const std::string& id,
    std::uint64_t max_free,
    std::uint64_t* freed_bytes,
    std::string* error
) {
    if (freed_bytes != nullptr) {
        *freed_bytes = 0U;
    }
    std::map<std::string, Entry>::iterator it = entries_.find(id);
    if (it == entries_.end()) {
        return true;
    }
    const std::uint64_t target =
        logical_offset(it->second, std::min(max_free, retained_bytes(it->second)));
    if (!rotate_to(&it->second, target, freed_bytes, error)) {
        return false;
    }
    if (freed_bytes != nullptr && *freed_bytes > 0U) {
        if (!persist(it->second)) {
            if (error)
                *error = "failed to persist transcript rotation";
            return false;
        }
    }
    return true;
}

bool TranscriptStore::read_locked(
    const std::string& id,
    std::uint64_t from_offset,
    std::size_t max_bytes,
    std::string* bytes,
    std::uint64_t* from,
    std::uint64_t* total_bytes,
    std::uint64_t* earliest_offset,
    std::string* error,
    std::uint64_t* file_offset
) {
    const auto it = entries_.find(id);
    if (it == entries_.end()) {
        if (error != nullptr) {
            *error = "unknown transcript";
        }
        return false;
    }
    const Entry& entry = it->second;
    auto start = std::min(std::max(from_offset, entry.earliest_offset), entry.total_bytes);
    auto end = entry.total_bytes;
    for (const auto& gap : entry.gaps) {
        if (start >= gap.from_offset && start < gap.to_offset) {
            start = gap.to_offset;
        } else if (gap.from_offset > start) {
            end = gap.from_offset;
            break;
        }
    }
    const auto physical = physical_offset(entry, start);
    const auto available = std::min<std::uint64_t>(end - start, max_bytes);
    if (bytes != nullptr) {
        bytes->clear();
        if (available > 0U
            && !read_range(entry.path, physical, static_cast<std::size_t>(available), bytes)) {
            if (error != nullptr) {
                *error = "failed to read transcript";
            }
            return false;
        }
    }
    if (from != nullptr) {
        *from = start;
    }
    if (file_offset != nullptr) {
        *file_offset = physical;
    }
    if (total_bytes != nullptr) {
        *total_bytes = entry.total_bytes;
    }
    if (earliest_offset != nullptr) {
        *earliest_offset = entry.earliest_offset;
    }
    return true;
}

bool TranscriptStore::seal_locked(
    const std::string& id,
    const remote_exec::wire::TranscriptSeal& value,
    std::string* error,
    std::vector<TranscriptRotation>* rotations
) {
    const auto it = entries_.find(id);
    if (it == entries_.end()) {
        if (error)
            *error = "unknown transcript";
        return false;
    }
    if (value.captured_through != it->second.total_bytes) {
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
    if (it->second.seal) {
        if (remote_exec::wire::encode(*it->second.seal).dump()
            != remote_exec::wire::encode(value).dump()) {
            if (error)
                *error = "conflicting transcript seal";
            return false;
        }
        return enforce_total_cap(rotations, error);
    }
    Entry sealed = it->second;
    sealed.seal = std::make_shared<const remote_exec::wire::TranscriptSeal>(value);
    sealed.last_touched_ms = platform::monotonic_ms();
    if (!persist(sealed)) {
        if (error)
            *error = "failed to persist transcript seal";
        return false;
    }
    it->second = sealed;
    return enforce_total_cap(rotations, error);
}

bool TranscriptStore::offsets_locked(
    const std::string& id,
    std::uint64_t* earliest_offset,
    std::uint64_t* total_bytes,
    std::string* error
) const {
    const std::map<std::string, Entry>::const_iterator it = entries_.find(id);
    if (it == entries_.end()) {
        if (error != nullptr) {
            *error = "unknown transcript";
        }
        return false;
    }
    if (earliest_offset != nullptr) {
        *earliest_offset = it->second.earliest_offset;
    }
    if (total_bytes != nullptr) {
        *total_bytes = it->second.total_bytes;
    }
    return true;
}

void TranscriptStore::load_existing() {
    const std::vector<path_utils::DirectoryEntryInfo> directory_entries =
        path_utils::read_directory_entries(config_.dir);
    for (std::size_t i = 0U; i < directory_entries.size(); ++i) {
        const path_utils::DirectoryEntryInfo& info = directory_entries[i];
        if (!info.is_regular_file) {
            continue;
        }
        if (info.name.size() <= METADATA_SUFFIX.size()
            || info.name.compare(
                   info.name.size() - METADATA_SUFFIX.size(),
                   METADATA_SUFFIX.size(),
                   METADATA_SUFFIX
               ) != 0) {
            continue;
        }
        const std::string path = path_utils::join_path(config_.dir, info.name);
        std::string text;
        if (!read_metadata_text(path, &text)) {
            continue;
        }
        const Json parsed = Json::parse(text, nullptr, false);
        if (parsed.is_discarded() || !parsed.is_object()) {
            continue;
        }
        Entry entry;
        entry.id = parsed.value("id", std::string());
        if (entry.id.empty()) {
            continue;
        }
        entry.path = session_path(config_, entry.id);
        entry.total_bytes = parsed.value("total_bytes", 0ULL);
        entry.earliest_offset = parsed.value("earliest_offset", 0ULL);
        if (parsed.contains("seal")) {
            remote_exec::wire::TranscriptSeal seal;
            std::string error;
            if (!remote_exec::wire::decode(parsed["seal"], &seal, &error))
                continue;
            entry.seal = std::make_shared<const remote_exec::wire::TranscriptSeal>(seal);
        }
        entry.created_at_ms = parsed.value("created_at_ms", 0ULL);
        entry.last_touched_ms = parsed.value("last_touched_ms", entry.created_at_ms);
        const Json gaps = parsed.value("gaps", Json::array());
        if (gaps.is_array()) {
            for (std::size_t gap_index = 0U; gap_index < gaps.size(); ++gap_index) {
                const Json& gap = gaps[gap_index];
                if (!gap.is_object()) {
                    continue;
                }
                entry.gaps.push_back(TranscriptGap(
                    gap.value("from_offset", 0ULL),
                    gap.value("to_offset", 0ULL),
                    gap.value("reason", std::string())
                ));
            }
        }
        std::uint64_t file_size = 0U;
        path_utils::PathMetadata file_metadata;
        if (!path_utils::path_metadata(entry.path, &file_metadata)
            || !file_metadata.is_regular_file) {
            continue;
        }
        file_size = file_metadata.size;
        if (entry.earliest_offset > entry.total_bytes || file_size != retained_bytes(entry)) {
            entry.gaps.clear();
            entry.total_bytes = entry.earliest_offset + file_size;
        }
        if (entry.earliest_offset > entry.total_bytes) {
            continue;
        }
        entries_[entry.id] = entry;
    }
}

bool TranscriptStore::cleanup_expired(
    std::vector<TranscriptRotation>* rotations,
    std::string* error
) {
    const std::uint64_t now = platform::monotonic_ms();
    const std::uint64_t ttl_ms = config_.ttl_seconds * 1000U;
    std::vector<std::string> expired;
    for (std::map<std::string, Entry>::const_iterator it = entries_.begin(); it != entries_.end();
         ++it) {
        if (!it->second.seal) {
            continue;
        }
        if (now > it->second.last_touched_ms && now - it->second.last_touched_ms > ttl_ms) {
            expired.push_back(it->first);
        }
    }
    for (std::size_t i = 0U; i < expired.size(); ++i) {
        std::map<std::string, Entry>::iterator it = entries_.find(expired[i]);
        if (it == entries_.end()) {
            continue;
        }
        if ((!path_utils::remove_path(it->second.path) && errno != ENOENT)
            || (!path_utils::remove_path(metadata_path(config_, it->first)) && errno != ENOENT)) {
            if (error)
                *error = "failed to remove expired transcript";
            return false;
        }
        if (rotations)
            rotations->push_back(TranscriptRotation(it->first, retained_bytes(it->second), true));
        entries_.erase(it);
    }
    return true;
}

bool TranscriptStore::enforce_total_cap(
    std::vector<TranscriptRotation>* rotations,
    std::string* error
) {
    std::uint64_t total = 0U;
    for (std::map<std::string, Entry>::const_iterator it = entries_.begin(); it != entries_.end();
         ++it) {
        total += retained_bytes(it->second);
    }
    while (total > config_.total_bytes && !entries_.empty()) {
        std::map<std::string, Entry>::iterator victim = entries_.end();
        for (std::map<std::string, Entry>::iterator it = entries_.begin(); it != entries_.end();
             ++it) {
            if (!it->second.seal) {
                continue;
            }
            if (victim == entries_.end()
                || it->second.last_touched_ms < victim->second.last_touched_ms) {
                victim = it;
            }
        }
        if (victim != entries_.end()) {
            const std::uint64_t freed = retained_bytes(victim->second);
            total -= freed;
            if ((!path_utils::remove_path(victim->second.path) && errno != ENOENT)
                || (!path_utils::remove_path(metadata_path(config_, victim->first))
                    && errno != ENOENT)) {
                if (error)
                    *error = "failed to remove retained transcript";
                return false;
            }
            if (rotations != nullptr) {
                rotations->push_back(TranscriptRotation(victim->first, freed, true));
            }
            entries_.erase(victim);
            continue;
        }
        // Only live entries remain. Rotate the oldest one rather than evicting it.
        std::map<std::string, Entry>::iterator oldest = entries_.begin();
        for (std::map<std::string, Entry>::iterator it = entries_.begin(); it != entries_.end();
             ++it) {
            if (it->second.last_touched_ms < oldest->second.last_touched_ms) {
                oldest = it;
            }
        }
        const std::uint64_t retained = retained_bytes(oldest->second);
        if (retained == 0U) {
            break;
        }
        const std::uint64_t over = total - config_.total_bytes;
        const std::uint64_t needed = std::min(over, retained);
        const std::uint64_t target = logical_offset(oldest->second, needed);
        std::uint64_t freed = 0U;
        if (!rotate_to(&oldest->second, target, &freed, error)) {
            return false;
        }
        if (freed == 0U) {
            break;
        }
        total = total > freed ? total - freed : 0U;
        if (rotations != nullptr) {
            rotations->push_back(TranscriptRotation(oldest->first, freed));
        }
        if (!persist(oldest->second)) {
            if (error)
                *error = "failed to persist transcript rotation";
            return false;
        }
    }
    while (entries_.size() > config_.max_entries) {
        std::map<std::string, Entry>::iterator victim = entries_.end();
        for (std::map<std::string, Entry>::iterator it = entries_.begin(); it != entries_.end();
             ++it) {
            if (!it->second.seal) {
                continue;
            }
            if (victim == entries_.end()
                || it->second.last_touched_ms < victim->second.last_touched_ms) {
                victim = it;
            }
        }
        if (victim == entries_.end()) {
            break;
        }
        const std::uint64_t freed = retained_bytes(victim->second);
        if ((!path_utils::remove_path(victim->second.path) && errno != ENOENT)
            || (!path_utils::remove_path(metadata_path(config_, victim->first))
                && errno != ENOENT)) {
            if (error)
                *error = "failed to remove retained transcript";
            return false;
        }
        if (rotations != nullptr) {
            rotations->push_back(TranscriptRotation(victim->first, freed, true));
        }
        entries_.erase(victim);
    }
    return true;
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
    return result;
}

std::uint64_t TranscriptStore::logical_offset(const Entry& entry, std::uint64_t physical) const {
    auto result = entry.earliest_offset + std::min(physical, retained_bytes(entry));
    for (const auto& gap : entry.gaps) {
        const auto start = std::max(gap.from_offset, entry.earliest_offset);
        if (gap.to_offset > start && start <= result) {
            result += gap.to_offset - start;
        }
    }
    return std::min(result, entry.total_bytes);
}

std::uint64_t TranscriptStore::retained_bytes(const Entry& entry) const {
    const std::uint64_t span = entry.total_bytes - entry.earliest_offset;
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
    const std::uint64_t aligned = aligned_offset(*entry, target);
    if (aligned <= entry->earliest_offset) {
        return true;
    }
    const std::uint64_t before = retained_bytes(*entry);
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
    const std::uint64_t after = retained_bytes(*entry);
    if (freed_bytes != nullptr) {
        *freed_bytes = before > after ? before - after : 0U;
    }
    return true;
}

bool TranscriptStore::enforce_session_cap(
    Entry* entry,
    std::uint64_t* freed_bytes,
    std::string* error
) {
    if (freed_bytes != nullptr) {
        *freed_bytes = 0U;
    }
    for (;;) {
        const std::uint64_t retained = retained_bytes(*entry);
        if (retained <= config_.per_session_bytes) {
            return true;
        }
        const std::uint64_t needed = retained - config_.per_session_bytes;
        const std::uint64_t target = logical_offset(*entry, needed);
        std::uint64_t freed = 0U;
        if (!rotate_to(entry, target, &freed, error)) {
            return false;
        }
        if (freed == 0U) {
            return true;
        }
        if (freed_bytes != nullptr) {
            *freed_bytes += freed;
        }
    }
}

bool TranscriptStore::rewrite_suffix(Entry* entry, std::uint64_t from_offset, std::string* error) {
    const std::uint64_t file_offset = physical_offset(*entry, from_offset);
    std::string suffix;
    const std::uint64_t remaining = retained_bytes(*entry) - file_offset;
    if (remaining > 0U
        && !read_range(entry->path, file_offset, static_cast<std::size_t>(remaining), &suffix)) {
        if (error != nullptr) {
            *error = "failed to read transcript suffix";
        }
        return false;
    }
    const std::string temp = entry->path + ".tmp";
    {
        std::ofstream output(temp.c_str(), std::ios::binary | std::ios::trunc);
        if (!output) {
            if (error != nullptr) {
                *error = "failed to create transcript temp file";
            }
            return false;
        }
        output.write(suffix.data(), static_cast<std::streamsize>(suffix.size()));
        output.flush();
        output.close();
        if (!output) {
            if (error != nullptr) {
                *error = "failed to write transcript temp file";
            }
            return false;
        }
    }
    if (!path_utils::rename_path(temp, entry->path)) {
        path_utils::remove_path(temp);
        if (error != nullptr) {
            *error = "failed to replace transcript";
        }
        return false;
    }
    return true;
}

std::uint64_t TranscriptStore::aligned_offset(const Entry& entry, std::uint64_t offset) const {
    if (offset >= entry.total_bytes) {
        return entry.total_bytes;
    }
    if (offset <= entry.earliest_offset) {
        return entry.earliest_offset;
    }
    return logical_offset(
        entry,
        floor_utf8_boundary(entry.path, physical_offset(entry, offset), 0U)
    );
}

bool TranscriptStore::persist(const Entry& entry) const {
    std::ostringstream out;
    out << "{\"id\":\"" << json_escape(entry.id) << "\""
        << ",\"path\":\"" << json_escape(entry.path) << "\""
        << ",\"total_bytes\":" << entry.total_bytes
        << ",\"earliest_offset\":" << entry.earliest_offset
        << (entry.seal ? ",\"seal\":" + remote_exec::wire::encode(*entry.seal).dump()
                       : std::string())
        << ",\"created_at_ms\":" << entry.created_at_ms
        << ",\"last_touched_ms\":" << entry.last_touched_ms << ",\"gaps\":[";
    for (std::size_t i = 0U; i < entry.gaps.size(); ++i) {
        if (i > 0U) {
            out << ",";
        }
        out << "{\"from_offset\":" << entry.gaps[i].from_offset
            << ",\"to_offset\":" << entry.gaps[i].to_offset << ",\"reason\":\""
            << json_escape(entry.gaps[i].reason) << "\"}";
    }
    out << "]}";
    const std::string text = out.str();
    const std::string path = metadata_path(config_, entry.id);
    const std::string temp = path + ".tmp";
    std::ofstream metadata(temp.c_str(), std::ios::binary | std::ios::trunc);
    if (!metadata) {
        return false;
    }
    metadata.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!metadata) {
        metadata.close();
        path_utils::remove_path(temp);
        return false;
    }
    metadata.close();
    if (!metadata) {
        path_utils::remove_path(temp);
        return false;
    }
    if (!path_utils::rename_path(temp, path)) {
        path_utils::remove_path(temp);
        return false;
    }
    return true;
}

bool TranscriptStore::open_session(
    const std::string& id,
    TranscriptOpenResult* result,
    std::string* error
) {
    BasicLockGuard lock(mutex_);
    return open_session_locked(id, result, error);
}

bool TranscriptStore::Locked::open_session(
    const std::string& id,
    TranscriptOpenResult* result,
    std::string* error
) {
    const bool ok = store_.open_session_locked(id, result, error, &rotations_);
    reconcile();
    return ok;
}

bool TranscriptStore::append(
    const std::string& id,
    std::uint64_t from_offset,
    const std::string& bytes,
    std::vector<TranscriptRotation>* rotations,
    std::string* error
) {
    BasicLockGuard lock(mutex_);
    return append_locked(id, from_offset, bytes, rotations, error);
}

bool TranscriptStore::Locked::append(
    const std::string& id,
    std::uint64_t from_offset,
    const std::string& bytes,
    std::vector<TranscriptRotation>* rotations,
    std::string* error
) {
    std::vector<TranscriptRotation> changed;
    const bool ok = store_.append_locked(id, from_offset, bytes, &changed, error);
    rotations_.insert(rotations_.end(), changed.begin(), changed.end());
    if (rotations)
        rotations->insert(rotations->end(), changed.begin(), changed.end());
    reconcile();
    return ok;
}

bool TranscriptStore::record_gap(
    const std::string& id,
    std::uint64_t from_offset,
    std::uint64_t to_offset,
    const std::string& reason,
    std::string* error
) {
    BasicLockGuard lock(mutex_);
    return record_gap_locked(id, from_offset, to_offset, reason, error);
}

bool TranscriptStore::Locked::record_gap(
    const std::string& id,
    std::uint64_t from_offset,
    std::uint64_t to_offset,
    const std::string& reason,
    std::string* error
) {
    return store_.record_gap_locked(id, from_offset, to_offset, reason, error);
}

bool TranscriptStore::read(
    const std::string& id,
    std::uint64_t from_offset,
    std::size_t max_bytes,
    std::string* bytes,
    std::uint64_t* from,
    std::uint64_t* total_bytes,
    std::uint64_t* earliest_offset,
    std::string* error,
    std::uint64_t* file_offset
) {
    BasicLockGuard lock(mutex_);
    return read_locked(
        id,
        from_offset,
        max_bytes,
        bytes,
        from,
        total_bytes,
        earliest_offset,
        error,
        file_offset
    );
}

bool TranscriptStore::Locked::read(
    const std::string& id,
    std::uint64_t from_offset,
    std::size_t max_bytes,
    std::string* bytes,
    std::uint64_t* from,
    std::uint64_t* total_bytes,
    std::uint64_t* earliest_offset,
    std::string* error,
    std::uint64_t* file_offset
) {
    return store_.read_locked(
        id,
        from_offset,
        max_bytes,
        bytes,
        from,
        total_bytes,
        earliest_offset,
        error,
        file_offset
    );
}

bool TranscriptStore::rotate_for_quota(
    const std::string& id,
    std::uint64_t max_free,
    std::uint64_t* freed_bytes,
    std::string* error
) {
    BasicLockGuard lock(mutex_);
    return rotate_for_quota_locked(id, max_free, freed_bytes, error);
}

bool TranscriptStore::Locked::rotate_for_quota(
    const std::string& id,
    std::uint64_t max_free,
    std::uint64_t* freed_bytes,
    std::string* error
) {
    std::uint64_t freed = 0U;
    const bool ok = store_.rotate_for_quota_locked(id, max_free, &freed, error);
    if (freed)
        rotations_.push_back(TranscriptRotation(id, freed));
    if (freed_bytes)
        *freed_bytes = freed;
    reconcile();
    return ok;
}

bool TranscriptStore::seal(
    const std::string& id,
    const remote_exec::wire::TranscriptSeal& value,
    std::string* error
) {
    BasicLockGuard lock(mutex_);
    return seal_locked(id, value, error);
}

bool TranscriptStore::Locked::seal(
    const std::string& id,
    const remote_exec::wire::TranscriptSeal& value,
    std::string* error
) {
    const bool ok = store_.seal_locked(id, value, error, &rotations_);
    reconcile();
    return ok;
}

bool TranscriptStore::offsets(
    const std::string& id,
    std::uint64_t* earliest_offset,
    std::uint64_t* total_bytes,
    std::string* error
) const {
    BasicLockGuard lock(mutex_);
    return offsets_locked(id, earliest_offset, total_bytes, error);
}

bool TranscriptStore::Locked::offsets(
    const std::string& id,
    std::uint64_t* earliest_offset,
    std::uint64_t* total_bytes,
    std::string* error
) const {
    return store_.offsets_locked(id, earliest_offset, total_bytes, error);
}

bool TranscriptStore::perform(
    const std::function<bool()>& active,
    const std::function<void(const std::vector<TranscriptRotation>&)>& on_rotations,
    const std::function<void(Locked&)>& operation
) {
    BasicLockGuard lock(mutex_);
    if (active && !active())
        return false;
    Locked view(*this, on_rotations);
    try {
        operation(view);
    } catch (...) {
        view.reconcile();
        throw;
    }
    view.reconcile();
    return true;
}

void TranscriptStore::Locked::reconcile() {
    if (on_rotations_ && !rotations_.empty())
        on_rotations_(rotations_);
    rotations_.clear();
}
