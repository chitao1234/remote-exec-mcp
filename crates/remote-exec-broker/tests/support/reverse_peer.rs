//! A reverse listener that accepts registration, then sends an incompatible mux Hello.

use std::net::SocketAddr;
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};

use remote_exec_proto::handshake::{PREFACE_LEN, prefaced_body, protocol_preface};
use remote_exec_proto::id_tlv::value;
use remote_exec_proto::reverse::{
    MAX_REVERSE_REGISTRATION_BYTES, ReverseRegistration, ReverseRegistrationAck,
};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::task::{JoinHandle, JoinSet};

pub struct RejectingReversePeer {
    pub addr: SocketAddr,
    pub attempts: Arc<AtomicUsize>,
    task: JoinHandle<()>,
}

impl RejectingReversePeer {
    pub async fn spawn() -> Self {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let attempts = Arc::new(AtomicUsize::new(0));
        let counter = attempts.clone();
        let task = tokio::spawn(async move {
            let mut connections = JoinSet::new();
            loop {
                tokio::select! {
                    connection = listener.accept() => {
                        let Ok((stream, _)) = connection else { break };
                        if remote_exec_util::prevent_socket_inheritance(&stream).is_err() {
                            break;
                        }
                        counter.fetch_add(1, Ordering::SeqCst);
                        connections.spawn(async move {
                            let _ = tokio::time::timeout(
                                std::time::Duration::from_secs(5),
                                reject_mux_hello(stream),
                            ).await;
                        });
                    }
                    _ = connections.join_next(), if !connections.is_empty() => {}
                }
            }
        });
        Self {
            addr,
            attempts,
            task,
        }
    }
}

impl Drop for RejectingReversePeer {
    fn drop(&mut self) {
        self.task.abort();
    }
}

async fn reject_mux_hello(mut stream: TcpStream) -> anyhow::Result<()> {
    let mut magic = [0; PREFACE_LEN];
    stream.read_exact(&mut magic).await?;
    prefaced_body(&magic)?;
    let length = stream.read_u32().await? as usize;
    anyhow::ensure!(length <= MAX_REVERSE_REGISTRATION_BYTES);
    let mut registration = vec![0; length];
    stream.read_exact(&mut registration).await?;
    let _: ReverseRegistration = value::decode(&registration, 0)?;
    let ack = value::encode(
        &ReverseRegistrationAck {
            accepted: true,
            message: "accepted".into(),
        },
        0,
    )?;
    stream.write_all(&protocol_preface()).await?;
    stream.write_u32(ack.len() as u32).await?;
    stream.write_all(&ack).await?;
    stream.flush().await?;

    let (mux, _inbound, _) =
        remote_exec_mux::start_client(Box::new(stream), yamux::Config::default());
    let mut control = mux.open_stream().await?;
    remote_exec_mux::write_hello(
        &mut control,
        &remote_exec_proto::wire_contract::Hello {
            min_minor: u16::MAX,
            max_minor: u16::MAX,
            broker_id: "00000000-0000-4000-8000-0000000000b6".to_string(),
        },
    )
    .await?;
    let _ = remote_exec_mux::read_welcome(&mut control).await;
    Ok(())
}
