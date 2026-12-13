use std::io::{self, IsTerminal, Read};
use std::time::Duration;

use remote_exec_proto::rpc::ExecPtySize;
use rmcp::{RoleClient, service::Peer};
use tokio::sync::mpsc;

use crate::exec_streaming::{INPUT_BYTES, Input, send_input};

pub(crate) async fn detach() -> io::Result<()> {
    platform::detach().await
}

const INPUT_DELAY: Duration = Duration::from_millis(5);
// Leave room for UTF-8 replacement of malformed redirected input.
const READ_BYTES: usize = 2048;

pub(crate) struct Terminal {
    raw: Option<platform::RawTerminal>,
    interactive: bool,
    attachment_token: String,
}

impl Terminal {
    pub(crate) fn new(pty: bool, attachment_token: String) -> io::Result<Self> {
        let interactive = io::stdin().is_terminal();
        let raw = if pty {
            Some(platform::RawTerminal::new(interactive)?)
        } else {
            None
        };
        Ok(Self {
            raw,
            interactive,
            attachment_token,
        })
    }

    pub(crate) async fn input(
        &self,
        peer: &Peer<RoleClient>,
        session_id: &str,
    ) -> anyhow::Result<()> {
        let mut input = stdin_chunks()?;
        if self.raw.is_some() {
            pty_input(
                peer,
                session_id,
                &self.attachment_token,
                self.interactive,
                &mut input,
            )
            .await
        } else {
            line_input(peer, session_id, &self.attachment_token, &mut input).await
        }
    }
}

// A CLI invocation owns stdin until process exit. A blocked console or pipe
// read must not keep the Tokio runtime alive after the remote command exits.
fn stdin_chunks() -> io::Result<mpsc::Receiver<io::Result<Vec<u8>>>> {
    let (tx, rx) = mpsc::channel(2);
    std::thread::Builder::new()
        .name("exec-stdin".into())
        .spawn(move || {
            let mut stdin = io::stdin().lock();
            let mut buffer = [0; READ_BYTES];
            loop {
                let chunk = match stdin.read(&mut buffer) {
                    Ok(0) => break,
                    Ok(len) => Ok(buffer[..len].to_vec()),
                    Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
                    Err(error) => {
                        let _ = tx.blocking_send(Err(error));
                        break;
                    }
                };
                if tx.blocking_send(chunk).is_err() {
                    break;
                }
            }
        })?;
    Ok(rx)
}

async fn pty_input(
    peer: &Peer<RoleClient>,
    session_id: &str,
    attachment_token: &str,
    interactive: bool,
    input: &mut mpsc::Receiver<io::Result<Vec<u8>>>,
) -> anyhow::Result<()> {
    let mut resize = platform::Resize::new(interactive)?;
    let mut size = interactive.then(platform::size).flatten();
    if let Some(size) = size {
        write(
            peer,
            session_id,
            attachment_token,
            String::new(),
            Some(size),
        )
        .await;
    }
    let mut bytes = Vec::with_capacity(READ_BYTES);
    let mut deadline = None;
    let mut eof = false;
    loop {
        tokio::select! {
            biased;
            _ = async { tokio::time::sleep_until(deadline.unwrap()).await }, if deadline.is_some() => {
                flush_pty(peer, session_id, attachment_token, &mut bytes, false).await;
                deadline = None;
            }
            chunk = input.recv(), if !eof => match chunk {
                Some(chunk) => {
                    let chunk = chunk?;
                    let immediate = chunk.len() == READ_BYTES || chunk.contains(&3);
                    if bytes.len() + chunk.len() > READ_BYTES {
                        flush_pty(peer, session_id, attachment_token, &mut bytes, false).await;
                        deadline = None;
                    }
                    if !chunk.is_empty() {
                        bytes.extend_from_slice(&chunk);
                        deadline.get_or_insert(tokio::time::Instant::now() + INPUT_DELAY);
                    }
                    if immediate || bytes.len() >= READ_BYTES {
                        flush_pty(peer, session_id, attachment_token, &mut bytes, false).await;
                        deadline = None;
                    }
                }
                None => {
                    flush_pty(peer, session_id, attachment_token, &mut bytes, true).await;
                    deadline = None;
                    eof = true;
                }
            },
            _ = resize.changed() => {
                let next = platform::size();
                if let Some(next) = next.filter(|next| Some(*next) != size) {
                    write(peer, session_id, attachment_token, String::new(), Some(next)).await;
                    size = Some(next);
                }
            }
        }
    }
}

