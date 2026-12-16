//! Shared TCP proxy that fronts a real daemon and can drop its live streams on
//! demand, used by broker integration tests to exercise reconnect behavior
//! against real (Rust or C++) daemons.

use std::sync::Arc;

use tokio::io::AsyncWriteExt;
use tokio::net::TcpListener;
use tokio::sync::{Mutex, oneshot};
use tokio::task::JoinHandle;

/// Behavioral options for [`TunnelDropProxy`].
#[derive(Debug, Clone, Copy)]
pub struct TunnelDropProxyOptions {
    /// Prefix used in panic messages from proxy background tasks.
    pub panic_context: &'static str,
}

/// A TCP proxy in front of a daemon that lets tests force-close the daemon side
/// of a connection while leaving the daemon alive.
pub struct TunnelDropProxy {
    pub listen_addr: std::net::SocketAddr,
    pub daemon_addr: Arc<Mutex<std::net::SocketAddr>>,
    pub active_connections: Arc<Mutex<Vec<oneshot::Sender<()>>>>,
    pub background_tasks: Arc<Mutex<Vec<JoinHandle<()>>>>,
    pub shutdown: Option<oneshot::Sender<()>>,
    pub handle: Option<JoinHandle<()>>,
}

impl TunnelDropProxy {
    pub async fn spawn(daemon_addr: std::net::SocketAddr, options: TunnelDropProxyOptions) -> Self {
        Self::spawn_on("127.0.0.1:0".parse().unwrap(), daemon_addr, options).await
    }

    /// Spawn on a specific listen address, allowing a stopped proxy to be
    /// replaced on the same port.
    pub async fn spawn_on(
        listen_addr: std::net::SocketAddr,
        daemon_addr: std::net::SocketAddr,
        options: TunnelDropProxyOptions,
    ) -> Self {
        Self::try_spawn_on(listen_addr, daemon_addr, options)
            .await
            .expect("bind tunnel drop proxy")
    }

    pub async fn try_spawn_on(
        listen_addr: std::net::SocketAddr,
        daemon_addr: std::net::SocketAddr,
        options: TunnelDropProxyOptions,
    ) -> std::io::Result<Self> {
        let listener = bind_reusable_result(listen_addr)?;
        Ok(Self::spawn_on_listener(listener, daemon_addr, options).await)
    }

    /// Start relaying a listener that the test has kept reserved, without a
    /// bind/drop/rebind window before its backend is ready.
    pub async fn spawn_on_listener(
        listener: TcpListener,
        daemon_addr: std::net::SocketAddr,
        options: TunnelDropProxyOptions,
    ) -> Self {
        let listen_addr = listener.local_addr().expect("bound proxy listener address");
        let daemon_addr = Arc::new(Mutex::new(daemon_addr));
        let active_connections = Arc::new(Mutex::new(Vec::new()));
        let background_tasks = Arc::new(Mutex::new(Vec::new()));
        let (shutdown_tx, mut shutdown_rx) = oneshot::channel();
        let daemon_addr_task = daemon_addr.clone();
        let active_connections_task = active_connections.clone();
        let background_tasks_accept = background_tasks.clone();
        let handle = tokio::spawn(async move {
            loop {
                tokio::select! {
                    _ = &mut shutdown_rx => {
                        break;
                    }
                    accepted = listener.accept() => {
                        let (stream, _) = match accepted {
                            Ok(value) => value,
                            Err(_) => break,
                        };
                        if remote_exec_util::prevent_socket_inheritance(&stream).is_err() {
                            break;
                        }
                        let daemon_addr = daemon_addr_task.clone();
                        let active_connections = active_connections_task.clone();
                        let connection_handle = tokio::spawn(async move {
                            let daemon_addr = *daemon_addr.lock().await;
                            if let Err(err) =
                                proxy_connection(stream, daemon_addr, active_connections)
                            .await
                            {
                                if is_expected_proxy_teardown_error(&err) {
                                    return;
                                }
                                panic!("{} connection failed: {err}", options.panic_context);
                            }
                        });
                        background_tasks_accept.lock().await.push(connection_handle);
                    }
                }
            }
        });

        Self {
            listen_addr,
            daemon_addr,
            active_connections,
            background_tasks,
            shutdown: Some(shutdown_tx),
            handle: Some(handle),
        }
    }

