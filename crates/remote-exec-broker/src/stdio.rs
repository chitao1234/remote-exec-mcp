//! Keep process stdio outside Tokio's application blocking pool. These two
//! threads may wait on an open pipe until process exit; they own no broker work.

use std::future::Future;
use std::io::{self, Write};
use std::pin::Pin;
use std::sync::mpsc;
use std::task::{Context, Poll, ready};

use tokio::io::{AsyncWrite, DuplexStream};
use tokio::sync::oneshot;
use tokio_util::io::SyncIoBridge;

pub(crate) fn stdio() -> io::Result<(DuplexStream, Stdout)> {
    let stdout = Stdout::new(io::stdout())?;
    let (reader, input) = tokio::io::duplex(16 * 1024);
    // Capture the runtime handle before entering the ordinary blocking thread.
    // The bridge drives only this in-memory duplex, not application work.
    let mut input = SyncIoBridge::new(input);
    std::thread::Builder::new()
        .name("broker-stdin".into())
        .spawn(move || {
            let stdin = io::stdin();
            if let Err(error) = io::copy(&mut stdin.lock(), &mut input) {
                if error.kind() != io::ErrorKind::BrokenPipe {
                    tracing::warn!(%error, "failed to read MCP stdin");
                }
            }
        })?;
    Ok((reader, stdout))
}

struct WriteRequest {
    bytes: Vec<u8>,
    completed: oneshot::Sender<io::Result<()>>,
}

/// One buffered write, acknowledged after its physical write and flush. rmcp's
/// FramedWrite::send waits for poll_flush, so successful delivery cannot leave a
/// tail buffered in a detached thread when normal EOF shuts down the broker.
pub(crate) struct Stdout {
    writer: Option<mpsc::Sender<WriteRequest>>,
    pending: Option<oneshot::Receiver<io::Result<()>>>,
}

impl Stdout {
    pub(crate) fn new(mut writer: impl Write + Send + 'static) -> io::Result<Self> {
        let (sender, requests) = mpsc::channel::<WriteRequest>();
        std::thread::Builder::new()
            .name("broker-stdout".into())
            .spawn(move || {
                for request in requests {
                    let result = writer
                        .write_all(&request.bytes)
                        .and_then(|()| writer.flush());
                    let failed = result.is_err();
                    if request.completed.send(result).is_err() || failed {
                        break;
                    }
                }
            })?;
        Ok(Self {
            writer: Some(sender),
            pending: None,
        })
    }

    fn poll_pending(&mut self, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        let Some(pending) = &mut self.pending else {
            return Poll::Ready(Ok(()));
        };
        let result = ready!(Pin::new(pending).poll(cx));
        self.pending = None;
        Poll::Ready(result.unwrap_or_else(|_| Err(writer_closed())))
    }
}

fn writer_closed() -> io::Error {
    io::Error::new(io::ErrorKind::BrokenPipe, "MCP stdout writer stopped")
}

impl AsyncWrite for Stdout {
    fn poll_write(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        bytes: &[u8],
    ) -> Poll<io::Result<usize>> {
        // At most one request exists, including while a cancelled write future
        // is replaced with one using a different buffer. Only flush acknowledges
        // physical delivery; poll_write accepts bytes into this one buffer.
        ready!(self.poll_pending(cx))?;
        let sender = self.writer.as_ref().ok_or_else(writer_closed)?;
        if bytes.is_empty() {
            return Poll::Ready(Ok(0));
        }
        let accepted = bytes.len().min(64 * 1024);
        let (completed, pending) = oneshot::channel();
        sender
            .send(WriteRequest {
                bytes: bytes[..accepted].to_vec(),
                completed,
            })
            .map_err(|_| writer_closed())?;
        self.pending = Some(pending);
        Poll::Ready(Ok(accepted))
    }

    fn poll_flush(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        self.poll_pending(cx)
    }

