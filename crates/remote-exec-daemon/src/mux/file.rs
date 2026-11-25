use std::{sync::Arc, time::Duration};

use remote_exec_mux::{FrameRead, MuxStream, write_owned_frame};
use remote_exec_proto::{
    error::Error,
    generated::{contract::MessageKind, messages::message},
    rpc::{FileReadRequest, RpcErrorCode},
    wire_contract::{FileReadComplete, FileWriteStart},
};
use tokio_util::sync::CancellationToken;

use super::reply;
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
            if let Some(summary) = source.completion() {
                return Ok(Some((Some(chunk), summary)));
            }
            if let Err(error) = write_owned_frame(
                &mut stream,
                MessageKind::RawData,
                remote_exec_proto::message_codec::MessageBody::new(chunk),
            )
            .await
            {
                tracing::debug!(%error, "file reply data transport failed");
                return Ok(None);
            }
        }
        Ok::<_, Error>(Some((
            None,
            source.completion().expect("file source completed"),
        )))
    };
    let result = tokio::select! {
        _ = cancel.cancelled() => return,
        result = tokio::time::timeout(timeout, operation) => result.unwrap_or_else(|_| Err(Error::new(RpcErrorCode::RequestTimeout, "file read timed out"))),
    };
    match result {
        Ok(Some((last, summary))) => {
            if let Some(chunk) = last {
                let sent = tokio::select! {
                    _ = cancel.cancelled() => return,
                    sent = write_owned_frame(&mut stream, MessageKind::RawData,
                        remote_exec_proto::message_codec::MessageBody::new(chunk)) => sent,
                };
                if let Err(error) = sent {
                    tracing::debug!(%error, "final file reply data transport failed");
                    return;
                }
            }
            reply::success::<message::FileReadComplete>(
                &mut guard,
                &mut stream,
                &FileReadComplete {
                    lines_returned: summary.lines_returned,
                    total_lines: summary.total_lines,
                    eof: summary.eof,
                },
                &cancel,
            )
            .await;
        }
        Ok(None) => {}
        Err(error) => {
            reply::reject_after_data(
                &mut guard,
                &mut stream,
                &error.with_operation("file_read"),
                &cancel,
            )
            .await;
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
        request.path.clone(),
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
            reply::reject(
                &mut guard,
                &mut stream,
                &Error::from(error).with_operation("file_write_open"),
                &cancel,
            )
            .await;
            return;
        }
        expired => {
            prepare_cancel.cancel();
            // Preparation may already own an opened file or accepted BOM write.
            // Join it and release that physical owner rather than dropping an
            // in-flight operation just because its caller stopped waiting.
            if let Ok(destination) = prepare.await {
                if let Err(error) = destination.abort().await {
                    tracing::warn!(path = %request.path, cause = %error, "file write preparation cleanup failed");
                }
            }
            if expired.is_some() && !cancel.is_cancelled() {
                reply::reject(&mut guard, &mut stream, &write_timeout(), &cancel).await;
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
                    )
                    .with_extension(
                        "reason",
                        remote_exec_proto::id_tlv::extensions::ExtensionValue::string(
                            "unexpected_file_frame",
                        ),
                    ));
                }
                Err(remote_exec_mux::FrameError::TooLarge) => {
                    return Err(Error::new(
                        RpcErrorCode::BadRequest,
                        "file write frame exceeds its input limit",
                    )
                    .with_extension(
                        "reason",
                        remote_exec_proto::id_tlv::extensions::ExtensionValue::string(
                            "file_frame_limit",
                        ),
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
            if let Err(error) = destination.abort().await {
                tracing::warn!(path = %request.path, cause = %error, "cancelled file write cleanup failed");
            }
            return;
        }
        Some(Err(error)) => {
            // A cancelled/failed waiter does not outlive the accepted OS write.
            if let Err(cleanup) = destination.abort().await {
                tracing::warn!(path = %request.path, cause = %cleanup, "failed file write cleanup failed");
            }
            reply::reject(
                &mut guard,
                &mut stream,
                &error.with_operation("file_write"),
                &cancel,
            )
            .await;
            return;
        }
        // Accepted finish owns the final flush/close. Its actual result is
        // authoritative, including when physical completion crosses the timer.
        Some(Ok(())) => destination.finish().await.map_err(Error::from),
    };
    if cancel.is_cancelled() {
        return;
    }
    match response {
        Ok(response) => {
            reply::success::<message::FileWriteResponse>(
                &mut guard,
                &mut stream,
                &response,
                &cancel,
            )
            .await
        }
        Err(error) => {
            reply::reject(
                &mut guard,
                &mut stream,
                &error.with_operation("file_write_finish"),
                &cancel,
            )
            .await
        }
    }
}

fn write_timeout() -> Error {
    Error::new(RpcErrorCode::RequestTimeout, "file write timed out").with_operation("file_write")
}

fn io_error(error: remote_exec_mux::FrameError) -> Error {
    Error::new(RpcErrorCode::FileWriteFailed, error.to_string()).with_extension(
        "phase",
        remote_exec_proto::id_tlv::extensions::ExtensionValue::string("receive"),
    )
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
            remote_exec_mux::write_message::<message::FileWriteStart>(&mut caller, &request).await.unwrap();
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
            let (kind, body) = remote_exec_mux::read_frame(&mut caller).await.unwrap();
            assert_eq!(kind, MessageKind::Error);
            let error = remote_exec_proto::message_codec::decode::<message::Error>(&body, 0).unwrap();
            assert_eq!(error.code, "request_timeout");
            assert!(!root.path().join("deadline.txt").exists(),
                "expired queued preparation must not create or truncate its destination");
            client.close();
            server.close();
        });
    }
}
