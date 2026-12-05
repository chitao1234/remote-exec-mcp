use remote_exec_proto::error::Error;
use remote_exec_proto::generated::contract::{ExecFailurePhase, PatchFailureReason};
use remote_exec_proto::id_tlv::extensions::{ExtensionValue, Extensions};
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::SystemContext;

/// Context that callers add to a shared transport-error classification.
#[derive(Clone, Copy)]
pub(crate) struct TransportFailureContext<'a> {
    pub(crate) operation: &'static str,
    pub(crate) side: &'a str,
    pub(crate) phase: &'a str,
    /// Endpoint for frame I/O `SystemContext`; separate from operation side.
    pub(crate) frame_io_endpoint: Option<&'a str>,
}

fn transport_failure(
    context: TransportFailureContext<'_>,
    code: RpcErrorCode,
    reason: &'static str,
) -> Error {
    Error::new(code, "")
        .with_operation(context.operation)
        .with_extension("side", ExtensionValue::string(context.side))
        .with_extension("phase", ExtensionValue::string(context.phase))
        .with_extension("reason", ExtensionValue::string(reason))
}

/// Project mux framing failures into the common broker transport error shape.
pub(crate) fn frame_failure(
    context: TransportFailureContext<'_>,
    error: remote_exec_mux::FrameError,
) -> Error {
    use remote_exec_mux::FrameError;

    let (code, reason, io_error) = match error {
        FrameError::Eof => (RpcErrorCode::DaemonUnavailable, "eof", None),
        FrameError::Truncated => (RpcErrorCode::DaemonUnavailable, "truncated", None),
        FrameError::Io(error) => (RpcErrorCode::DaemonUnavailable, "io", Some(error)),
        FrameError::Unusable => (RpcErrorCode::DaemonUnavailable, "unusable", None),
        FrameError::UnexpectedInput => (RpcErrorCode::BadRequest, "unexpected_input", None),
        FrameError::TooLarge => (RpcErrorCode::BadRequest, "frame_too_large", None),
        FrameError::InvalidKind => (RpcErrorCode::BadRequest, "invalid_kind", None),
        FrameError::InvalidVarint => (RpcErrorCode::BadRequest, "invalid_length", None),
        FrameError::UnsupportedMinor { .. } => {
            (RpcErrorCode::BadRequest, "unsupported_message", None)
        }
        FrameError::Encode(_) => (RpcErrorCode::Internal, "frame_encode", None),
        FrameError::WritePending => (RpcErrorCode::Internal, "write_pending", None),
    };
    let failure = transport_failure(context, code, reason);
    match io_error {
        Some(error) => {
            remote_exec_proto::system_error::with_io(failure, context.frame_io_endpoint, &error)
        }
        None => failure,
    }
}

/// Project daemon-client failures into the common broker transport error shape.
/// Daemon RPC errors are already authoritative and pass through unchanged.
pub(crate) fn daemon_client_failure(
    context: TransportFailureContext<'_>,
    error: crate::daemon_client::DaemonClientError,
) -> Error {
    use crate::daemon_client::DaemonClientError;

    let (code, reason, cause) = match error {
        DaemonClientError::Rpc { error } => return error,
        DaemonClientError::RequestTimeout(cause) => {
            (RpcErrorCode::RequestTimeout, "timeout", cause)
        }
        DaemonClientError::Transport(cause) => {
            (RpcErrorCode::DaemonUnavailable, "transport", cause)
        }
        DaemonClientError::ConnectionRejected(cause) => (
            RpcErrorCode::DaemonUnavailable,
            "connection_rejected",
            cause,
        ),
        DaemonClientError::Decode(cause) => (RpcErrorCode::Internal, "invalid_response", cause),
    };
    let failure = transport_failure(context, code, reason);
    attach_native_io(failure, &cause)
}

pub(crate) fn attach_native_io(error: Error, cause: &anyhow::Error) -> Error {
    if let Some(cause) = cause
        .chain()
        .find_map(|cause| cause.downcast_ref::<std::io::Error>())
    {
        remote_exec_proto::system_error::with_io(error, None, cause)
    } else {
        error
    }
}

/// Extract the error facts. The anyhow chain remains available to local logs.
pub(crate) fn domain_error(error: &anyhow::Error) -> Option<Error> {
    error
        .chain()
        .find_map(|cause| cause.downcast_ref::<Error>())
        .cloned()
}

