use std::{sync::Arc, time::Duration};

use remote_exec_mux::{FrameRead, MuxStream, write_message, write_owned_frame};
use remote_exec_proto::{
    error::Error,
    generated::{contract::MessageKind, messages::message},
    rpc::{FileReadRequest, RpcErrorCode},
    wire_contract::{FileReadComplete, FileWriteStart},
};
use tokio_util::sync::CancellationToken;

use crate::AppState;

pub(super) async fn serve_read(
    mut stream: MuxStream,
    request: FileReadRequest,
    state: Arc<AppState>,
    cancel: CancellationToken,
    timeout: Duration,
) {
    if cancel.is_cancelled() || stream.get_ref().get_ref().is_closed() {
        return;
    }
    let mut guard = stream.abort_guard();
    let operation = async {
        let mut source = remote_exec_host::file::open_file_read(state, request)
            .await
            .map_err(Error::from)?;
        while let Some(chunk) = source.next_chunk().await.map_err(Error::from)? {
            write_owned_frame(
                &mut stream,
                MessageKind::RawData,
                remote_exec_proto::message_codec::MessageBody::new(chunk),
            )
            .await
            .map_err(io_error)?;
        }
        let summary = source.completion().expect("file source completed");
        write_message::<message::FileReadComplete>(
            &mut stream,
            &FileReadComplete {
                lines_returned: summary.lines_returned,
                total_lines: summary.total_lines,
                eof: summary.eof,
            },
        )
        .await
        .map_err(io_error)?;
        Ok::<_, Error>(())
    };
    let result = tokio::select! {
        _ = cancel.cancelled() => return,
        result = tokio::time::timeout(timeout, operation) => result.unwrap_or_else(|_| Err(Error::new(RpcErrorCode::RequestTimeout, "file read timed out"))),
    };
    match result {
        Ok(()) => {
            let _ = guard.finish_ref(&mut stream).await;
        }
        Err(error) => {
            let _ = guard.reject_ref(&mut stream, &error).await;
        }
    }
}

pub(super) async fn serve_write(
    mut stream: MuxStream,
    request: FileWriteStart,
    state: Arc<AppState>,
    cancel: CancellationToken,
    timeout: Duration,
) {
    stream.set_raw_data_limit(request.content_bytes);
    let deadline = tokio::time::Instant::now() + timeout;
    if cancel.is_cancelled() || stream.get_ref().get_ref().is_closed() {
        return;
    }
    let mut guard = stream.abort_guard();
    let prepare_cancel = cancel.child_token();
    let prepare = remote_exec_host::file::open_file_write_cancellable(
        state,
        request.path,
        request.max_bytes,
        request.content_bytes,
        Some(&prepare_cancel),
    );
    tokio::pin!(prepare);
    let prepared = tokio::select! {
        _ = cancel.cancelled() => None,
        result = tokio::time::timeout_at(deadline, &mut prepare) => Some(result),
    };
    let mut destination = match prepared {
        Some(Ok(Ok(destination))) => destination,
        Some(Ok(Err(error))) => {
            reject_before_deadline(&mut guard, &mut stream, Error::from(error), deadline).await;
            return;
        }
        expired => {
            prepare_cancel.cancel();
            // Preparation may already own an opened file or accepted BOM write.
            // Join it and release that physical owner rather than dropping an
            // in-flight operation just because its caller stopped waiting.
            if let Ok(destination) = prepare.await {
                let _ = destination.abort().await;
            }
            if expired.is_some() && !cancel.is_cancelled() {
                reject_before_deadline(&mut guard, &mut stream, write_timeout(), deadline).await;
            }
            return;
        }
    };
    let receiving = async {
        loop {
            match remote_exec_mux::finite_input::read_input(&mut stream).await {
                Ok(Some(bytes)) => {
                    destination.write_chunk(&bytes).await.map_err(Error::from)?;
                }
                Ok(None) => return Ok::<_, Error>(()),
                Err(remote_exec_mux::FrameError::UnexpectedInput) => {
                    return Err(Error::new(
                        RpcErrorCode::BadRequest,
                        "unexpected file write frame",
                    ));
                }
                Err(remote_exec_mux::FrameError::TooLarge) => {
                    return Err(Error::new(
                        RpcErrorCode::BadRequest,
                        "file write frame exceeds its input limit",
                    ));
                }
                Err(error) => return Err(io_error(error)),
            }
        }
    };
    let result = tokio::select! {
        _ = cancel.cancelled() => None,
        result = tokio::time::timeout_at(deadline, receiving) => Some(result.unwrap_or_else(|_| Err(write_timeout()))),
    };
    let response = match result {
        None => {
            let _ = destination.abort().await;
            return;
        }
        Some(Err(error)) => {
            // A cancelled/failed waiter does not outlive the accepted OS write.
            let _ = destination.abort().await;
            reject_before_deadline(&mut guard, &mut stream, error, deadline).await;
            return;
        }
        // finish consumes the last physical owner; allow its already accepted
        // flush to end, then check the same deadline before publishing a result.
        Some(Ok(())) => destination.finish().await.map_err(Error::from),
    };
    if cancel.is_cancelled() {
        return;
    }
    if tokio::time::Instant::now() >= deadline {
        reject_before_deadline(&mut guard, &mut stream, write_timeout(), deadline).await;
        return;
    }
    match response {
        Ok(response) => {
            let response = async {
                write_message::<message::FileWriteResponse>(&mut stream, &response).await?;
                guard
                    .finish_ref(&mut stream)
                    .await
                    .map_err(remote_exec_mux::FrameError::Io)
            };
            tokio::select! {
                _ = cancel.cancelled() => {},
                _ = tokio::time::timeout_at(deadline, response) => {},
            }
        }
        Err(error) => {
            reject_before_deadline(&mut guard, &mut stream, error, deadline).await;
        }
    }
}

