#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/config.h"
#include "generated/contract.h"
#include "generated/wire_types.h"
#include "mux/mux_session_io.h"
#include "runtime/app_state.h"
#include "runtime/route_context.h"

// Typed dispatcher for mux request streams. Payloads are generated from the
// shared wire contract and decoded directly from the frame buffer.
class MuxRpc {
public:
    class Result {
    public:
        template <remote_exec::contract::RpcOperation Operation>
        static Result success(
            const typename remote_exec::contract::RpcTraits<Operation>::Response& value,
            std::uint16_t minor
        ) {
            return Result(
                mux_session_detail::encode_message<
                    remote_exec::contract::RpcTraits<Operation>::kResponseKind>(value, minor)
            );
        }

        static Result failure(const remote_exec::wire::Error& error, std::uint16_t minor) {
            return Result(
                mux_session_detail::encode_message<remote_exec::contract::MessageKind::Error>(
                    error,
                    minor
                )
            );
        }

        template <remote_exec::contract::RpcOperation Operation>
        static Result success_owned(
            typename remote_exec::contract::RpcTraits<Operation>::Response&& value,
            std::uint16_t minor
        ) {
            return Result(
                mux_session_detail::EncodedMessage::owned<
                    remote_exec::contract::RpcTraits<Operation>::kResponseKind>(
                    std::move(value),
                    minor
                )
            );
        }

        const mux_session_detail::EncodedMessage& message() const { return message_; }
        mux_session_detail::EncodedMessage take_message() { return std::move(message_); }

    private:
        explicit Result(mux_session_detail::EncodedMessage message)
            : message_(std::move(message)) {}

        mux_session_detail::EncodedMessage message_;
    };

    MuxRpc(const DaemonConfig& config, const AppMetadata& metadata, const AppSandboxState& sandbox);

    Result dispatch(
        remote_exec::contract::MessageKind request_kind,
        const OwnedBytes& body,
        std::uint16_t minor
    ) const;
#ifdef REMOTE_EXEC_CPP_TESTING
    Result dispatch(
        remote_exec::contract::MessageKind kind,
        const std::vector<std::uint8_t>& bytes,
        std::uint16_t minor
    ) const {
        return dispatch(kind, OwnedBytes(std::vector<std::uint8_t>(bytes)), minor);
    }
#endif
    remote_exec::wire::TargetInfoResponse target_info(bool supports_transcript_sink) const;

    const PathResolutionContext& paths() const { return paths_; }

    MuxRpc(const MuxRpc&) = delete;
    MuxRpc& operator=(const MuxRpc&) = delete;

private:
    Result file_read(const remote_exec::wire::FileReadRequest& request, std::uint16_t minor) const;
    Result file_write(
        const remote_exec::wire::FileWriteRequest& request,
        std::uint16_t minor
    ) const;
    Result file_edit(const remote_exec::wire::FileEditRequest& request, std::uint16_t minor) const;
    Result image_read(
        const remote_exec::wire::ImageReadRequest& request,
        std::uint16_t minor
    ) const;
    Result patch_apply(
        const remote_exec::wire::PatchApplyRequest& request,
        std::uint16_t minor
    ) const;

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