pub(crate) fn transfer_failure(
    error: &anyhow::Error,
) -> Option<remote_exec_proto::transfer::TransferFailure> {
    error
        .chain()
        .find_map(|cause| cause.downcast_ref::<remote_exec_proto::transfer::TransferFailure>())
        .cloned()
}

/// Render an error at the broker's public result boundary.
pub(crate) fn render(mut error: Error) -> Error {
    let known = RpcErrorCode::from_wire_value(error.code.as_str()).is_some();
    if known || error.message.is_empty() {
        error.message = message_with_native_context(
            error.code.as_str(),
            error.operation.as_deref(),
            &mut error.details,
            error.system.as_ref(),
            &error.message,
        );
        if let Some(serde_json::Value::Array(paths)) = error
            .details
            .get("updated_paths")
            .map(ExtensionValue::to_json)
        {
            if !paths.is_empty() {
                error
                    .message
                    .push_str("\nPartial success. Updated the following files:\n");
                for path in paths.iter().filter_map(serde_json::Value::as_str) {
                    error.message.push_str(path);
                    error.message.push('\n');
                }
            }
        }
    }
    error
}

// Presentation belongs to the broker, but endpoint diagnostics cannot be
// reconstructed from the error catalogue. Keep them alongside the typed facts.
fn message_with_native_context(
    code: &str,
    operation: Option<&str>,
    details: &mut Extensions,
    system: Option<&SystemContext>,
    diagnostic: &str,
) -> String {
    if !diagnostic.is_empty() && details.get("native_message").is_none() {
        details.insert("native_message", ExtensionValue::string(diagnostic));
    }
    let mut rendered = message(code, operation, details, system);
    // An endpoint may already provide a separate native message. Keep the
    // operation's diagnostic too when it carries additional context.
    if !diagnostic.is_empty() && !rendered.contains(diagnostic) {
        rendered.push(' ');
        rendered.push_str(diagnostic);
    }
    rendered
}

