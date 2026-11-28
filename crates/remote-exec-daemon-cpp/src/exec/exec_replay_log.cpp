#include "exec/exec_replay_log.h"
#include "platform/platform_macro.h"
#include <mutex>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/exception_message.h"
#include "core/logging.h"
#include "core/stdio_retry.h"
#include "core/utf8_text.h"
#include "platform/path_utils.h"
#include "platform/platform.h"

namespace {

bool seek_file(FILE* file, std::uint64_t offset) {
    if (offset > MAX_FILE_OFFSET) {
        errno = EOVERFLOW;
        return false;
    }
#if defined(REMOTE_EXEC_CPP_PLATFORM_POSIX) && REMOTE_EXEC_CPP_HAVE_FSEEKO
    return fseeko(file, static_cast<FileOffset>(offset), SEEK_SET) == 0;
#else
    return std::fseek(file, static_cast<FileOffset>(offset), SEEK_SET) == 0;
#endif
}

ScopedFile create_replay_file(const std::string& path, std::uint64_t window_bytes) {
    ExecReplayLog::validate_window(window_bytes);
    ScopedFile file(path_utils::open_file_exclusive(path));
    if (!file.valid()) {
        const int error = errno;
        throw std::runtime_error(
            errno_error::operation_failed("create exec replay `" + path + "`", error)
        );
    }
    return file;
}

std::string replay_io_failure(const char* operation, const std::string& path, int error) {
    const auto context = std::string(operation) + " exec replay `" + path + "`";
    if (!error)
        return context + " failed without an errno value";
    return errno_error::operation_failed(context, error) + " (errno " + std::to_string(error) + ")";
}

} // namespace

ExecReplayLog::ExecReplayLog(const std::string& path, std::uint64_t window_bytes)
    : ExecReplayLog(path, window_bytes, create_replay_file(path, window_bytes)) {
}

void ExecReplayLog::validate_window(std::uint64_t window_bytes) {
    if (window_bytes == 0U || window_bytes > MAX_FILE_OFFSET - 3U)
        throw std::runtime_error("exec replay window is too large for this platform");
}

ExecReplayLog::ExecReplayLog(const std::string& path, std::uint64_t window_bytes, ScopedFile file)
    : mutex_(), output_path_(path), file_(std::move(file)), memory_mode_(false), memory_(),
      window_bytes_(window_bytes), capacity_(window_bytes + 3U), earliest_offset_(0U),
      total_bytes_(0U), terminal_(), retention_active_(false), retention_floor_(0U),
      discard_(false) {
    try {
        validate_window(window_bytes_);
    } catch (...) {
        // The allocator transferred exclusive ownership even on failure.
        if (file_.valid())
            remove_file();
        throw;
    }
    if (!file_.valid()) {
        // The opening caller captures its own error before transferring a
        // valid file. An invalid adopted FILE has no trustworthy last errno.
        throw std::runtime_error("exec replay allocator supplied no file `" + output_path_ + "`");
    }
}

ExecReplayLog::ExecReplayLog(std::uint64_t memory_window_bytes)
    : mutex_(), output_path_(), file_(), memory_mode_(true), memory_(),
      window_bytes_(memory_window_bytes), capacity_(memory_window_bytes + 3U), earliest_offset_(0U),
      total_bytes_(0U), terminal_(), retention_active_(false), retention_floor_(0U),
      discard_(false) {
    validate_window(memory_window_bytes);
}

ExecReplayLog::~ExecReplayLog() {
    // Failed setup and a dropped shutdown handoff have no registry entry to
    // retire. Normal retirement still retries deletion before releasing quota.
    try {
        std::string failure;
        if (!remove_file(&failure))
            REMOTE_EXEC_CPP_LOG(LOG_WARN, "exec_cleanup", failure);
    } catch (...) {
        REMOTE_EXEC_CPP_LOG(
            LOG_WARN,
            "exec_cleanup",
            "replay destruction: " + exception_message(std::current_exception())
        );
    }
}

void ExecReplayLog::close_file() {
    std::string().swap(file_append_);
    (void)file_.close();
}

bool ExecReplayLog::seek_to(std::uint64_t offset) {
    return file_.valid() && seek_file(file_.get(), offset);
}

