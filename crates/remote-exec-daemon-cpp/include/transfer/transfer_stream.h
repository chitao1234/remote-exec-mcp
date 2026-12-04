#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "core/owned_bytes.h"
#include "generated/wire_types.h"
#include "runtime/route_context.h"
#include "transfer/transfer_types.h"

namespace transfer_glob {
class Matcher;
}

namespace transfer_stream {

#ifdef REMOTE_EXEC_CPP_TESTING
// Observes real backend destruction, after file close, for thread ownership tests.
void set_lifecycle_observer_for_testing(const std::function<void(bool)>& observer);
#endif

struct ExportDirectoryFrame;
struct DestinationNames;

// Shared with queued/running workers, independently of the stream's map entry.
struct StopSignal {
    explicit StopSignal(const std::function<bool()>& invalidated = {})
        : requested(false), invalid(invalidated) {}
    void cancel() { requested.store(true); }
    bool stopped() const { return requested.load() || (invalid && invalid()); }
    std::atomic<bool> requested;
    const std::function<bool()> invalid;
};

struct ExportRoot {
    ExportRoot() : path(), name(), kind(remote_exec::wire::RootKind::File) {}

    std::string path;
    std::string name;
    remote_exec::wire::RootKind kind;
};

struct PreparedExport {
    PreparedExport()
        : source_endpoint_id(), roots(), prepared(), symlink_mode(TransferSymlinkMode::Preserve),
          exclude(), authorizer(), limits(), stop(), filename_encoding("UTF-8") {}

    std::string source_endpoint_id;
    std::vector<remote_exec::wire::Root> roots;
    std::vector<ExportRoot> prepared;
    TransferSymlinkMode symlink_mode;
    std::vector<std::string> exclude;
    TransferPathAuthorizer authorizer;
    TransferLimitConfig limits;
    std::shared_ptr<StopSignal> stop;
    std::string filename_encoding;
};

struct PreparedImport {
    PreparedImport()
        : accept(), roots(), root_paths(), overwrite(TransferOverwrite::Merge),
          create_parent(false), destination_existed(false), limits(), authorizer(), stop(),
          filename_encoding("UTF-8") {}

    remote_exec::wire::TransferAccept accept;
    std::vector<remote_exec::wire::Root> roots;
    std::vector<std::string> root_paths;
    TransferOverwrite overwrite;
    bool create_parent;
    bool destination_existed;
    TransferLimitConfig limits;
    TransferPathAuthorizer authorizer;
    std::shared_ptr<StopSignal> stop;
    std::string filename_encoding;
};

PreparedExport prepare_export(
    const DaemonConfig& config,
    const PathResolutionContext& paths,
    const std::string& source_endpoint_id,
    const remote_exec::wire::ExportOpen& open,
    const std::shared_ptr<StopSignal>& stop = std::shared_ptr<StopSignal>()
);

struct ExportStep {
    enum Kind : std::uint8_t {
        RootStart,
        EntryStart,
        Data,
        EntryEnd,
        Complete,
    };

    ExportStep() : kind(Complete), root_start(), entry_start(), data(), complete() {}

    Kind kind;
    remote_exec::wire::RootStart root_start;
    remote_exec::wire::EntryStart entry_start;
    std::vector<std::uint8_t> data;
    remote_exec::wire::TransferComplete complete;
};

class ExportStream {
public:
    ExportStream(
        const PreparedExport& export_request,
        const std::vector<std::string>& root_plan,
        std::vector<TransferWarning> warnings
    );
    ~ExportStream();

    // Produce the next frame. Returns false when the transfer is complete.
    bool next(ExportStep* step, std::string* error);

    ExportStream(const ExportStream&) = delete;
    ExportStream& operator=(const ExportStream&) = delete;

private:
    enum class EntryPhase : std::uint8_t { None, DirectoryEnd, File, Symlink };
    bool begin_next_root(ExportStep* step);
    bool next_entry(ExportStep* step);
    void start_entry(const std::string& relative);

    std::string error_;
    PreparedExport export_request_;
    std::vector<std::string> root_plan_;
    std::vector<TransferWarning> warnings_;
    std::unique_ptr<transfer_glob::Matcher> matcher_;
    std::vector<std::shared_ptr<ExportDirectoryFrame>> dir_stack_;
    std::set<std::pair<unsigned long long, unsigned long long>> ancestor_inodes_;
    std::size_t root_index_;
    bool root_started_;
    bool root_entry_emitted_;
    EntryPhase entry_phase_;
    std::string entry_path_;
    FILE* file_;
    std::uint64_t entry_size_hint_;
    std::uint64_t entry_bytes_;
    std::uint64_t bytes_;
    std::uint64_t entries_;
    std::uint64_t max_bytes_;
    std::uint64_t max_entry_bytes_;
    std::uint64_t pending_entries_;
    bool complete_;
};

PreparedImport prepare_import(
    const DaemonConfig& config,
    const PathResolutionContext& paths,
    const remote_exec::wire::ImportOpen& open,
    const std::shared_ptr<StopSignal>& stop = std::shared_ptr<StopSignal>(),
    const std::string& endpoint_id = std::string()
);

class ImportWriter {
public:
    explicit ImportWriter(const PreparedImport& plan);
    ~ImportWriter();

    void begin_root(std::uint32_t root_index, const std::string& name);
    void begin_entry(const remote_exec::wire::EntryStart& entry);
    void validate_data_length(std::uint64_t length) const;
    void data(const std::vector<std::uint8_t>& bytes);
    void data(const OwnedBytes& bytes);
    void data(ByteView bytes);
    void end_entry();
    remote_exec::wire::TransferComplete finish();
    remote_exec::wire::TransferComplete abort();

    ImportWriter(const ImportWriter&) = delete;
    ImportWriter& operator=(const ImportWriter&) = delete;

private:
    enum class EntryPhase : std::uint8_t { None, Directory, File, Symlink };
    struct PendingDirectory {
        std::string path;
        remote_exec::wire::Optional<std::uint32_t> mode;
        std::size_t depth;
    };
    void close_current(bool checked = false);
    void check_active() const;
    void commit_current_root();
    void finalize_directories(std::size_t root_index, bool best_effort = false);
    void ensure_parent(const std::string& path);
    void remove_existing(const std::string& path);
    void remove_unwritten(const std::string& root, const std::set<std::string>& written);
    std::string entry_key(std::size_t root_index, const std::string& relative);
    remote_exec::wire::TransferComplete summary(remote_exec::wire::DestinationState state) const;

    PreparedImport plan_;
    std::vector<bool> roots_started_;
    std::vector<std::set<std::string>> written_;
    std::size_t current_root_;
    bool has_current_root_;
    EntryPhase entry_phase_;
    FILE* current_file_;
    std::string current_path_;
    std::string current_rel_;
    std::uint64_t current_written_;
    bool current_has_mode_;
    std::uint32_t current_mode_;
    std::uint64_t entries_;
    std::uint64_t accepted_entries_;
    std::uint64_t files_;
    std::uint64_t directories_;
    std::uint64_t bytes_;
    std::vector<std::string> committed_roots_;
    bool modified_;
    bool finished_;
    remote_exec::wire::DestinationState terminal_state_;
    std::unique_ptr<DestinationNames> names_;
    std::vector<std::vector<PendingDirectory>> pending_directories_;
    std::vector<remote_exec::wire::TransferWarning> warnings_;
};

} // namespace transfer_stream