fn message(
    code: &str,
    operation: Option<&str>,
    details: &Extensions,
    system: Option<&SystemContext>,
) -> String {
    use RpcErrorCode::*;

    let reason = details.get("reason").and_then(ExtensionValue::as_str);
    let description = match RpcErrorCode::from_wire_value(code) {
        Some(InvalidNonPtyInput) => {
            "Input did not match an interrupt command for this non-PTY session. Send exactly Ctrl+C, Ctrl-C, ^C, or U+0003."
        }
        Some(ExecSessionExited) => {
            "The process has already exited. To read remaining output and the exit status, poll without input."
        }
        Some(ExecSessionClosing) => "The exec session is closing and no longer accepts input.",
        Some(ExecSessionLost) => {
            "The exec session was lost. To read remaining output and the loss reason, poll without input."
        }
        Some(StdinClosed) => "Input is closed for this session.",
        Some(StdinWriteTimeout) => "Writing to the session input timed out.",
        Some(ExecSessionLockTimeout) => "Waiting for session input access timed out.",
        Some(InvalidWorkdir) => match reason {
            Some("not_directory") => "The working directory is not a directory.",
            Some("not_found") => "The working directory does not exist.",
            Some("filename_encoding") => {
                "The working directory cannot be represented using the host filename encoding."
            }
            _ => "The working directory is unavailable.",
        },
        Some(RequestTimeout) if operation == Some("transfer") => "The transfer timed out.",
        Some(RequestTimeout) if operation == Some("transcript_sink") => {
            "The transcript sink request timed out."
        }
        Some(RequestTimeout) => "The request timed out.",
        Some(Internal | FileReadFailed) if operation == Some("exec_replay") => {
            "Could not read the saved exec output."
        }
        Some(Internal | FileReadFailed | FileWriteFailed) if operation == Some("exec_capture") => {
            match details
                .get("phase")
                .and_then(ExtensionValue::as_str)
                .and_then(ExecFailurePhase::from_wire_value)
            {
                Some(ExecFailurePhase::OutputRead) => "Could not read process output.",
                Some(ExecFailurePhase::OutputPump) => "Exec output processing failed.",
                Some(ExecFailurePhase::OutputReaderPanic) => "Exec output reader failed.",
                Some(ExecFailurePhase::WorkerJoin) => "Could not finish exec capture work.",
                Some(ExecFailurePhase::ReplayAppend) => "Could not save exec output.",
                Some(ExecFailurePhase::ReplayFinalize) => "Could not finish saving exec output.",
                Some(ExecFailurePhase::OutputFinish) => "Could not finish reading process output.",
                Some(ExecFailurePhase::ProcessWait) | None => "Could not capture the exec output.",
            }
        }
        Some(Internal) if operation == Some("exec_wait") => {
            "Could not determine the process exit status."
        }
        Some(Internal | FileReadFailed) if operation == Some("exec_archive") => {
            "Could not read the saved exec output archive."
        }
        Some(Internal | FileWriteFailed) if operation == Some("exec_archive") => {
            "Could not save the exec output archive."
        }
        Some(Internal | FileReadFailed)
            if matches!(operation, Some("transcript_open" | "transcript_read")) =>
        {
            "Could not read saved exec output."
        }
        Some(Internal | FileWriteFailed)
            if matches!(
                operation,
                Some("transcript_append" | "transcript_gap" | "transcript_seal")
            ) =>
        {
            "Could not save exec output."
        }
        Some(Internal | DaemonUnavailable | BadRequest | FileReadFailed | FileWriteFailed)
            if operation == Some("transcript_sink") =>
        {
            match details.get("phase").and_then(ExtensionValue::as_str) {
                Some("open") => "Could not open the transcript sink.",
                Some("append") | Some("append_read") | Some("append_write") => {
                    "Could not append transcript output."
                }
                Some("gap") | Some("gap_read") | Some("gap_write") => {
                    "Could not record the transcript gap."
                }
                Some("read") | Some("read_header") | Some("read_payload") => {
                    "Could not read transcript output."
                }
                Some("seal") | Some("seal_read") | Some("seal_write") => {
                    "Could not seal the transcript."
                }
                _ => "The transcript sink operation failed.",
            }
        }
        Some(DaemonUnavailable) if operation == Some("transfer") => {
            "The transfer endpoint became unavailable."
        }
        Some(TransferFailed) if operation == Some("transfer") => match reason {
            Some("caller_cancelled") => "The transfer was cancelled.",
            _ => "The transfer failed.",
        },
        Some(BadRequest) if operation == Some("transfer") => match reason {
            Some("invalid_transfer_source_message") | Some("invalid_source_completion") => {
                "The transfer source sent an invalid frame."
            }
            _ => "The transfer stream was invalid.",
        },
        Some(Internal | FileReadFailed)
            if operation == Some("image_read") && reason == Some("source_truncated") =>
        {
            "The image source ended before its declared size."
        }
        Some(Internal) if operation == Some("transcript_open") => "Could not open the transcript.",
        Some(Internal) if operation == Some("transcript_append") => {
            "Could not append transcript output."
        }
        Some(Internal) if operation == Some("transcript_gap") => {
            "Could not record a gap in the transcript."
        }
        Some(Internal) if operation == Some("transcript_read") => "Could not read the transcript.",
        Some(Internal) if operation == Some("transcript_seal") => "Could not seal the transcript.",
        Some(Internal) if reason == Some("transfer_root_plan_mismatch") => {
            "The destination root plan does not match the source roots."
        }
        Some(FileReadFailed) if operation == Some("image_read") => "Could not read the image.",
        Some(FileReadFailed) => "Could not read the file.",
        Some(FilePermissionDenied) => "The operating system denied filesystem access.",
        Some(FileWriteFailed)
            if details.get("phase").and_then(ExtensionValue::as_str) == Some("encode") =>
        {
            "Could not encode the updated text."
        }
        Some(FileWriteFailed)
            if details.get("phase").and_then(ExtensionValue::as_str) == Some("receive") =>
        {
            "Could not receive the complete file input."
        }
        Some(FileWriteFailed) => "Could not write the file.",
        Some(FileDecodeFailed) => "Could not decode the file as text.",
        Some(FileMissing) => "The file was not found.",
        Some(FileNotFile) => "The path does not refer to a file.",
        Some(FileTooLarge)
            if details.get("phase").and_then(ExtensionValue::as_str) == Some("encode") =>
        {
            "The encoded file exceeds the size limit."
        }
        Some(FileTooLarge) => "The file exceeds the size limit.",
        Some(FileOldStringNotFound) => "The requested text was not found.",
        Some(FileOldStringAmbiguous) => "The requested text matched more than once.",
        Some(ImageMissing) => "The image was not found.",
        Some(ImageNotFile) => "The image path does not refer to a file.",
        Some(ImageDecodeFailed) => "Could not decode the image.",
        Some(ImageLimitExceeded)
            if details.get("phase").and_then(ExtensionValue::as_str) == Some("encode") =>
        {
            "The encoded image exceeds its size limit."
        }
        Some(ImageLimitExceeded) => "The image exceeds a size or decoding limit.",
        Some(ImageDisabled) => "Image reads are disabled by the daemon.",
        Some(InvalidDetail) => "The requested image detail is invalid.",
        Some(TransferPathNotAbsolute) => "The transfer requires an absolute path.",
        Some(TransferDestinationExists) => "The transfer destination already exists.",
        Some(TransferParentMissing) => "The transfer destination's parent does not exist.",
        Some(TransferSourceUnsupported | TransferDestinationUnsupported)
            if reason == Some("transfer_not_supported") =>
        {
            "The endpoint does not support file transfer."
        }
        Some(TransferDestinationUnsupported) => "The destination cannot accept this transfer.",
        Some(TransferCompressionUnsupported) => {
            "The endpoint does not support the selected transfer compression."
        }
        Some(TransferSourceUnsupported) if reason == Some("symlink_cycle") => {
            "The transfer source contains a symlink cycle."
        }
        Some(TransferSourceUnsupported) => "The transfer source is unsupported.",
        Some(TransferSourceMissing) => "The transfer source was not found.",
        Some(TransferLimitExceeded) => "The transfer exceeds an endpoint's resource limit.",
        Some(TransferFailed) => "The transfer failed.",
        Some(ForwardUnavailable) => "The port forward is temporarily unavailable.",
        Some(ForwardUnsupported) => "The endpoint does not support this port forward.",
        Some(ForwardAlreadyAttached) => {
            "The forward is already registered with different settings."
        }
        Some(ForwardLimitExceeded) => "The endpoint has reached its forward limit.",
        Some(ForwardCleanupUnconfirmed) => {
            "The forward ended locally. Remote cleanup is unconfirmed."
        }
        Some(ExecSessionLimitExceeded) => "The endpoint has reached its exec session limit.",
        Some(ExecDisabled) => "Command execution is disabled by the daemon.",
        Some(UnknownSession) => "The exec session is unknown.",
        Some(TtyDisabled) => "PTY use is disabled by the daemon.",
        Some(TtyUnsupported) => "A PTY is unavailable for this operation.",
        Some(InvalidPtySize) => "PTY rows and columns must be greater than zero.",
        Some(LoginShellDisabled) => "Login shells are disabled by the daemon.",
        Some(LoginShellUnsupported) => "The selected shell does not support login mode.",
        Some(FileToolsDisabled) => "File tools are disabled by the daemon.",
        Some(TranscriptNotFound) => "The saved transcript was not found.",
        Some(TranscriptExists) => "The transcript already exists.",
        Some(DaemonBusy) => "The daemon is busy.",
        Some(DaemonUnavailable) => "The daemon is unavailable.",
        Some(NotFound) => "The requested resource was not found.",
        Some(Unauthorized) => "The request is unauthorized.",
        Some(ResponseTooLarge) => "The response exceeds the size limit.",
        Some(BadRequest) => match reason {
            Some("ambiguous_session_id") => {
                "The exec session ID prefix matches multiple sessions. Use a longer prefix."
            }
            Some("unexpected_stdin_frame") => "The stdin stream contained an unexpected frame.",
            Some("invalid_stdin_stream") => "The stdin stream was malformed or truncated.",
            Some("stdin_length") => "The stdin payload length did not match the request.",
            Some("stdin_utf8") => "The stdin payload is invalid or incomplete UTF-8.",
            Some("unexpected_file_frame") => "The file input stream contained an unexpected frame.",
            Some("file_frame_limit") => "A file input frame exceeded its size limit.",
            Some("invalid_file_stream") => "The file input stream was malformed or truncated.",
            Some("file_write_length") => "The file payload length did not match the request.",
            Some("stdin_frame_limit") => "A stdin input frame exceeded its size limit.",
            Some("invalid_transfer_accept") => "The transfer acceptance was malformed.",
            Some("invalid_transfer_error") => "The transfer error frame was malformed.",
            Some("expected_transfer_accept") => "The source expected a transfer acceptance.",
            Some("unexpected_transfer_export_frame") => {
                "The transfer source received an unexpected frame."
            }
            Some("invalid_transfer_export_input") => {
                "The transfer source received malformed input."
            }
            Some("invalid_source_completion") => "The transfer source sent a malformed completion.",
            Some("invalid_transfer_source_message") => {
                "The transfer source sent a malformed entry."
            }
            _ if operation == Some("transcript_gap") => "The transcript gap is invalid.",
            _ if operation == Some("transcript_seal") => "The transcript seal is invalid.",
            _ if operation == Some("transfer") => "The transfer stream was invalid.",
            _ => "The request is invalid.",
        },
        Some(PatchFailed) => match reason.and_then(PatchFailureReason::from_wire_value) {
            Some(PatchFailureReason::InvalidHeader) => "The patch has an invalid patch header.",
            Some(PatchFailureReason::InvalidFooter) => "The patch has an invalid patch footer.",
            Some(PatchFailureReason::EmptyEnvironmentId) => "The patch environment ID is empty.",
            Some(PatchFailureReason::InvalidAction) => "The patch contains an unsupported action.",
            Some(PatchFailureReason::InvalidAddLine) => "An added file line must start with `+`.",
            Some(PatchFailureReason::InvalidHunkHeader) => {
                "The patch has an invalid update hunk header."
            }
            Some(PatchFailureReason::InvalidHunkLine) => {
                "The patch has an invalid update hunk line."
            }
            Some(PatchFailureReason::HunkNoChanges) => "A patch hunk has no changes.",
            Some(PatchFailureReason::EmptyUpdate) => "A patch update has no hunks.",
            Some(PatchFailureReason::ContextNotFound) => "The patch context was not found.",
            Some(PatchFailureReason::HunkNotFound) => "The patch hunk did not match the file.",
            None => "The patch could not be applied.",
        },
        Some(PatchLimitExceeded) => "The patch exceeds a size limit.",
        Some(PatchDisabled) => "apply_patch is disabled by daemon config.",
        Some(SandboxDenied) => "The target's filesystem policy denied access.",
        Some(PortInUse) => "The listener address is already in use.",
        Some(PortBindFailed) => "Could not bind the listener.",
        Some(InvalidEndpoint) => "The endpoint is invalid.",
        Some(UnknownEndpoint) => "Could not resolve the endpoint.",
        Some(PortConnectFailed) => "Could not connect to the endpoint.",
        Some(PortAcceptFailed) => "Could not accept a connection.",
        Some(PortReadFailed) => "Could not read from the endpoint.",
        Some(PortWriteFailed) => "Could not write to the endpoint.",
        _ => "The operation failed.",
    };
    let unsupported_feature = details
        .get("unsupported_feature")
        .and_then(ExtensionValue::as_str);
    let protocol_version = details
        .get("protocol_version")
        .and_then(ExtensionValue::as_str);
    let mut message = match (unsupported_feature, protocol_version) {
        (Some(feature), Some(version)) => {
            format!("`{feature}` is not supported on protocol version {version}.")
        }
        _ => description.to_owned(),
    };
    if let Some(field) = details.get("field").and_then(ExtensionValue::as_str) {
        message.push_str(&format!(" Field `{field}`."));
    }
    if let Some(access) = details.get("access").and_then(ExtensionValue::as_str) {
        message.push_str(&format!(" Access `{access}`."));
    }
    if let Some(rule) = details.get("sandbox_rule").and_then(ExtensionValue::as_str) {
        message.push_str(&format!(" Sandbox rule `{rule}`."));
    }
    if let Some(path) = details.get("path").and_then(ExtensionValue::as_str) {
        message.push_str(&format!(" File `{path}`."));
    }
    if let Some(workdir) = details.get("workdir").and_then(ExtensionValue::as_str) {
        message.push_str(&format!(" Working directory `{workdir}`."));
    }
    if let Some(hunk) = details.get("hunk").and_then(ExtensionValue::as_uint) {
        message.push_str(&format!(" Hunk {hunk}."));
    }
    if let Some(offset) = details.get("offset").and_then(ExtensionValue::as_uint) {
        message.push_str(&format!(" Offset {offset} bytes."));
    }
    if let Some(width) = details.get("width").and_then(ExtensionValue::as_uint) {
        message.push_str(&format!(" Width {width}."));
    }
    if let Some(height) = details.get("height").and_then(ExtensionValue::as_uint) {
        message.push_str(&format!(" Height {height}."));
    }
    if let Some(limit) = details.get("limit_bytes").and_then(ExtensionValue::as_uint) {
        message.push_str(&format!(" Limit {limit} bytes."));
    }
    if let Some(limit) = details.get("limit").and_then(ExtensionValue::as_uint) {
        message.push_str(&format!(" Limit {limit}."));
    }
    if let Some(resource) = details
        .get("limit_resource")
        .and_then(ExtensionValue::as_str)
    {
        message.push_str(&format!(" Limit resource `{resource}`."));
    }
    if let Some(side) = details.get("side").and_then(ExtensionValue::as_str) {
        message.push_str(&format!(" Transfer side `{side}`."));
    }
    if let Some(phase) = details.get("phase").and_then(ExtensionValue::as_str) {
        if operation == Some("transfer") {
            message.push_str(&format!(" Transfer phase `{phase}`."));
        }
    }
    if let Some(frame) = details.get("frame").and_then(ExtensionValue::as_str) {
        message.push_str(&format!(" Frame `{frame}`."));
    }
    if let Some(system) = system {
        if let Some(endpoint) = &system.endpoint {
            message.push_str(&format!(" Endpoint `{endpoint}`."));
        }
        let native_domain = details
            .get("native_error_domain")
            .and_then(ExtensionValue::as_str);
        if let Some(code) = system.os_code {
            let domain = native_domain.unwrap_or("system error");
            message.push_str(&format!(" {domain} {code} ({}).", system.kind));
        } else {
            message.push_str(&format!(" System error `{}`.", system.kind));
        }
    }
    if let Some(native) = details
        .get("native_message")
        .and_then(ExtensionValue::as_str)
    {
        message.push(' ');
        message.push_str(native);
    }
    message
}

