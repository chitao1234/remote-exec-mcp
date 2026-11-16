#include "exec/exec_replay_log.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <vector>

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/json_value.h"
#include "core/logging.h"
#include "core/utf8_text.h"
#include "generated/wire_codecs.h"
#include "platform/path_utils.h"

namespace {

const std::size_t MAX_RETAINED_GAPS = 64U;
const std::size_t COPY_BUFFER_BYTES = 64U * 1024U;

bool seek_file(FILE* file, std::uint64_t offset) {
    if (offset > static_cast<std::uint64_t>(std::numeric_limits<long>::max())) {
        return false;
    }
    return std::fseek(file, static_cast<long>(offset), SEEK_SET) == 0;
}

} // namespace

ExecReplayLog::ExecReplayLog(const std::string& session_dir, std::uint64_t window_bytes)
    : mutex_(), session_dir_(session_dir),
      output_path_(path_utils::join_path(session_dir, "output.log")),
      exit_path_(path_utils::join_path(session_dir, "exit.json")), file_(),
      window_bytes_(window_bytes), earliest_offset_(0U), total_bytes_(0U), terminal_(), gaps_(),
      retention_active_(false), retention_floor_(0U), discard_(false) {
    path_utils::create_parent_directories(output_path_);
    if (!open_file()) {
        throw std::runtime_error("failed to open exec replay log `" + output_path_ + "`");
    }
    path_utils::PathMetadata metadata;
    if (path_utils::path_metadata(output_path_, &metadata) && metadata.exists) {
        total_bytes_.store(metadata.size);
    }
    path_utils::set_path_mode(session_dir_, 0700U);
}

ExecReplayLog::~ExecReplayLog() {
    close_file();
    if (discard_) {
        remove_session_dir();
    }
}

bool ExecReplayLog::open_file() {
    file_.reset(path_utils::open_file(output_path_, "a+b"));
    return file_.valid();
}

void ExecReplayLog::close_file() {
    (void)file_.close();
}

bool ExecReplayLog::seek_to(std::uint64_t offset) {
    return file_.valid() && seek_file(file_.get(), offset);
}

bool ExecReplayLog::append(const std::string& text) {
    if (text.empty()) {
        return true;
    }
    BasicLockGuard lock(mutex_);
    if (!file_.valid() || terminal() || discard_) {
        return false;
    }
    const std::size_t written = std::fwrite(text.data(), 1U, text.size(), file_.get());
    if (written != text.size()) {
        log_message(LOG_WARN, "exec_replay", "failed to append exec replay output");
        return false;
    }
    if (std::fflush(file_.get()) != 0) {
        log_message(LOG_WARN, "exec_replay", "failed to flush exec replay output");
        return false;
    }
    total_bytes_.fetch_add(static_cast<std::uint64_t>(written));
    changed_locked();
    const std::uint64_t window_floor =
        total_bytes_.load() > window_bytes_ ? total_bytes_.load() - window_bytes_ : 0U;
    if (window_floor > earliest_offset_) {
        if (!trim_to_locked(window_floor, true)) {
            log_message(LOG_WARN, "exec_replay", "failed to trim the exec replay window");
            return false;
        }
    }
    return true;
}

bool ExecReplayLog::trim_to(std::uint64_t through_offset, bool record_gap) {
    BasicLockGuard lock(mutex_);
    return trim_to_locked(through_offset, record_gap);
}

bool ExecReplayLog::trim_to_locked(std::uint64_t through_offset, bool record_overflow) {
    std::uint64_t target = std::min(through_offset, total_bytes_.load());
    if (!record_overflow && retention_active_) {
        target = std::min(target, retention_floor_);
    }
    if (target <= earliest_offset_) {
        return true;
    }
    const std::uint64_t aligned = utf8_boundary_at_or_before(target);
    if (aligned <= earliest_offset_) {
        return true;
    }
    const std::uint64_t old_earliest = earliest_offset_;
    if (!rewrite_suffix(aligned)) {
        return false;
    }
    if (record_overflow) {
        record_gap(old_earliest, aligned);
    }
    earliest_offset_ = aligned;
    changed_locked();
    return true;
}

bool ExecReplayLog::write_terminal(const remote_exec::wire::SourceTerminal& terminal) {
    BasicLockGuard lock(mutex_);
    const std::string body = remote_exec::wire::encode(terminal).dump();
    ScopedFile out(path_utils::open_file(exit_path_, "wb"));
    if (!out.valid())
        return false;
    if (std::fwrite(body.data(), 1U, body.size(), out.get()) != body.size())
        return false;
    return out.close() == 0;
}

