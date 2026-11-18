//! Shared forwarding probes. Every operation has one deadline covering connect,
//! writes, reads and retries; a silent peer cannot strand a test inside a probe.

use std::future::Future;
use std::io;
use std::time::Duration;

use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream, UdpSocket};

use super::test_helpers::within;

pub const IO_TIMEOUT: Duration = Duration::from_secs(10);
pub const RECOVERY_TIMEOUT: Duration = Duration::from_secs(20);
const RETRY_INTERVAL: Duration = Duration::from_millis(25);
const PROBE_TIMEOUT: Duration = Duration::from_secs(1);

async fn exchange(stream: &mut TcpStream, payload: &[u8]) -> io::Result<()> {
    stream.write_all(payload).await?;
    let mut echoed = vec![0; payload.len()];
    stream.read_exact(&mut echoed).await?;
    assert_eq!(echoed, payload, "forward corrupted the TCP payload");
    Ok(())
}

pub async fn tcp_echo(stream: &mut TcpStream, payload: &[u8]) {
    within(
        IO_TIMEOUT,
        "TCP forward exchange",
        exchange(stream, payload),
    )
    .await
    .expect("TCP forward exchange failed");
}

pub async fn connect_tcp_echo(endpoint: &str, payload: &[u8]) -> TcpStream {
    within(IO_TIMEOUT, &format!("TCP forward at {endpoint}"), async {
        let mut stream = TcpStream::connect(endpoint).await?;
        exchange(&mut stream, payload).await?;
        Ok::<_, io::Error>(stream)
    })
    .await
    .expect("TCP forward connection/exchange failed")
}

pub async fn wait_tcp_echo(endpoint: &str, payload: &[u8]) -> TcpStream {
    retry_io(
        RECOVERY_TIMEOUT,
        &format!("TCP forward recovery at {endpoint}"),
        || async {
            let mut stream = TcpStream::connect(endpoint).await?;
            exchange(&mut stream, payload).await?;
            Ok(stream)
        },
    )
    .await
    .expect("TCP forward did not recover")
}

pub async fn udp_echo(socket: &UdpSocket, endpoint: &str, payload: &[u8]) {
    within(IO_TIMEOUT, "UDP forward exchange", async {
        socket.send_to(payload, endpoint).await?;
        let mut echoed = vec![0; 65_536];
        let size = socket.recv(&mut echoed).await?;
        assert_eq!(
            &echoed[..size],
            payload,
            "forward corrupted the UDP payload"
        );
        Ok::<_, io::Error>(())
    })
    .await
    .expect("UDP forward exchange failed");
}

pub async fn wait_udp_echo(socket: &UdpSocket, endpoint: &str, payload: &[u8]) {
    retry_io(
        RECOVERY_TIMEOUT,
        &format!("UDP forward recovery at {endpoint}"),
        || async {
            socket.send_to(payload, endpoint).await?;
            let mut echoed = vec![0; 65_536];
            loop {
                let size = socket.recv(&mut echoed).await?;
                // A reply from an earlier retry can arrive late. Only the
                // current marker establishes that the recovered lane relays.
                if &echoed[..size] == payload {
                    return Ok(());
                }
            }
        },
    )
    .await
    .expect("UDP forward did not recover");
}

pub async fn wait_for_value<T, F, Fut>(
    timeout: Duration,
    context: &str,
    mut probe: F,
    ready: impl Fn(&T) -> bool,
) -> T
where
    F: FnMut() -> Fut,
    Fut: Future<Output = T>,
{
    within(timeout, context, async {
        loop {
            let value = probe().await;
            if ready(&value) {
                return value;
            }
            tokio::time::sleep(RETRY_INTERVAL).await;
        }
    })
    .await
}

pub async fn wait_listener_released(endpoint: &str) -> TcpListener {
    retry_io(
        IO_TIMEOUT,
        &format!("listener release at {endpoint}"),
        || TcpListener::bind(endpoint),
    )
    .await
    .expect("forward listener was not released")
}

pub(crate) async fn retry_io<T, F, Fut>(
    timeout: Duration,
    context: &str,
    mut probe: F,
) -> io::Result<T>
where
    F: FnMut() -> Fut,
    Fut: Future<Output = io::Result<T>>,
{
    let deadline = tokio::time::Instant::now() + timeout;
    let mut last = "probe did not complete".to_string();
    loop {
        let attempt_deadline = deadline.min(tokio::time::Instant::now() + PROBE_TIMEOUT);
        match tokio::time::timeout_at(attempt_deadline, probe()).await {
            Ok(Ok(value)) => return Ok(value),
            Ok(Err(error)) => last = error.to_string(),
            Err(_) => {}
        }
        if tokio::time::Instant::now() >= deadline {
            return Err(io::Error::new(
                io::ErrorKind::TimedOut,
                format!("{context} exceeded {timeout:?}; last={last}"),
            ));
        }
        tokio::time::sleep_until(deadline.min(tokio::time::Instant::now() + RETRY_INTERVAL)).await;
    }
}