#[cfg(test)]
mod tests {
    use super::render;
    use super::{TransportFailureContext, daemon_client_failure, frame_failure};
    use crate::daemon_client::DaemonClientError;
    use remote_exec_mux::FrameError;
    use remote_exec_proto::error::Error;
    use remote_exec_proto::id_tlv::extensions::ExtensionValue;
    use remote_exec_proto::rpc::RpcErrorCode;
    use remote_exec_proto::wire_contract::SystemContext;

    #[test]
    fn renders_known_codes_and_keeps_endpoint_diagnostics() {
        let structured = Error::new(RpcErrorCode::FileMissing, "")
            .with_extension("path", ExtensionValue::string("/tmp/missing.txt"));
        let rendered = render(structured);
        assert_eq!(
            rendered.message,
            "The file was not found. File `/tmp/missing.txt`."
        );

        let cause = "WriteFile failed: handle 123, device error 987";
        let cleanup = Error::new(
            RpcErrorCode::FileWriteFailed,
            "FlushFileBuffers failed: device error 654",
        );
        let error = Error::new(RpcErrorCode::StdinClosed, cause);
        let rendered = render(error);
        assert_eq!(
            rendered.message,
            format!("Input is closed for this session. {cause}")
        );
        assert_eq!(
            rendered
                .details
                .get("native_message")
                .and_then(ExtensionValue::as_str),
            Some(cause)
        );
        let rendered_cleanup = render(cleanup.clone());
        assert_eq!(
            rendered_cleanup.message,
            format!("Could not write the file. {}", cleanup.message)
        );
        assert_eq!(
            rendered_cleanup
                .details
                .get("native_message")
                .and_then(ExtensionValue::as_str),
            Some(cleanup.message.as_str())
        );

        let unknown = Error::unknown("custom_backend_error", cause);
        assert_eq!(render(unknown.clone()), unknown);
    }

