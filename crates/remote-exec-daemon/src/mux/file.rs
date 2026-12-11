use std::{sync::Arc, time::Duration};

use remote_exec_mux::{FrameError, FrameRead, MuxStream, write_owned_frame};
use remote_exec_proto::{
    error::Error,
    generated::{contract::MessageKind, messages::message},
    rpc::{FileReadRequest, RpcErrorCode},
    wire_contract::{FileReadComplete, FileWriteStart},
};
use tokio::time::{Instant, timeout_at};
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
    let setup_deadline = Instant::now() + timeout;
    let prepare = async {
        let mut source = remote_exec_host::file::open_file_read(state, request, u64::MAX)
            .await
            .map_err(Error::from)?;
        let first = source.next_chunk().await.map_err(Error::from)?;
        Ok::<_, Error>((source, first))
    };
    let prepared = tokio::select! {
        _ = cancel.cancelled() => return,
        result = timeout_at(setup_deadline, prepare) => result.unwrap_or_else(|_| Err(file_timeout("file_read", "preparing file read"))),
    };
    stream.set_write_idle_timeout(timeout);
    let result = match prepared {
        Ok((mut source, mut next)) => loop {
            if let Some(chunk) = next {
                let sent = tokio::select! {
                    _ = cancel.cancelled() => return,
                    result = write_owned_frame(&mut stream, MessageKind::RawData,
                        remote_exec_proto::message_codec::MessageBody::new(chunk)) => result,
                };
                if let Err(error) = sent {
                    tracing::debug!(%error, "file reply data transport failed");
                    return;
                }
            }
            if let Some(summary) = source.completion() {
                break Ok(summary);
            }
            let deadline = stream.write_deadline();
            next = tokio::select! {
                _ = cancel.cancelled() => return,
                result = timeout_at(deadline, source.next_chunk()) => match result {
                    Ok(Ok(chunk)) => chunk,
                    Ok(Err(error)) => break Err(Error::from(error)),
                    Err(_) => break Err(file_timeout("file_read", "producing file read data")),
                },
            };
        },
        Err(error) => Err(error),
    };
    match result {
        Ok(summary) => {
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
        Err(error) => {
            // The previous data frame has drained. Give this terminal its
            // own window to be sent even when the producer timed out.
            stream.set_write_idle_timeout(timeout);
            reply::reject(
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
        request.content_bytes,
        request.encoding.clone(),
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
            stream.set_write_idle_timeout(timeout);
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
                stream.set_write_idle_timeout(timeout);
                let error = file_timeout("file_write_open", "preparing file write");
                reply::reject(&mut guard, &mut stream, &error, &cancel).await;
            }
            return;
        }
    };
    stream.set_read_idle_timeout(Instant::now() + timeout, timeout);
    let receiving = async {
        loop {
            match remote_exec_mux::finite_input::read_input(&mut stream).await {
                Ok(Some(bytes)) => {
                    timeout_at(stream.read_deadline(), destination.write_chunk(&bytes))
                        .await
                        .map_err(|_| file_timeout("file_write", "writing file data"))?
                        .map_err(Error::from)?;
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
                Err(FrameError::Io(error)) if error.kind() == std::io::ErrorKind::TimedOut => {
                    return Err(file_timeout("file_write", "receiving file data"));
                }
                Err(error) => return Err(io_error(error)),
            }
        }
    };
    let result = tokio::select! {
        _ = cancel.cancelled() => None,
        result = receiving => Some(result),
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
            stream.set_write_idle_timeout(timeout);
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
    stream.set_write_idle_timeout(timeout);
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

fn file_timeout(operation: &str, phase: &str) -> Error {
    Error::new(RpcErrorCode::RequestTimeout, format!("timed out {phase}")).with_operation(operation)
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

    #[tokio::test]
    async fn file_write_keeps_progressing_across_the_setup_deadline() {
        let root = tempfile::tempdir().unwrap();
        let config: crate::config::DaemonConfig = serde_json::from_value(serde_json::json!({
            "target": "write-idle", "daemon_id": "write-idle",
            "default_workdir": root.path(), "exec_replay": { "dir": root.path().join("replay") },
        }))
        .unwrap();
        let state = Arc::new(remote_exec_host::build_runtime_state((&config).into()).unwrap());
        let (client_io, server_io) = tokio::io::duplex(4096);
        let (client, _, _) = remote_exec_mux::start_client(Box::new(client_io), Default::default());
        let (server, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(server_io), Default::default());
        let request = FileWriteStart {
            path: "stream.txt".into(),
            content_bytes: 4,
            encoding: None,
        };
        let mut caller = client.open_stream().await.unwrap();
        remote_exec_mux::write_message::<message::FileWriteStart>(&mut caller, &request)
            .await
            .unwrap();
        let mut accepted = inbound.recv().await.unwrap();
        remote_exec_mux::read_frame(&mut accepted).await.unwrap();
        let interval = Duration::from_millis(500);
        let task = tokio::spawn(serve_write(
            accepted,
            request,
            state,
            CancellationToken::new(),
            interval,
        ));
        for byte in b"abcd" {
            tokio::time::sleep(Duration::from_millis(150)).await;
            remote_exec_mux::write_frame(&mut caller, MessageKind::RawData, &[*byte])
                .await
                .unwrap();
        }
        tokio::io::AsyncWriteExt::shutdown(&mut caller)
            .await
            .unwrap();
        let (kind, _) = tokio::time::timeout(interval, remote_exec_mux::read_frame(&mut caller))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(kind, MessageKind::FileWriteResponse);
        task.await.unwrap();
        assert_eq!(
            std::fs::read(root.path().join("stream.txt")).unwrap(),
            b"abcd"
        );
        client.close();
        server.close();
    }

    #[test]
    fn expired_write_preparation_releases_its_owner_without_mutating_the_file() {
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
            let request = FileWriteStart { path: "deadline.txt".into(), content_bytes: 1, encoding: None };
            let mut caller = client.open_stream().await.unwrap();
            remote_exec_mux::write_message::<message::FileWriteStart>(&mut caller, &request).await.unwrap();
            let mut accepted = inbound.recv().await.unwrap();
            remote_exec_mux::read_frame(&mut accepted).await.unwrap();

            // Queue metadata/open work behind a held blocking worker. The
            // source must retain expired preparation until it can join.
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
                .expect("expired preparation must finish after its worker returns")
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