bool ExecReplayLog::append(const std::string& text) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (terminal_ || discard_)
        return false;
    if (!memory_mode_ && !file_.valid())
        throw std::runtime_error("cannot append closed exec replay `" + output_path_ + "`");
    return memory_mode_ ? append_memory_locked(text) : append_file_locked(text);
}

bool ExecReplayLog::append(std::string&& text) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (terminal_ || discard_)
        return false;
    if (!memory_mode_ && !file_.valid())
        throw std::runtime_error("cannot append closed exec replay `" + output_path_ + "`");
    if (memory_mode_)
        return append_memory_locked(std::move(text));
    const auto offset = total_bytes_.load();
    const bool appended = append_file_locked(text);
    if (appended && !text.empty() && !subscribers_.empty() && expected_file_append_.load() == offset
        && earliest_offset_ <= offset) {
        file_append_offset_ = offset;
        file_append_.swap(text);
    }
    return appended;
}

void ExecReplayLog::expect_file_append(std::uint64_t offset) {
    if (!memory_mode_)
        expected_file_append_.store(offset);
}

bool ExecReplayLog::append_file_locked(const std::string& text) {
    if (text.empty()) {
        return true;
    }
    std::string().swap(file_append_);
    const auto before = total_bytes_.load();
    if (text.size() > std::numeric_limits<std::uint64_t>::max() - before)
        throw std::overflow_error("exec replay output offset overflow");
    // Replay has no externally visible file format or restart recovery. Keep
    // only the newest circular capacity, including three UTF-8 boundary bytes.
    const auto skipped =
        text.size() > capacity_ ? text.size() - static_cast<std::size_t>(capacity_) : 0U;
    auto position = before + skipped;
    auto remaining = text.size() - skipped;
    const char* bytes = text.data() + skipped;
    while (remaining > 0U) {
        const auto physical = position % capacity_;
        const auto count =
            static_cast<std::size_t>(std::min<std::uint64_t>(remaining, capacity_ - physical));
        if (!seek_to(physical)) {
            const int error = errno;
            const auto failure = replay_io_failure("fseek", output_path_, error) + " at offset "
                                 + std::to_string(position);
            close_file();
            throw std::runtime_error(failure);
        }
        // Seek once per contiguous ring segment: fseek can flush buffered output.
        // Smaller physical writes keep the same single append commit below.
        std::size_t offset = 0U;
        while (offset < count) {
            const auto wanted = stdio_retry::write_batch_size(count - offset);
            errno = 0;
            const auto written = std::fwrite(bytes + offset, 1U, wanted, file_.get());
            if (written != wanted) {
                const int error = errno;
                const auto failure = replay_io_failure("fwrite", output_path_, error)
                                     + " at offset " + std::to_string(position + offset)
                                     + " (wrote " + std::to_string(written) + "/"
                                     + std::to_string(wanted) + " bytes)";
                close_file(); // A failed circular write can invalidate retained bytes.
                throw std::runtime_error(failure);
            }
            offset += written;
        }
        position += count;
        bytes += count;
        remaining -= count;
    }
    if (std::fflush(file_.get()) != 0) {
        const int error = errno;
        const auto failure = replay_io_failure("fflush", output_path_, error);
        close_file();
        throw std::runtime_error(failure);
    }
    total_bytes_.store(before + static_cast<std::uint64_t>(text.size()));
    changed_locked();
    const std::uint64_t window_floor =
        total_bytes_.load() > window_bytes_ ? total_bytes_.load() - window_bytes_ : 0U;
    if (window_floor > earliest_offset_) {
        if (!trim_to_locked(window_floor)) {
            close_file();
            throw std::runtime_error("failed to trim exec replay window `" + output_path_ + "`");
        }
    }
    return true;
}