void ExecReplayLog::publish_terminal(const remote_exec::wire::SourceTerminal& terminal) {
    BasicLockGuard lock(terminal_mutex_);
    if (terminal_)
        throw std::logic_error("exec terminal is already committed");
    if (terminal.final_offset != total_bytes_.load())
        throw std::logic_error("exec terminal does not match captured output");
    terminal_ = std::make_shared<const remote_exec::wire::SourceTerminal>(terminal);
    changed_locked();
}

struct ExecReplayLog::IoWork {
    explicit IoWork(const std::function<void()>& value) : run(value) {}
    std::function<void()> run;
};

void ExecReplayLog::configure_io(EventLoop* owner, BlockingPool* pool) {
    io_owner_ = owner;
    io_pool_ = pool;
}
void ExecReplayLog::enqueue_io(const std::function<void()>& work) {
    const auto job = std::make_shared<IoWork>(work);
    bool dispatch = false;
    {
        BasicLockGuard lock(io_mutex_);
        if (!io_pool_)
            return; // Runtime shutdown owns cancellation, not a recoverable source failure.
        if (!io_active_) {
            io_active_ = job;
            dispatch = true;
        } else
            io_queue_.push_back(job);
    }
    if (dispatch)
        dispatch_io(job);
}
void ExecReplayLog::stop_io() {
    BasicLockGuard lock(io_mutex_);
    io_pool_ = nullptr;
    io_queue_.clear();
    io_active_.reset();
}
void ExecReplayLog::dispatch_io(const std::shared_ptr<IoWork>& job) {
    BlockingPool* pool;
    {
        BasicLockGuard lock(io_mutex_);
        if (io_active_ != job || !io_pool_)
            return;
        pool = io_pool_;
    }
    const auto self = shared_from_this();
    if (!pool->post([self, job]() {
            // A job must return its own typed result to its owner on every path.
            try {
                job->run();
            } catch (const std::exception& error) {
                log_message(
                    LOG_ERROR,
                    "exec_replay",
                    std::string("I/O owner failed: ") + error.what()
                );
            } catch (...) {
                log_message(LOG_ERROR, "exec_replay", "I/O owner failed with unknown exception");
            }
            self->io_owner_->post([self, job]() {
                std::shared_ptr<IoWork> next;
                {
                    BasicLockGuard lock(self->io_mutex_);
                    if (self->io_active_ != job)
                        return;
                    self->io_active_.reset();
                    if (!self->io_queue_.empty()) {
                        next = self->io_queue_.front();
                        self->io_queue_.pop_front();
                        self->io_active_ = next;
                    }
                }
                if (next)
                    self->dispatch_io(next);
            });
        })) {
        pool->when_available([self, job]() {
            self->io_owner_->post([self, job]() { self->dispatch_io(job); });
        });
    }
}

void ExecReplayLog::set_retention_floor(std::uint64_t offset) {
    BasicLockGuard lock(mutex_);
    retention_active_ = true;
    retention_floor_ = std::min(std::max(offset, earliest_offset_), total_bytes_.load());
}

void ExecReplayLog::clear_retention_floor() {
    BasicLockGuard lock(mutex_);
    retention_active_ = false;
    retention_floor_ = total_bytes_.load();
}

std::uint64_t ExecReplayLog::earliest_offset() const {
    BasicLockGuard lock(mutex_);
    return earliest_offset_;
}

std::uint64_t ExecReplayLog::total_bytes() const {
    return total_bytes_.load();
}

std::shared_ptr<const remote_exec::wire::SourceTerminal> ExecReplayLog::terminal() const {
    BasicLockGuard lock(terminal_mutex_);
    return terminal_;
}

ExecReplayLog::Snapshot ExecReplayLog::snapshot() const {
    BasicLockGuard lock(mutex_);
    Snapshot result;
    result.discarded = discard_;
    result.earliest_offset = earliest_offset_;
    result.total_bytes = total_bytes_.load();
    result.terminal = terminal();
    result.gaps = gaps_;
    return result;
}

ExecReplayLog::ReadResult ExecReplayLog::read(
    std::uint64_t from_offset,
    std::size_t max_bytes
) const {
    BasicLockGuard lock(mutex_);
    ReadResult result;
    const std::uint64_t from = std::max(from_offset, earliest_offset_);
    if (from >= total_bytes_.load() || max_bytes == 0U) {
        result.from_offset = std::min(from, total_bytes_.load());
        return result;
    }
    result.from_offset = from;
    if (!file_.valid() || !seek_file(file_.get(), from - earliest_offset_)) {
        return result;
    }
    const std::uint64_t available = std::min<std::uint64_t>(total_bytes_.load() - from, max_bytes);
    result.bytes.resize(static_cast<std::size_t>(available));
    const std::size_t received = std::fread(&result.bytes[0], 1U, result.bytes.size(), file_.get());
    result.bytes.resize(received);
    return result;
}

