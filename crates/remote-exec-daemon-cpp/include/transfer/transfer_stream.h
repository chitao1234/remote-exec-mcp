#pragma once

#include <cstdint>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "generated/wire_types.h"
#include "runtime/route_context.h"
#include "transfer/transfer_types.h"

namespace transfer_stream {

struct ExportRoot {
    ExportRoot() : path(), name(), kind(remote_exec::wire::RootKind::File) {}

    std::string path;
    std::string name;
    remote_exec::wire::RootKind kind;
};

struct PreparedExport {
    PreparedExport()
        : source_endpoint_id(), roots(), prepared(), symlink_mode(TransferSymlinkMode::Preserve),
          exclude(), authorizer(), limits() {}

    std::string source_endpoint_id;
    std::vector<remote_exec::wire::Root> roots;
    std::vector<ExportRoot> prepared;
    TransferSymlinkMode symlink_mode;
    std::vector<std::string> exclude;
    TransferPathAuthorizer authorizer;
    TransferLimitConfig limits;
};

struct PlannedEntry {
    PlannedEntry()
        : path(), rel_path(), kind(remote_exec::wire::EntryKind::File), size(0), has_mode(false),
          mode(0), symlink_target(), has_symlink_target(false) {}

    std::string path;
    std::string rel_path;
    remote_exec::wire::EntryKind kind;
    std::uint64_t size;
    bool has_mode;
    std::uint32_t mode;
    std::string symlink_target;
    bool has_symlink_target;
};

struct PreparedImport {
    PreparedImport()
        : accept(), roots(), root_paths(), overwrite(TransferOverwrite::Merge),
          create_parent(false), destination_existed(false), limits(), authorizer() {}

    remote_exec::wire::TransferAccept accept;
    std::vector<remote_exec::wire::Root> roots;
    std::vector<std::string> root_paths;
    TransferOverwrite overwrite;
    bool create_parent;
    bool destination_existed;
    TransferLimitConfig limits;
    TransferPathAuthorizer authorizer;
};

PreparedExport prepare_export(
    const DaemonConfig& config,
    const PathResolutionContext& paths,
    const std::string& source_endpoint_id,
    const remote_exec::wire::ExportOpen& open
);

std::vector<std::vector<PlannedEntry>> plan_export(
    const PreparedExport& export_request,
    const std::vector<std::string>& root_plan,
    std::vector<TransferWarning>* warnings
);

struct ExportStep {
    enum Kind {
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
    bool begin_next_root(ExportStep* step);
    bool next_entry(ExportStep* step, std::string* error);

    std::string error_;
    std::vector<std::string> root_plan_;
    std::vector<std::vector<PlannedEntry>> roots_;
    std::vector<TransferWarning> warnings_;
    std::size_t root_index_;
    std::size_t entry_index_;
    bool root_started_;
    bool entry_open_;
    bool entry_is_file_;
    FILE* file_;
    std::uint64_t entry_remaining_;
    std::uint64_t bytes_;
    std::uint64_t entries_;
    std::uint64_t max_bytes_;
    std::uint64_t max_entry_bytes_;
    bool complete_;
};

PreparedImport prepare_import(
    const DaemonConfig& config,
    const PathResolutionContext& paths,
    const remote_exec::wire::ImportOpen& open
);

class ImportWriter {
public:
    explicit ImportWriter(const PreparedImport& plan);
    ~ImportWriter();

    void begin_root(std::uint32_t root_index, const std::string& name);
    void begin_entry(const remote_exec::wire::EntryStart& entry);
    void data(const std::vector<std::uint8_t>& bytes);
    void end_entry();
    remote_exec::wire::TransferComplete finish();
    remote_exec::wire::TransferComplete abort();

    ImportWriter(const ImportWriter&) = delete;
    ImportWriter& operator=(const ImportWriter&) = delete;

private:
    void close_current();
    void commit_current_root();
    void ensure_parent(const std::string& path);
    void remove_existing(const std::string& path);
    void remove_unwritten(const std::string& root, const std::set<std::string>& written);

    PreparedImport plan_;
    std::vector<bool> roots_started_;
    std::vector<std::set<std::string>> written_;
    std::size_t current_root_;
    bool has_current_root_;
    bool entry_open_;
    bool current_is_file_;
    FILE* current_file_;
    std::string current_path_;
    std::string current_rel_;
    std::uint64_t current_size_;
    std::uint64_t current_written_;
    bool current_has_mode_;
    std::uint32_t current_mode_;
    std::uint64_t entries_;
    std::uint64_t files_;
    std::uint64_t directories_;
    std::uint64_t bytes_;
    std::vector<std::string> committed_roots_;
};

} // namespace transfer_stream
