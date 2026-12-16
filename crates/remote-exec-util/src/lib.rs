use std::io::IsTerminal;

use tracing_subscriber::EnvFilter;

mod process_error_mode;
pub mod reconnect_log;
pub mod shutdown;
pub mod toml_config;

pub use process_error_mode::init_process_error_mode;

/// Prevent accepted Windows sockets from being inherited by child processes.
#[cfg(windows)]
pub fn prevent_socket_inheritance(
    socket: &impl std::os::windows::io::AsRawSocket,
) -> std::io::Result<()> {
    use windows_sys::Win32::Foundation::{HANDLE, HANDLE_FLAG_INHERIT, SetHandleInformation};

    let socket = socket.as_raw_socket() as HANDLE;
    if unsafe { SetHandleInformation(socket, HANDLE_FLAG_INHERIT, 0) } == 0 {
        return Err(std::io::Error::last_os_error());
    }
    Ok(())
}

/// POSIX sockets are close-on-exec when created by Tokio.
#[cfg(not(windows))]
pub fn prevent_socket_inheritance<T>(_socket: &T) -> std::io::Result<()> {
    Ok(())
}

/// Open an outbound TCP socket without letting Windows subprocesses inherit it.
pub async fn connect_tcp(
    address: impl tokio::net::ToSocketAddrs,
) -> std::io::Result<tokio::net::TcpStream> {
    #[cfg(not(windows))]
    return tokio::net::TcpStream::connect(address).await;

    #[cfg(windows)]
    {
        use tokio::net::TcpSocket;

        // TcpSocket uses socket2's WSA_FLAG_NO_HANDLE_INHERIT. Mio's direct
        // TcpStream::connect creates an inheritable socket on Windows.
        let mut last_error = None;
        for address in tokio::net::lookup_host(address).await? {
            let socket = if address.is_ipv4() {
                TcpSocket::new_v4()
            } else {
                TcpSocket::new_v6()
            };
            let result = match socket {
                Ok(socket) => socket.connect(address).await,
                Err(error) => Err(error),
            };
            match result {
                Ok(stream) => {
                    prevent_socket_inheritance(&stream)?;
                    return Ok(stream);
                }
                Err(error) => last_error = Some(error),
            }
        }
        Err(last_error.unwrap_or_else(|| {
            std::io::Error::new(
                std::io::ErrorKind::InvalidInput,
                "could not resolve to any addresses",
            )
        }))
    }
}

/// Preserve the payload at an existing task's unwind boundary.
pub fn panic_message(payload: &(dyn std::any::Any + Send)) -> &str {
    if let Some(message) = payload.downcast_ref::<String>() {
        message
    } else if let Some(message) = payload.downcast_ref::<&str>() {
        message
    } else {
        "unknown panic payload"
    }
}

pub fn init_compact_stderr_logging(log_env: &str, default_filter: &str) {
    let env_filter = EnvFilter::try_from_env(log_env)
        .or_else(|_| EnvFilter::try_from_default_env())
        .unwrap_or_else(|_| EnvFilter::new(default_filter));

    tracing_subscriber::fmt()
        .with_env_filter(env_filter)
        .with_writer(std::io::stderr)
        .with_ansi(stderr_supports_ansi())
        .with_target(true)
        .compact()
        .init();
}

fn stderr_supports_ansi() -> bool {
    std::io::stderr().is_terminal() && enable_windows_virtual_terminal_processing()
}

#[cfg(not(windows))]
fn enable_windows_virtual_terminal_processing() -> bool {
    true
}

#[cfg(windows)]
fn enable_windows_virtual_terminal_processing() -> bool {
    use std::os::windows::io::AsRawHandle;
    use windows_sys::Win32::System::Console::{
        ENABLE_VIRTUAL_TERMINAL_PROCESSING, GetConsoleMode, SetConsoleMode,
    };

    let stderr = std::io::stderr();
    let handle = stderr.as_raw_handle();
    let mut mode = 0;

    unsafe {
        if GetConsoleMode(handle, &mut mode) == 0 {
            return false;
        }

        SetConsoleMode(handle, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0
    }
}

pub fn preview_text(raw: &str, limit: usize) -> String {
    let mut preview = raw.chars().take(limit).collect::<String>();
    if raw.chars().count() > limit {
        preview.push_str("...");
    }
    preview
}

#[cfg(test)]
mod tests {
    use super::preview_text;

    #[test]
    fn preview_text_keeps_short_input() {
        assert_eq!(preview_text("hello", 8), "hello");
    }

    #[test]
    fn preview_text_appends_marker_when_truncated() {
        assert_eq!(preview_text("hello world", 5), "hello...");
    }
}