fn write_timeout() -> Error {
    Error::new(RpcErrorCode::RequestTimeout, "file write timed out")
}

async fn reject_before_deadline(
    guard: &mut remote_exec_mux::StreamAbortGuard,
    stream: &mut MuxStream,
    error: Error,
    deadline: tokio::time::Instant,
) {
    let _ = tokio::time::timeout_at(deadline, guard.reject_ref(stream, &error)).await;
}

fn io_error(error: remote_exec_mux::FrameError) -> Error {
    Error::new(RpcErrorCode::FileWriteFailed, error.to_string())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn preparation_time_does_not_restart_the_write_receive_deadline() {
        let runtime = tokio::runtime::Builder::new_current_thread()
            .enable_all()
            .max_blocking_threads(1)
            .build()
            .unwrap();
        runtime.block_on(async {
            let root = tempfile::tempdir().unwrap();
            let config: crate::config::DaemonConfig = serde_json::from_value(serde_json::json!({
                "target": "write-deadline", "daemon_id": "write-deadline",
                "default_workdir": root.path(), "exec_replay": { "dir": root.path().join("replay") },
            }))
            .unwrap();
            let state = Arc::new(remote_exec_host::build_runtime_state((&config).into()).unwrap());
            let (client_io, server_io) = tokio::io::duplex(4096);
            let (client, _, _) = remote_exec_mux::start_client(Box::new(client_io), yamux::Config::default());
            let (server, mut inbound, _) = remote_exec_mux::start_server(Box::new(server_io), yamux::Config::default());
            let request = FileWriteStart { path: "deadline.txt".into(), content_bytes: 1, max_bytes: 128 };
            let mut caller = client.open_stream().await.unwrap();
            write_message::<message::FileWriteStart>(&mut caller, &request).await.unwrap();
            let mut accepted = inbound.recv().await.unwrap();
            remote_exec_mux::read_frame(&mut accepted).await.unwrap();

            // Queue metadata/open work behind a held blocking worker. The
            // source must retain that accepted preparation until it can join,
            // but it must not grant a new input timeout when the worker resumes.
            let (release, held) = std::sync::mpsc::channel();
            let (entered, ready) = tokio::sync::oneshot::channel();
            let blocker = tokio::task::spawn_blocking(move || {
                entered.send(()).unwrap();
                held.recv().unwrap();
            });
            ready.await.unwrap();
            let task = tokio::spawn(serve_write(accepted, request, state, CancellationToken::new(), Duration::from_millis(200)));
            tokio::time::sleep(Duration::from_millis(250)).await;
            assert!(!task.is_finished(), "accepted preparation must retain its cleanup owner");
            release.send(()).unwrap();
            blocker.await.unwrap();
            tokio::time::timeout(Duration::from_millis(100), task)
                .await
                .expect("preparation must not start a fresh receive timeout")
                .unwrap();
            assert!(!root.path().join("deadline.txt").exists(),
                "expired queued preparation must not create or truncate its destination");
            client.close();
            server.close();
        });
    }
}
