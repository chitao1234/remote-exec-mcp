use std::{
    pin::Pin,
    sync::{
        Arc,
        atomic::{AtomicBool, Ordering},
    },
    task::{Context, Poll},
    time::Duration,
};

use rmcp::{ServerHandler, ServiceExt, service::QuitReason};
use tokio::io::{AsyncWrite, AsyncWriteExt};
use tokio::sync::Notify;
use tokio_util::sync::CancellationToken;

struct TestServer;
impl ServerHandler for TestServer {}

/// Model a peer that keeps its stdout pipe open but stops consuming it. The
/// notification proves that a send actually owns the transport's writer lock.
struct BlockedWriter {
    writing: Arc<Notify>,
    dropped: Arc<AtomicBool>,
}

impl Drop for BlockedWriter {
    fn drop(&mut self) {
        self.dropped.store(true, Ordering::Release);
    }
}

impl AsyncWrite for BlockedWriter {
    fn poll_write(
        self: Pin<&mut Self>,
        _cx: &mut Context<'_>,
        _buf: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        self.writing.notify_one();
        Poll::Pending
    }

    fn poll_flush(self: Pin<&mut Self>, _cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Poll::Ready(Ok(()))
    }

    fn poll_shutdown(self: Pin<&mut Self>, _cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Poll::Ready(Ok(()))
    }
}

fn blocked_writer() -> (BlockedWriter, Arc<Notify>, Arc<AtomicBool>) {
    let writing = Arc::new(Notify::new());
    let dropped = Arc::new(AtomicBool::new(false));
    (
        BlockedWriter {
            writing: writing.clone(),
            dropped: dropped.clone(),
        },
        writing,
        dropped,
    )
}

async fn response_backpressure_shutdown(cancel: bool) -> anyhow::Result<()> {
    let (mut input, reader) = tokio::io::duplex(4096);
    let (writer, writing, dropped) = blocked_writer();
    let ct = CancellationToken::new();
    let running =
        rmcp::service::serve_directly_with_ct(TestServer, (reader, writer), None, ct.clone());
    input
        .write_all(b"{\"jsonrpc\":\"2.0\",\"method\":\"ping\",\"id\":1}\n")
        .await?;
    tokio::time::timeout(Duration::from_secs(2), writing.notified()).await?;
    if cancel {
        ct.cancel();
    } else {
        input.shutdown().await?;
    }
    // The service's existing response-drain budget is 2s for cancellation and
    // 5s for EOF. Exceeding that budget must release the writer, not deadlock
    // inside transport.close() behind an abandoned send task.
    let reason = tokio::time::timeout(Duration::from_secs(8), running.waiting()).await??;
    assert!(matches!(
        (cancel, reason),
        (true, QuitReason::Cancelled) | (false, QuitReason::Closed)
    ));
    assert!(dropped.load(Ordering::Acquire));
    Ok(())
}

#[tokio::test]
async fn cancelled_service_joins_backpressured_response_before_close() -> anyhow::Result<()> {
    response_backpressure_shutdown(true).await
}

#[tokio::test]
async fn eof_joins_backpressured_response_before_close() -> anyhow::Result<()> {
    response_backpressure_shutdown(false).await
}

#[tokio::test]
async fn cancelled_service_joins_backpressured_outgoing_request_before_close() -> anyhow::Result<()>
{
    let (_input, reader) = tokio::io::duplex(4096);
    let (writer, writing, dropped) = blocked_writer();
    let ct = CancellationToken::new();
    let running =
        rmcp::service::serve_directly_with_ct(TestServer, (reader, writer), None, ct.clone());
    let peer = running.peer().clone();
    let request = tokio::spawn(async move {
        peer.send_request(rmcp::model::ServerRequest::PingRequest(Default::default()))
            .await
    });
    tokio::time::timeout(Duration::from_secs(2), writing.notified()).await?;
    ct.cancel();
    assert!(matches!(
        tokio::time::timeout(Duration::from_secs(3), running.waiting()).await??,
        QuitReason::Cancelled
    ));
    assert!(dropped.load(Ordering::Acquire));
    assert!(
        tokio::time::timeout(Duration::from_secs(2), request)
            .await??
            .is_err()
    );
    Ok(())
}

#[tokio::test]
async fn initialization_can_be_cancelled_during_backpressured_reply() -> anyhow::Result<()> {
    let (mut input, reader) = tokio::io::duplex(4096);
    let (writer, writing, dropped) = blocked_writer();
    let ct = CancellationToken::new();
    let cancel = ct.clone();
    let initialize =
        tokio::spawn(async move { TestServer.serve_with_ct((reader, writer), ct).await });
    input
        .write_all(
            concat!(
                "{\"jsonrpc\":\"2.0\",\"method\":\"initialize\",\"id\":1,",
                "\"params\":{\"protocolVersion\":\"2025-11-25\",\"capabilities\":{},",
                "\"clientInfo\":{\"name\":\"blocked-peer\",\"version\":\"1\"}}}\n"
            )
            .as_bytes(),
        )
        .await?;
    tokio::time::timeout(Duration::from_secs(2), writing.notified()).await?;
    cancel.cancel();
    assert!(matches!(
        tokio::time::timeout(Duration::from_secs(2), initialize).await??,
        Err(rmcp::service::ServerInitializeError::Cancelled)
    ));
    assert!(dropped.load(Ordering::Acquire));
    Ok(())
}