    #[test]
    fn renders_transfer_collision_and_limit_from_structured_facts() {
        let collision = Error::new(RpcErrorCode::TransferDestinationExists, "")
            .with_extension("path", ExtensionValue::string("/destination/item"));
        assert_eq!(
            render(collision).message,
            "The transfer destination already exists. File `/destination/item`."
        );

        let limit = Error::new(RpcErrorCode::TransferLimitExceeded, "")
            .with_extension("limit_resource", ExtensionValue::string("max_entries"));
        assert_eq!(
            render(limit).message,
            "The transfer exceeds an endpoint's resource limit. Limit resource `max_entries`."
        );
    }

    #[test]
    fn renders_invalid_workdir_with_the_path_and_reason() {
        let missing = Error::new(RpcErrorCode::InvalidWorkdir, "")
            .with_extension("workdir", ExtensionValue::string("/work/missing"))
            .with_extension("reason", ExtensionValue::string("not_found"));
        assert_eq!(
            render(missing).message,
            "The working directory does not exist. Working directory `/work/missing`."
        );

        let not_directory = Error::new(RpcErrorCode::InvalidWorkdir, "")
            .with_extension("workdir", ExtensionValue::string("/work/file"))
            .with_extension("reason", ExtensionValue::string("not_directory"));
        assert_eq!(
            render(not_directory).message,
            "The working directory is not a directory. Working directory `/work/file`."
        );
    }

