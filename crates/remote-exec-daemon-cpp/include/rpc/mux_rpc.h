#pragma once

#include <string>

#include "core/config.h"
#include "core/json_value.h"
#include "generated/contract.h"
#include "generated/wire_types.h"
#include "runtime/app_state.h"
#include "runtime/route_context.h"

// Typed dispatcher for mux request streams. Payloads are generated from the
// shared wire contract; no HTTP request/response objects and no hand-written
// JSON field tables are involved.
class MuxRpc {
public:
    struct Result {
        Result()
            : ok(false), body(), error_kind(remote_exec::contract::ErrorKind::Internal), code(),
              message(), retryable(false) {}

        bool ok;
        Json body;
        remote_exec::contract::ErrorKind error_kind;
        std::string code;
        std::string message;
        bool retryable;
    };

    MuxRpc(const DaemonConfig& config, const AppMetadata& metadata, const AppSandboxState& sandbox);

    Result dispatch(remote_exec::contract::MessageKind request_kind, const Json& body) const;
    remote_exec::wire::TargetInfoResponse target_info(bool supports_transcript_sink) const;

    const PathResolutionContext& paths() const { return paths_; }

    MuxRpc(const MuxRpc&) = delete;
    MuxRpc& operator=(const MuxRpc&) = delete;

private:
    Result file_read(const remote_exec::wire::FileReadRequest& request) const;
    Result file_write(const remote_exec::wire::FileWriteRequest& request) const;
    Result file_edit(const remote_exec::wire::FileEditRequest& request) const;
    Result image_read(const remote_exec::wire::ImageReadRequest& request) const;
    Result patch_apply(const remote_exec::wire::PatchApplyRequest& request) const;

    std::string target_;
    std::string daemon_id_;
    std::string daemon_instance_id_;
    std::string hostname_;
    const DaemonCapabilities& capabilities_;
    bool allow_apply_patch_;
    YieldTimeConfig yield_time_;
    std::string windows_posix_root_;
    PathResolutionContext paths_;
    TextDecodeSettings text_decode_;
    PatchApplyOptions patch_options_;
};
