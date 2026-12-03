#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "core/config.h"
#include "generated/contract.h"
#include "generated/wire_types.h"
#include "mux/mux_session_io.h"
#include "rpc/file_source.h"
#include "runtime/app_state.h"
#include "runtime/route_context.h"

class BlockingPool;
class FileWriteStream;

// Typed dispatcher for mux request streams. Payloads are generated from the
// shared wire contract and decoded directly from the frame buffer.
class MuxRpc {
public:
    class Result {
    public:
        struct Chunk {
            Chunk(
                OwnedBytes bytes = {},
                bool finish = false,
                std::unique_ptr<remote_exec::wire::ErrorReply> error = {}
            )
                : bytes(std::move(bytes)), finish(finish), error(std::move(error)) {}
            OwnedBytes bytes;
            bool finish;
            std::unique_ptr<remote_exec::wire::ErrorReply> error;
        };
        class Producer {
        public:
            virtual ~Producer() = default;
            // Called serially by read jobs. The returned allocation belongs to
            // this result and is moved through transport before requesting more.
            virtual Chunk next(std::size_t max_bytes) = 0;
            virtual const char* operation() const { return "rpc_response"; }
            std::atomic<bool> cancelled{false};
        };

        static Result produced(std::shared_ptr<Producer> source) {
            return Result(std::move(source));
        }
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

        static Result failure(const remote_exec::wire::ErrorReply& error, std::uint16_t) {
            return Result(error);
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

        const remote_exec::wire::ErrorReply* error() const { return error_.get(); }
        mux_session_detail::EncodedMessage take_message() { return std::move(*message_); }
        std::shared_ptr<Producer> take_producer() { return std::move(producer_); }
        // Arrange descriptor destruction on a cleanup worker, including when a
        // queued completion is discarded without running its loop callback.
        void defer_cleanup(BlockingPool* pool);

    private:
        explicit Result(mux_session_detail::EncodedMessage message)
            : message_(new mux_session_detail::EncodedMessage(std::move(message))) {}
        explicit Result(std::shared_ptr<Producer> producer) : producer_(std::move(producer)) {}
        explicit Result(const remote_exec::wire::ErrorReply& error)
            : error_(new remote_exec::wire::ErrorReply(error)) {}

        std::unique_ptr<mux_session_detail::EncodedMessage> message_;
        std::shared_ptr<Producer> producer_;
        std::unique_ptr<remote_exec::wire::ErrorReply> error_;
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
    std::unique_ptr<FileWriteStream> open_file_write(
        const remote_exec::wire::FileWriteStart& request
    ) const;

    MuxRpc(const MuxRpc&) = delete;
    MuxRpc& operator=(const MuxRpc&) = delete;

private:
    Result file_read(const remote_exec::wire::FileReadRequest& request, std::uint16_t minor) const;
    Result file_edit(
        const remote_exec::id_tlv::FileEditRequestView& request,
        std::uint16_t minor
    ) const;
    Result image_read(
        const remote_exec::wire::ImageReadRequest& request,
        std::uint16_t minor
    ) const;
    Result patch_apply(
        const remote_exec::id_tlv::PatchApplyRequestView& request,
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