    #[test]
    fn renders_native_system_context_without_another_error_code() {
        let error = Error::new(RpcErrorCode::FileReadFailed, "")
            .with_extension("path", ExtensionValue::string("/tmp/input.txt"))
            .with_extension("native_error_domain", ExtensionValue::string("errno"))
            .with_system(SystemContext {
                kind: "permission_denied".into(),
                os_code: Some(13),
                endpoint: None,
            });
        let rendered = render(error);
        assert_eq!(
            rendered.message,
            "Could not read the file. File `/tmp/input.txt`. errno 13 (permission_denied)."
        );
        assert_eq!(rendered.code.as_str(), "file_read_failed");
    }

    #[test]
    fn renders_sandbox_path_access_and_rule_facts() {
        let error = Error::new(RpcErrorCode::SandboxDenied, "")
            .with_extension("path", ExtensionValue::string("/private/key"))
            .with_extension("access", ExtensionValue::string("read"))
            .with_extension("sandbox_rule", ExtensionValue::string("/workspace"));
        let rendered = render(error);
        assert_eq!(
            rendered.message,
            "The target's filesystem policy denied access. Access `read`. Sandbox rule `/workspace`. File `/private/key`."
        );
    }

    #[test]
    fn capture_failure_rendering_uses_its_structured_phase() {
        let error = Error::internal(RpcErrorCode::Internal, "")
            .with_operation("exec_capture")
            .with_extension("phase", ExtensionValue::string("replay_append"));
        assert_eq!(render(error).message, "Could not save exec output.");
    }