    pub async fn set_daemon_addr(&self, addr: std::net::SocketAddr) {
        *self.daemon_addr.lock().await = addr;
    }

    /// Drop every proxied connection without stopping the proxy.
    pub async fn drop_connections(&self) {
        let mut connections = self.active_connections.lock().await;
        for shutdown in connections.drain(..) {
            let _ = shutdown.send(());
        }
    }

    pub async fn assert_no_task_panics(&self) {
        assert_no_background_task_panics(&self.background_tasks, "tunnel-drop proxy task panicked")
            .await;
    }

    pub fn stop(&mut self) {
        if let Some(shutdown) = self.shutdown.take() {
            let _ = shutdown.send(());
        }
        if let Some(handle) = self.handle.take() {
            handle.abort();
        }
        if let Ok(mut tasks) = self.background_tasks.try_lock() {
            for handle in tasks.drain(..) {
                handle.abort();
            }
        }
    }
}

/// Awaits all finished background task handles, panicking with `context` if
/// any of them panicked, and leaves still-running tasks registered for later.
pub async fn assert_no_background_task_panics(
    tasks: &Mutex<Vec<JoinHandle<()>>>,
    context: &'static str,
) {
    let finished = {
        let mut tasks = tasks.lock().await;
        let mut finished = Vec::new();
        let mut pending = Vec::with_capacity(tasks.len());
        for handle in tasks.drain(..) {
            if handle.is_finished() {
                finished.push(handle);
            } else {
                pending.push(handle);
            }
        }
        *tasks = pending;
        finished
    };

    for handle in finished {
        handle.await.expect(context);
    }
}

fn bind_reusable_result(addr: std::net::SocketAddr) -> std::io::Result<TcpListener> {
    let socket = match addr {
        std::net::SocketAddr::V4(_) => tokio::net::TcpSocket::new_v4()?,
        std::net::SocketAddr::V6(_) => tokio::net::TcpSocket::new_v6()?,
    };
    socket.set_reuseaddr(true)?;
    socket.bind(addr)?;
    socket.listen(1024)
}

async fn proxy_connection(
    client_stream: tokio::net::TcpStream,
    daemon_addr: std::net::SocketAddr,
    active_connections: Arc<Mutex<Vec<oneshot::Sender<()>>>>,
) -> std::io::Result<()> {
    let backend_stream = tokio::net::TcpStream::connect(daemon_addr).await?;
    let (drop_tx, drop_rx) = oneshot::channel();
    active_connections.lock().await.push(drop_tx);
    proxy_plain_streams(client_stream, backend_stream, drop_rx).await
}

async fn proxy_plain_streams(
    mut client_stream: tokio::net::TcpStream,
    mut backend_stream: tokio::net::TcpStream,
    mut drop_rx: oneshot::Receiver<()>,
) -> std::io::Result<()> {
    tokio::select! {
        result = tokio::io::copy_bidirectional(&mut client_stream, &mut backend_stream) => {
            let _ = result?;
        }
        _ = &mut drop_rx => {
            let _ = client_stream.shutdown().await;
            let _ = backend_stream.shutdown().await;
        }
    }
    Ok(())
}

pub fn is_expected_proxy_teardown_error(err: &std::io::Error) -> bool {
    matches!(
        err.kind(),
        std::io::ErrorKind::ConnectionAborted
            | std::io::ErrorKind::ConnectionRefused
            | std::io::ErrorKind::ConnectionReset
            | std::io::ErrorKind::BrokenPipe
            | std::io::ErrorKind::NotConnected
            | std::io::ErrorKind::UnexpectedEof
    ) || matches!(err.raw_os_error(), Some(10053 | 10054 | 10061))
}