bool ExecReplayLog::append_memory_locked(std::string text) {
    if (text.empty())
        return true;
    const auto before = total_bytes_.load();
    if (text.size() > std::numeric_limits<std::uint64_t>::max() - before)
        throw std::overflow_error("exec replay output offset overflow");
    const auto skipped =
        text.size() > capacity_ ? text.size() - static_cast<std::size_t>(capacity_) : 0U;
    std::string retained;
    if (skipped)
        retained.assign(text.data() + skipped, text.size() - skipped);
    else
        retained = std::move(text);
    const auto start = before + skipped;
    auto owner = std::make_shared<const std::string>(std::move(retained));
    memory_.push_back(MemoryBlock{start, owner, 0U, owner->size()});
    total_bytes_.store(before + static_cast<std::uint64_t>(skipped + owner->size()));
    const auto previous_version = version_.load();
    const std::uint64_t window_floor =
        total_bytes_.load() > window_bytes_ ? total_bytes_.load() - window_bytes_ : 0U;
    if (window_floor > earliest_offset_ && !trim_to_locked(window_floor)) {
        memory_.clear();
        earliest_offset_ = total_bytes_.load();
        changed_locked();
        return false;
    }
    if (version_.load() == previous_version)
        changed_locked();
    return true;
}

bool ExecReplayLog::trim_to(std::uint64_t through_offset) {
    std::lock_guard<std::mutex> lock(mutex_);
#ifdef REMOTE_EXEC_CPP_TESTING
    if (fail_next_trim_for_testing_) {
        fail_next_trim_for_testing_ = false;
        return false;
    }
#endif
    if (retention_active_)
        through_offset = std::min(through_offset, retention_floor_);
    return trim_to_locked(through_offset);
}

#ifdef REMOTE_EXEC_CPP_TESTING
void ExecReplayLog::fail_next_trim_for_testing() {
    std::lock_guard<std::mutex> lock(mutex_);
    fail_next_trim_for_testing_ = true;
}
#endif

bool ExecReplayLog::trim_to_locked(std::uint64_t through_offset) {
    const std::uint64_t target = std::min(through_offset, total_bytes_.load());
    if (target <= earliest_offset_) {
        return true;
    }
    std::uint64_t aligned;
    if (!utf8_boundary_at_or_before(target, &aligned))
        return false;
    if (aligned <= earliest_offset_) {
        return true;
    }
    if (memory_mode_) {
        while (!memory_.empty()
               && memory_.front().start + static_cast<std::uint64_t>(memory_.front().length)
                      <= aligned) {
            memory_.pop_front();
        }
        if (!memory_.empty() && aligned > memory_.front().start) {
            const auto skipped = static_cast<std::size_t>(aligned - memory_.front().start);
            memory_.front().offset += skipped;
            memory_.front().length -= skipped;
            memory_.front().start = aligned;
        }
    }
    earliest_offset_ = aligned;
    if (aligned > file_append_offset_)
        std::string().swap(file_append_);
    changed_locked();
    return true;
}

bool ExecReplayLog::finish_capture() {
    std::lock_guard<std::mutex> lock(mutex_);
    // Publish the terminal only after observing the actual output write result.
    // There is no reader for an on-disk terminal shadow and no replay recovery.
    if (memory_mode_)
        return true;
    if (!file_.valid())
        throw std::runtime_error(
            "exec replay is closed before capture completion `" + output_path_ + "`"
        );
    if (std::fflush(file_.get()) != 0) {
        const int error = errno;
        throw std::runtime_error(replay_io_failure("fflush", output_path_, error));
    }
    return true;
}

void ExecReplayLog::publish_terminal(const remote_exec::wire::SourceTerminal& terminal) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (terminal_)
        throw std::logic_error("exec terminal is already committed");
    if (terminal.final_offset != total_bytes_.load())
        throw std::logic_error("exec terminal does not match captured output");
    terminal_ = std::make_shared<const remote_exec::wire::SourceTerminal>(terminal);
    terminal_published_.store(true);
    changed_locked();
}

struct ExecReplayLog::IoWork {
    IoWork(std::function<void()> value, std::function<void(std::exception_ptr)> done)
        : run(std::move(value)), completed(std::move(done)) {}
    std::function<void()> run;
    std::function<void(std::exception_ptr)> completed;
};