    #[test]
    fn renders_non_byte_limits_without_claiming_they_are_bytes() {
        let error = Error::new(RpcErrorCode::ImageLimitExceeded, "")
            .with_extension("path", ExtensionValue::string("image.png"))
            .with_extension("limit_resource", ExtensionValue::string("max_dimension"))
            .with_extension("limit", ExtensionValue::uint(8000));
        assert_eq!(
            render(error).message,
            "The image exceeds a size or decoding limit. File `image.png`. Limit 8000. Limit resource `max_dimension`."
        );
    }

    #[test]
    fn renders_finite_input_classification_reasons() {
        let oversized_stdin = Error::new(RpcErrorCode::BadRequest, "")
            .with_extension("reason", ExtensionValue::string("stdin_frame_limit"));
        assert_eq!(
            render(oversized_stdin).message,
            "A stdin input frame exceeded its size limit."
        );

        let short_file = Error::new(RpcErrorCode::BadRequest, "")
            .with_extension("reason", ExtensionValue::string("file_write_length"));
        assert_eq!(
            render(short_file).message,
            "The file payload length did not match the request."
        );
    }

    #[test]
    fn renders_broker_local_transfer_and_archive_failures_by_operation() {
        let transfer = Error::new(RpcErrorCode::DaemonUnavailable, "")
            .with_operation("transfer")
            .with_extension("side", ExtensionValue::string("source"))
            .with_extension("phase", ExtensionValue::string("read"));
        assert_eq!(
            render(transfer).message,
            "The transfer endpoint became unavailable. Transfer side `source`. Transfer phase `read`."
        );

        let sink = Error::new(RpcErrorCode::RequestTimeout, "")
            .with_operation("transcript_sink")
            .with_extension("phase", ExtensionValue::string("append_wait"));
        assert_eq!(
            render(sink).message,
            "The transcript sink request timed out."
        );

        let archive = Error::new(RpcErrorCode::FileWriteFailed, "")
            .with_operation("exec_archive")
            .with_extension("phase", ExtensionValue::string("write"));
        assert_eq!(
            render(archive).message,
            "Could not save the exec output archive."
        );
    }