async fn flush_pty(
    peer: &Peer<RoleClient>,
    session_id: &str,
    attachment_token: &str,
    bytes: &mut Vec<u8>,
    eof: bool,
) {
    let end = if eof {
        bytes.len()
    } else {
        complete_utf8_prefix(bytes)
    };
    if end > 0 {
        let chars = String::from_utf8_lossy(&bytes[..end]).into_owned();
        bytes.drain(..end);
        write(peer, session_id, attachment_token, chars, None).await;
    }
}

fn complete_utf8_prefix(mut bytes: &[u8]) -> usize {
    let total = bytes.len();
    while let Err(error) = std::str::from_utf8(bytes) {
        match error.error_len() {
            Some(len) => bytes = &bytes[error.valid_up_to() + len..],
            None => return total - (bytes.len() - error.valid_up_to()),
        }
    }
    total
}

async fn line_input(
    peer: &Peer<RoleClient>,
    session_id: &str,
    attachment_token: &str,
    input: &mut mpsc::Receiver<io::Result<Vec<u8>>>,
) -> anyhow::Result<()> {
    let mut interrupt = platform::Interrupt::new()?;
    let mut line = Vec::new();
    let mut overlong = false;
    let mut eof = false;
    loop {
        tokio::select! {
            _ = interrupt.recv() => {
                line.clear();
                overlong = false;
                write(peer, session_id, attachment_token, "\x03".into(), None).await;
            }
            chunk = input.recv(), if !eof => {
                let Some(chunk) = chunk else {
                    write_line(peer, session_id, attachment_token, &line, overlong).await;
                    eof = true;
                    continue;
                };
                for byte in chunk? {
                    if byte == b'\n' {
                        write_line(peer, session_id, attachment_token, &line, overlong).await;
                        line.clear();
                        overlong = false;
                    } else if line.len() < INPUT_BYTES {
                        line.push(byte);
                    } else {
                        overlong = true;
                    }
                }
            }
        }
    }
}

async fn write_line(
    peer: &Peer<RoleClient>,
    session_id: &str,
    attachment_token: &str,
    line: &[u8],
    overlong: bool,
) {
    let line = line.strip_suffix(b"\r").unwrap_or(line);
    if line.is_empty() && !overlong {
        return;
    }
    if let Ok(chars) = std::str::from_utf8(line) {
        if !overlong && crate::state::is_non_pty_interrupt_command(chars) {
            write(peer, session_id, attachment_token, chars.to_owned(), None).await;
            return;
        }
    }
    eprintln!("This session accepts only Ctrl+C, Ctrl-C or ^C.");
}

async fn write(
    peer: &Peer<RoleClient>,
    session_id: &str,
    attachment_token: &str,
    chars: String,
    size: Option<ExecPtySize>,
) {
    match send_input(
        peer,
        Input {
            session_id: session_id.to_owned(),
            attachment_token: attachment_token.to_owned(),
            chars,
            size,
        },
    )
    .await
    {
        Ok(warnings) => {
            for warning in warnings {
                eprintln!("{}", warning.message);
            }
        }
        Err(error) => eprintln!("Exec input: {error}"),
    }
}

#[cfg(unix)]
#[path = "terminal/unix.rs"]
mod platform;
#[cfg(windows)]
#[path = "terminal/windows.rs"]
mod platform;
