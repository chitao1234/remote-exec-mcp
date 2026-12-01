//! Reply delivery after an operation has determined its result.

use remote_exec_mux::{MuxError, MuxStream, StreamAbortGuard, write_message};
use remote_exec_proto::{
    error::Error,
    generated::{contract::ErrorKind, messages::TlvMessage},
};
use tokio_util::sync::CancellationToken;

pub(super) async fn send_error(
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
    error: &Error,
) -> Result<(), MuxError> {
    report_failure(error.operation.as_deref().unwrap_or("request"), error);
    write_message::<remote_exec_proto::generated::messages::message::Error>(
        stream,
        &remote_exec_mux::domain_to_wire(error),
    )
    .await?;
    guard.finish_terminal_ref(stream).await?;
    Ok(())
}

pub(super) fn report_failure(operation: &str, error: &Error) {
    if error.kind == ErrorKind::Internal {
        tracing::error!(operation, code = %error.code.as_str(), cause = %error.message,
            system = ?error.system, "daemon operation failed");
    }
}

pub(super) async fn finish(guard: &mut StreamAbortGuard, stream: &mut MuxStream) {
    if let Err(error) = guard.finish_terminal_ref(stream).await {
        tracing::debug!(%error, "terminal reply FIN failed after result completion");
    }
}

pub(super) async fn success<M: TlvMessage>(
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
    value: &M::Payload,
    cancel: &CancellationToken,
) {
    tokio::select! {
        _ = cancel.cancelled() => {},
        result = async {
            write_message::<M>(stream, value).await?;
            finish(guard, stream).await;
            Ok::<_, remote_exec_mux::FrameError>(())
        } => {
            if let Err(error) = result {
                tracing::debug!(%error, "terminal reply transport failed");
            }
        }
    }
}

pub(super) async fn reject(
    guard: &mut StreamAbortGuard,
    stream: &mut MuxStream,
    error: &Error,
    cancel: &CancellationToken,
) {
    tokio::select! {
        _ = cancel.cancelled() => {},
        result = send_error(guard, stream, error) => {
            if let Err(error) = result {
                tracing::debug!(%error, "error reply transport failed");
            }
        }
    }
}
