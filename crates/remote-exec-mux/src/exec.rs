//! Finite stdin input: small admission metadata, bounded data frames and FIN.

use remote_exec_proto::generated::messages::message;
use remote_exec_proto::rpc::{ExecControlResponse, ExecWriteRequest};
use remote_exec_proto::wire_contract::ExecWriteStart;
use tokio::io::AsyncWrite;

use crate::{FrameError, FrameWrite, MuxStream, RpcError};

fn start(request: &ExecWriteRequest) -> ExecWriteStart {
    ExecWriteStart {
        daemon_session_id: request.daemon_session_id.clone(),
        content_bytes: request.chars.len() as u64,
        pty_size: request.pty_size,
    }
}

pub async fn send_exec_write(
    writer: &mut (impl FrameWrite + AsyncWrite),
    request: &ExecWriteRequest,
) -> Result<(), FrameError> {
    crate::finite_input::send_input::<message::ExecWriteStart>(
        writer,
        &start(request),
        request.chars.as_bytes(),
    )
    .await
}

pub async fn exec_write(
    stream: MuxStream,
    request: &ExecWriteRequest,
) -> Result<ExecControlResponse, RpcError> {
    crate::finite_input::exchange::<message::ExecWriteStart, message::ExecWriteResponse>(
        stream,
        &start(request),
        request.chars.as_bytes(),
    )
    .await
}