    fn poll_shutdown(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<io::Result<()>> {
        ready!(self.poll_pending(cx))?;
        self.writer.take();
        Poll::Ready(Ok(()))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::{Arc, Mutex};
    use std::time::Duration;

    use rmcp::model::{EmptyResult, ServerJsonRpcMessage, ServerResult};
    use rmcp::transport::{Transport, async_rw::AsyncRwTransport};
    use tokio::io::AsyncWriteExt;

    struct GatedWriter {
        bytes: Arc<Mutex<Vec<u8>>>,
        flush: Option<(oneshot::Sender<()>, mpsc::Receiver<()>)>,
    }

    impl Write for GatedWriter {
        fn write(&mut self, bytes: &[u8]) -> io::Result<usize> {
            self.bytes.lock().unwrap().extend_from_slice(bytes);
            Ok(bytes.len())
        }

        fn flush(&mut self) -> io::Result<()> {
            if let Some((started, release)) = self.flush.take() {
                let _ = started.send(());
                release.recv().unwrap();
            }
            Ok(())
        }
    }

    struct GatedOutput {
        writer: GatedWriter,
        bytes: Arc<Mutex<Vec<u8>>>,
        flushing: oneshot::Receiver<()>,
        release: mpsc::Sender<()>,
    }

    fn gated_writer() -> GatedOutput {
        let bytes = Arc::new(Mutex::new(Vec::new()));
        let (started, flushing) = oneshot::channel();
        let (release, released) = mpsc::channel();
        GatedOutput {
            writer: GatedWriter {
                bytes: bytes.clone(),
                flush: Some((started, released)),
            },
            bytes,
            flushing,
            release,
        }
    }

    #[tokio::test]
    async fn transport_send_waits_for_physical_flush() {
        let GatedOutput {
            writer,
            bytes,
            flushing,
            release,
        } = gated_writer();
        let mut transport =
            AsyncRwTransport::new_server(tokio::io::empty(), Stdout::new(writer).unwrap());
        let send = tokio::spawn(transport.send(ServerJsonRpcMessage::response(
            ServerResult::EmptyResult(EmptyResult {}),
            rmcp::model::RequestId::Number(7),
        )));
        tokio::time::timeout(Duration::from_secs(2), flushing)
            .await
            .unwrap()
            .unwrap();
        assert!(
            !send.is_finished(),
            "send must wait for the actual stdout flush"
        );
        release.send(()).unwrap();
        send.await.unwrap().unwrap();
        transport.close().await.unwrap();
        let result: serde_json::Value = serde_json::from_slice(&bytes.lock().unwrap()).unwrap();
        assert_eq!(result["id"], 7);
    }

    #[tokio::test]
    async fn next_write_waits_for_ack_and_can_use_a_shorter_buffer() {
        let GatedOutput {
            writer,
            bytes,
            flushing,
            release,
        } = gated_writer();
        let mut writer = Stdout::new(writer).unwrap();
        writer.write_all(b"first message").await.unwrap();
        tokio::time::timeout(Duration::from_secs(2), flushing)
            .await
            .unwrap()
            .unwrap();
        let next = writer.write_all(b"x");
        tokio::pin!(next);
        assert!(futures_util::poll!(&mut next).is_pending());
        release.send(()).unwrap();
        next.await.unwrap();
        writer.flush().await.unwrap();
        assert_eq!(*bytes.lock().unwrap(), b"first messagex");
    }

    #[tokio::test]
    async fn large_message_handoff_uses_partial_writes_and_flushes_the_whole_message() {
        struct CountingWriter(Arc<Mutex<(usize, usize)>>);
        impl Write for CountingWriter {
            fn write(&mut self, bytes: &[u8]) -> io::Result<usize> {
                let mut counts = self.0.lock().unwrap();
                counts.0 += bytes.len();
                counts.1 = counts.1.max(bytes.len());
                Ok(bytes.len())
            }
            fn flush(&mut self) -> io::Result<()> {
                Ok(())
            }
        }

        let counts = Arc::new(Mutex::new((0, 0)));
        let mut output = Stdout::new(CountingWriter(counts.clone())).unwrap();
        let message = vec![b'x'; 1024 * 1024 + 17];
        output.write_all(&message).await.unwrap();
        output.shutdown().await.unwrap();
        let (written, largest) = *counts.lock().unwrap();
        assert_eq!(written, message.len());
        assert!(largest <= 64 * 1024);
    }

    #[tokio::test]
    async fn eof_drains_the_last_response_to_the_actual_writer() {
        struct Server;
        impl rmcp::ServerHandler for Server {}
        let (mut input, reader) = tokio::io::duplex(4096);
        let bytes = Arc::new(Mutex::new(Vec::new()));
        let writer = Stdout::new(GatedWriter {
            bytes: bytes.clone(),
            flush: None,
        })
        .unwrap();
        let running = rmcp::service::serve_directly(Server, (reader, writer), None);
        input
            .write_all(b"{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"ping\"}\n")
            .await
            .unwrap();
        input.shutdown().await.unwrap();
        tokio::time::timeout(Duration::from_secs(2), running.waiting())
            .await
            .unwrap()
            .unwrap();
        let result: serde_json::Value = serde_json::from_slice(&bytes.lock().unwrap()).unwrap();
        assert_eq!(result["id"], 8);
        assert_eq!(result["result"], serde_json::json!({}));
    }

    #[tokio::test]
    async fn worker_write_and_flush_errors_reach_the_caller() {
        struct FailingWriter {
            flush: bool,
        }
        impl Write for FailingWriter {
            fn write(&mut self, bytes: &[u8]) -> io::Result<usize> {
                if self.flush {
                    Ok(bytes.len())
                } else {
                    Err(io::Error::new(
                        io::ErrorKind::PermissionDenied,
                        "test write failure",
                    ))
                }
            }
            fn flush(&mut self) -> io::Result<()> {
                Err(io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    "test flush failure",
                ))
            }
        }
        for flush in [false, true] {
            let mut writer = Stdout::new(FailingWriter { flush }).unwrap();
            writer.write_all(b"message").await.unwrap();
            let error = writer.flush().await.unwrap_err();
            assert_eq!(error.kind(), io::ErrorKind::PermissionDenied);
            assert!(
                error
                    .to_string()
                    .contains(if flush { "flush" } else { "write" })
            );
        }
    }
}
