use std::{sync::Arc, time::Duration};

use remote_exec_mux::MuxStream;
use remote_exec_proto::{error::Error, rpc::ImageReadRequest, rpc::RpcErrorCode};
use tokio_util::sync::CancellationToken;

use crate::AppState;

pub(super) async fn serve_read(
    mut stream: MuxStream,
    request: ImageReadRequest,
    state: Arc<AppState>,
    cancel: CancellationToken,
    timeout: Duration,
) {
    let mut guard = stream.abort_guard();
    // Like an ordinary RPC, the operation deadline ends when its result is
    // determined. Sending an already-prepared image must not cancel half a
    // data frame and then try to replace it with a timeout reply.
    let preparation = async {
        remote_exec_host::image::read_image_local(state, request)
            .await
            .map_err(Error::from)
    };
    let result = tokio::select! {
        _ = cancel.cancelled() => return,
        result = tokio::time::timeout(timeout, preparation) => result.unwrap_or_else(|_| Err(Error::new(RpcErrorCode::RequestTimeout, "image read timed out"))),
    };
    match result {
        Ok(image) => {
            let sent = tokio::select! {
                _ = cancel.cancelled() => return,
                result = remote_exec_mux::image::write_image_response(&mut stream, image) => result,
            };
            match sent {
                Ok(()) => {
                    let _ = guard.finish_ref(&mut stream).await;
                }
                Err(error) => tracing::debug!(%error, "image reply transport failed"),
            }
        }
        Err(error) => {
            let _ = super::reply::send_error(&mut guard, &mut stream, &error).await;
        }
    }
}
