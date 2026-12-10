#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

#include "generated/contract.h"
#include "rpc/file_request_utils.h"

class PathAuthority;
struct DetectedTextEncoding;

const std::size_t PATCH_MAX_INPUT_BYTES = 4U * 1024U * 1024U;
const std::size_t PATCH_MAX_FILE_BYTES = 16U * 1024U * 1024U;

class PatchLimitError : public std::runtime_error {
public:
    explicit PatchLimitError(const std::string& message) : std::runtime_error(message) {}
};

struct PatchApplyResult {
    std::string output;
    std::vector<std::string> updated_paths;
    std::string environment_id;
};

class PatchApplyPartialError : public std::runtime_error {
public:
    PatchApplyPartialError(
        const std::string& message,
        const std::vector<std::string>& updated_paths,
        bool limit_exceeded = false
    )
        : std::runtime_error(message), updated_paths_(updated_paths),
          limit_exceeded_(limit_exceeded) {}

    const std::vector<std::string>& updated_paths() const { return updated_paths_; }
    bool limit_exceeded() const { return limit_exceeded_; }

private:
    std::vector<std::string> updated_paths_;
    bool limit_exceeded_;
};

class PatchDiagnostic : public PatchApplyPartialError {
public:
    PatchDiagnostic(
        remote_exec::contract::PatchFailureReason reason,
        const char* message,
        const std::string& action_path = {}
    )
        : PatchApplyPartialError(message, {}), reason(reason), path(action_path), hunk(0U) {}

    PatchDiagnostic(
        const PatchDiagnostic& failure,
        const std::string& path,
        const std::vector<std::string>& updated_paths
    )
        : PatchApplyPartialError(failure.what(), updated_paths), reason(failure.reason), path(path),
          hunk(failure.hunk) {}

    remote_exec::contract::PatchFailureReason reason;
    std::string path;
    std::size_t hunk;
};

// Options that change how patch targets are read and written.
struct PatchApplyOptions {
    PatchApplyOptions() : allow_encoding_autodetect(false) {}

    // Decode an existing target with its detected encoding and write the
    // result back in that encoding. Requires a build with the text encoding
    // feature; without it this flag has no effect.
    bool allow_encoding_autodetect;
    const DetectedTextEncoding* encoding = nullptr;
};

PatchApplyResult apply_patch(
    const std::string& root,
    const std::string& patch_text,
    const PathAuthority* authority = nullptr,
    const std::string& windows_posix_root = std::string()
);

PatchApplyResult apply_patch_with_options(
    const std::string& root,
    const std::string& patch_text,
    const PathAuthority* authority,
    const std::string& windows_posix_root,
    const PatchApplyOptions& options
);

// The caller owns this immutable request span throughout synchronous execution.
PatchApplyResult apply_patch_view_with_options(
    const std::string& root,
    TextView patch_text,
    const PathAuthority* authority,
    const std::string& windows_posix_root,
    const PatchApplyOptions& options
);

#ifdef REMOTE_EXEC_CPP_TESTING
namespace patch_testing {
struct MatchStats {
    std::size_t rows = 0U;
    std::size_t comparisons = 0U;
    std::size_t hashed_rows = 0U;
};
void reset_match_stats(bool force_hash_collision = false);
MatchStats get_match_stats();
} // namespace patch_testing
#endif