void ExecReplayLog::configure_io(EventLoop* owner, BlockingPool* pool) {
    io_owner_ = owner;
    io_pool_ = pool;
}
void ExecReplayLog::enqueue_io(
    std::function<void()> work,
    std::function<void(std::exception_ptr)> completed
) {
    const auto job = std::make_shared<IoWork>(std::move(work), std::move(completed));
    bool dispatch = false;
    {
        std::lock_guard<std::mutex> lock(io_mutex_);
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
    std::lock_guard<std::mutex> lock(io_mutex_);
    io_pool_ = nullptr;
    io_queue_.clear();
    io_active_.reset();
}
void ExecReplayLog::dispatch_io(const std::shared_ptr<IoWork>& job) {
    BlockingPool* pool;
    {
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (io_active_ != job || !io_pool_)
            return;
        pool = io_pool_;
    }
    const auto self = shared_from_this();
    if (!pool->post([self, job]() {
            std::exception_ptr failure;
            try {
                job->run();
            } catch (...) {
                failure = std::current_exception();
            }
            self->io_owner_->post([self, job, failure]() {
                std::shared_ptr<IoWork> next;
                {
                    std::lock_guard<std::mutex> lock(self->io_mutex_);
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
                job->completed(failure);
            });
        })) {
        pool->when_available([self, job]() {
            self->io_owner_->post([self, job]() { self->dispatch_io(job); });
        });
    }
}

void ExecReplayLog::set_retention_floor(std::uint64_t offset) {
    std::lock_guard<std::mutex> lock(mutex_);
    retention_active_ = true;
    retention_floor_ = std::min(std::max(offset, earliest_offset_), total_bytes_.load());
}

void ExecReplayLog::clear_retention_floor() {
    std::lock_guard<std::mutex> lock(mutex_);
    retention_active_ = false;
    retention_floor_ = total_bytes_.load();
}

std::uint64_t ExecReplayLog::earliest_offset() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return earliest_offset_;
}

std::uint64_t ExecReplayLog::total_bytes() const {
    return total_bytes_.load();
}

std::shared_ptr<const remote_exec::wire::SourceTerminal> ExecReplayLog::terminal() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return terminal_;
}

ExecReplayLog::Snapshot ExecReplayLog::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    Snapshot result;
    result.discarded = discard_;
    result.earliest_offset = earliest_offset_;
    result.total_bytes = total_bytes_.load();
    result.terminal = terminal_;
    return result;
}

ExecReplayLog::ReadResult ExecReplayLog::read(
    std::uint64_t from_offset,
    std::size_t max_bytes
) const {
    std::lock_guard<std::mutex> lock(mutex_);
    ReadResult result;
    const std::uint64_t from = std::max(from_offset, earliest_offset_);
    if (from >= total_bytes_.load() || max_bytes == 0U) {
        result.from_offset = std::min(from, total_bytes_.load());
        return result;
    }
    result.from_offset = from;
    const auto lookahead =
        max_bytes > std::numeric_limits<std::size_t>::max() - 3U ? max_bytes : max_bytes + 3U;
    const std::uint64_t available = std::min<std::uint64_t>(total_bytes_.load() - from, lookahead);
    if (!file_append_.empty()) {
        // A whole append ends at the current committed offset, so the usual
        // UTF-8 lookahead is only needed on the file-read fallback.
        if (from == file_append_offset_ && available == file_append_.size()
            && available <= max_bytes) {
            result.bytes.swap(file_append_);
            return result;
        }
        if (from + available > file_append_offset_)
            std::string().swap(file_append_);
    }
    result.bytes.resize(static_cast<std::size_t>(available));
    read_at(from, &result.bytes[0], result.bytes.size());
    auto end = std::min(max_bytes, result.bytes.size());
    while (end > 0U && end < result.bytes.size()
           && utf8_text::is_continuation_byte(static_cast<unsigned char>(result.bytes[end])))
        --end;
    if (end == 0U) {
        end = 1U;
        while (end < result.bytes.size()
               && utf8_text::is_continuation_byte(static_cast<unsigned char>(result.bytes[end])))
            ++end;
    }
    result.bytes.resize(end);
    return result;
}

bool ExecReplayLog::utf8_boundary_at_or_before(std::uint64_t target, std::uint64_t* aligned) {
    if (target >= total_bytes_.load()) {
        *aligned = total_bytes_.load();
        return true;
    }
    const std::uint64_t start =
        target > 3U ? std::max(target - 3U, earliest_offset_) : earliest_offset_;
    char buffer[4];
    const std::size_t received = static_cast<std::size_t>(target - start + 1U);
    read_at(start, buffer, received);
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
            *aligned = candidate;
            return true;
        }
    }
    *aligned = earliest_offset_;
    return true;
}