std::uint64_t ExecReplayLog::utf8_boundary_at_or_before(std::uint64_t target) {
    if (target >= total_bytes_.load()) {
        return total_bytes_.load();
    }
    const std::uint64_t start =
        target > 3U ? std::max(target - 3U, earliest_offset_) : earliest_offset_;
    if (!seek_to(start - earliest_offset_)) {
        return earliest_offset_;
    }
    char buffer[4];
    const std::size_t wanted = static_cast<std::size_t>(target - start + 1U);
    const std::size_t received = std::fread(buffer, 1U, wanted, file_.get());
    if (received == 0U) {
        return earliest_offset_;
    }
    for (std::size_t back = 0U; back < received; ++back) {
        const std::uint64_t candidate = target - static_cast<std::uint64_t>(back);
        if (candidate <= earliest_offset_) {
            break;
        }
        const std::size_t index = static_cast<std::size_t>(candidate - start);
        if (index >= received) {
            continue;
        }
        if (!utf8_text::is_continuation_byte(static_cast<unsigned char>(buffer[index]))) {
            return candidate;
        }
    }
    return earliest_offset_;
}

bool ExecReplayLog::rewrite_suffix(std::uint64_t aligned) {
    if (!file_.valid() || !seek_to(aligned - earliest_offset_)) {
        return false;
    }
    if (std::fflush(file_.get()) != 0) {
        return false;
    }
    const std::string temp_path = output_path_ + ".tmp";
    ScopedFile temp(path_utils::open_file(temp_path, "wb"));
    if (!temp.valid()) {
        return false;
    }
    std::uint64_t remaining = total_bytes_.load() - aligned;
    std::vector<char> buffer(COPY_BUFFER_BYTES);
    while (remaining > 0U) {
        const std::size_t chunk =
            static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
        const std::size_t received = std::fread(&buffer[0], 1U, chunk, file_.get());
        if (received != chunk) {
            temp.reset();
            (void)path_utils::remove_path(temp_path);
            return false;
        }
        if (std::fwrite(&buffer[0], 1U, received, temp.get()) != received) {
            temp.reset();
            (void)path_utils::remove_path(temp_path);
            return false;
        }
        remaining -= static_cast<std::uint64_t>(received);
    }
    if (std::fflush(temp.get()) != 0 || temp.close() != 0) {
        (void)path_utils::remove_path(temp_path);
        return false;
    }
    close_file();
    if (!path_utils::rename_path(temp_path, output_path_)) {
        (void)path_utils::remove_path(temp_path);
        (void)open_file();
        return false;
    }
    if (!open_file()) {
        return false;
    }
    return true;
}

void ExecReplayLog::record_gap(std::uint64_t from_offset, std::uint64_t to_offset) {
    if (from_offset >= to_offset) {
        return;
    }
    if (!gaps_.empty() && gaps_.back().to_offset == from_offset) {
        gaps_.back().to_offset = to_offset;
    } else {
        gaps_.push_back(ExecReplayGap(from_offset, to_offset));
    }
    if (gaps_.size() > MAX_RETAINED_GAPS) {
        gaps_.erase(
            gaps_.begin(),
            gaps_.begin() + static_cast<std::ptrdiff_t>(gaps_.size() - MAX_RETAINED_GAPS)
        );
    }
}

bool ExecReplayLog::remove_session_dir() {
    bool removed = file_.close() == 0;
    // A previous attempt can already have removed a subset of these paths.
    // Missing is success; ordinary permission/type/nonempty failures retain
    // the service's cleanup ownership for a later bounded retry.
    if (!path_utils::remove_path(output_path_) && errno != ENOENT)
        removed = false;
    if (!path_utils::remove_path(exit_path_) && errno != ENOENT)
        removed = false;
    if (!path_utils::remove_directory(session_dir_) && errno != ENOENT)
        removed = false;
    return removed;
}

void ExecReplayLog::mark_discard() {
    discard_ = true;
    changed_locked();
}

bool ExecReplayLog::discard_files() {
    BasicLockGuard lock(mutex_);
    return remove_session_dir();
}

void ExecReplayLog::changed_locked() {
    ++version_;
    // Subscribers only post to their owner loop; no replay I/O/reentry here.
    BasicLockGuard lock(subscribers_mutex_);
    for (const auto& subscriber : subscribers_)
        subscriber.second();
}
std::uint64_t ExecReplayLog::subscribe(const std::function<void()>& changed) {
    BasicLockGuard lock(subscribers_mutex_);
    const auto id = next_subscription_++;
    subscribers_[id] = changed;
    return id;
}
void ExecReplayLog::unsubscribe(std::uint64_t id) {
    BasicLockGuard lock(subscribers_mutex_);
    subscribers_.erase(id);
}
bool ExecReplayLog::has_subscribers() const {
    BasicLockGuard lock(subscribers_mutex_);
    return !subscribers_.empty();
}
std::uint64_t ExecReplayLog::version() const {
    return version_.load();
}