    #[test]
    fn shared_frame_projection_preserves_call_site_context_and_io_endpoint() {
        let transfer = frame_failure(
            TransportFailureContext {
                operation: "transfer",
                side: "destination",
                phase: "write",
                frame_io_endpoint: None,
            },
            FrameError::Io(std::io::Error::from_raw_os_error(32)),
        );
        let sink = frame_failure(
            TransportFailureContext {
                operation: "transcript_sink",
                side: "local",
                phase: "append_write",
                frame_io_endpoint: Some("local"),
            },
            FrameError::Io(std::io::Error::from_raw_os_error(32)),
        );

        for (error, operation, side, phase) in [
            (&transfer, "transfer", "destination", "write"),
            (&sink, "transcript_sink", "local", "append_write"),
        ] {
            assert_eq!(
                error.code.as_str(),
                RpcErrorCode::DaemonUnavailable.wire_value()
            );
            assert_eq!(error.operation.as_deref(), Some(operation));
            assert_eq!(
                error.details.get("side").and_then(ExtensionValue::as_str),
                Some(side)
            );
            assert_eq!(
                error.details.get("phase").and_then(ExtensionValue::as_str),
                Some(phase)
            );
            assert_eq!(
                error.details.get("reason").and_then(ExtensionValue::as_str),
                Some("io")
            );
            assert_eq!(
                error.system.as_ref().and_then(|system| system.os_code),
                Some(32)
            );
        }
        assert_eq!(transfer.system.as_ref().unwrap().endpoint, None);
        assert_eq!(
            sink.system.as_ref().unwrap().endpoint.as_deref(),
            Some("local")
        );

        let malformed = frame_failure(
            TransportFailureContext {
                operation: "transfer",
                side: "source",
                phase: "read",
                frame_io_endpoint: None,
            },
            FrameError::InvalidVarint,
        );
        assert_eq!(
            malformed.code.as_str(),
            RpcErrorCode::BadRequest.wire_value()
        );
        assert_eq!(
            malformed
                .details
                .get("reason")
                .and_then(ExtensionValue::as_str),
            Some("invalid_length")
        );
    }

    #[test]
    fn shared_daemon_client_projection_preserves_classification_and_rpc_errors() {
        let context = TransportFailureContext {
            operation: "transcript_sink",
            side: "local",
            phase: "open",
            frame_io_endpoint: None,
        };
        for (error, code, reason) in [
            (
                DaemonClientError::RequestTimeout(anyhow::anyhow!("timeout")),
                RpcErrorCode::RequestTimeout,
                "timeout",
            ),
            (
                DaemonClientError::Transport(anyhow::anyhow!("transport")),
                RpcErrorCode::DaemonUnavailable,
                "transport",
            ),
            (
                DaemonClientError::ConnectionRejected(anyhow::anyhow!("rejected")),
                RpcErrorCode::DaemonUnavailable,
                "connection_rejected",
            ),
            (
                DaemonClientError::Decode(anyhow::anyhow!("decode")),
                RpcErrorCode::Internal,
                "invalid_response",
            ),
        ] {
            let projected = daemon_client_failure(context, error);
            assert_eq!(projected.code.as_str(), code.wire_value());
            assert_eq!(projected.operation.as_deref(), Some("transcript_sink"));
            assert_eq!(
                projected
                    .details
                    .get("reason")
                    .and_then(ExtensionValue::as_str),
                Some(reason)
            );
        }

        let original = Error::new(RpcErrorCode::BadRequest, "remote RPC failure")
            .with_extension("remote_fact", ExtensionValue::string("preserved"));
        assert_eq!(
            daemon_client_failure(
                context,
                DaemonClientError::Rpc {
                    error: original.clone(),
                },
            ),
            original
        );
    }
}