void ExecReplayLog::read_at(std::uint64_t offset, char* bytes, std::size_t size) const {
    if (memory_mode_) {
        auto block = std::find_if(memory_.begin(), memory_.end(), [&](const MemoryBlock& value) {
            return offset < value.start + static_cast<std::uint64_t>(value.length);
        });
        while (size > 0U) {
            if (block == memory_.end() || offset < block->start)
                throw std::logic_error(
                    "exec replay memory is missing captured bytes at offset "
                    + std::to_string(offset)
                );
            const auto skip = static_cast<std::size_t>(offset - block->start);
            const auto count = std::min(size, block->length - skip);
            std::memcpy(bytes, block->owner->data() + block->offset + skip, count);
            offset += count;
            bytes += count;
            size -= count;
            if (skip + count == block->length)
                ++block;
        }
        return;
    }
    while (size > 0U) {
        const auto physical = offset % capacity_;
        const auto count =
            static_cast<std::size_t>(std::min<std::uint64_t>(size, capacity_ - physical));
        if (!file_.valid())
            throw std::runtime_error("cannot read closed exec replay `" + output_path_ + "`");
        if (!seek_file(file_.get(), physical)) {
            const int error = errno;
            throw std::runtime_error(
                replay_io_failure("fseek", output_path_, error) + " at offset "
                + std::to_string(offset)
            );
        }
        errno = 0;
        const auto received = std::fread(bytes, 1U, count, file_.get());
        if (received != count) {
            const int error = errno;
            const auto cause = std::ferror(file_.get())
                                   ? replay_io_failure("fread", output_path_, error)
                                   : "unexpected EOF reading exec replay `" + output_path_ + "`";
            throw std::runtime_error(
                cause + " at offset " + std::to_string(offset) + " (read "
                + std::to_string(received) + "/" + std::to_string(count) + " bytes)"
            );
        }
        offset += count;
        bytes += count;
        size -= count;
    }
}

bool ExecReplayLog::remove_file(std::string* failure) {
    if (memory_mode_) {
        memory_.clear();
        earliest_offset_ = total_bytes_.load();
        changed_locked();
        return true;
    }
    bool removed = true;
    std::string message;
    std::string().swap(file_append_);
    if (file_.close() != 0) {
        const int error = errno;
        message = replay_io_failure("fclose", output_path_, error);
        removed = false;
    }
    // A previous attempt can already have removed a subset of these paths.
    // Missing is success; ordinary permission/type/nonempty failures retain
    // the service's cleanup ownership for a later bounded retry.
    if (!path_utils::remove_path(output_path_) && errno != ENOENT) {
        const int error = errno;
        if (!message.empty())
            message += "; ";
        message += replay_io_failure("remove", output_path_, error);
        removed = false;
    }
    if (failure)
        *failure = std::move(message);
    return removed;
}

void ExecReplayLog::mark_discard() {
    std::lock_guard<std::mutex> lock(mutex_);
    discard_ = true;
    std::string().swap(file_append_);
    changed_locked();
}

bool ExecReplayLog::discard_files(std::string* failure) {
    std::lock_guard<std::mutex> lock(mutex_);
    return remove_file(failure);
}

void ExecReplayLog::changed_locked() {
    ++version_;
    // Subscribers only post to their owner loop; no replay I/O/reentry here.
    for (const auto& subscriber : subscribers_)
        subscriber.second();
}
std::uint64_t ExecReplayLog::subscribe(const std::function<void()>& changed) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto id = next_subscription_++;
    subscribers_[id] = changed;
    return id;
}
void ExecReplayLog::unsubscribe(std::uint64_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    subscribers_.erase(id);
    if (subscribers_.empty()) {
        expected_file_append_.store(std::numeric_limits<std::uint64_t>::max());
        std::string().swap(file_append_);
    }
}
bool ExecReplayLog::has_subscribers() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !subscribers_.empty();
}
std::uint64_t ExecReplayLog::version() const {
    return version_.load();
}
