//! Deterministic barriers for MCP forward setup and cleanup cancellation tests.

use std::collections::HashSet;
use std::sync::Arc;

use remote_exec_mux::{MuxStream, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::{
    ForwardRegister, ForwardRegisterAck, ForwardRemove, ForwardRemoveAck, ForwardRole,
};
use tokio::sync::{Mutex, Notify};
use tokio_util::sync::CancellationToken;

#[derive(Default)]
pub struct ForwardStub {
    registrations: Mutex<HashSet<(String, bool)>>,
    register_barrier: Mutex<Option<(usize, Arc<ForwardBarrier>)>>,
    remove_barrier: Mutex<Option<Arc<ForwardBarrier>>>,
    removed: Mutex<HashSet<String>>,
    changed: Notify,
}

pub struct ForwardBarrier {
    entered: CancellationToken,
    released: CancellationToken,
    forward_id: Mutex<Option<String>>,
}

impl ForwardBarrier {
    fn new() -> Arc<Self> {
        Arc::new(Self {
            entered: CancellationToken::new(),
            released: CancellationToken::new(),
            forward_id: Mutex::new(None),
        })
    }

    async fn pause(&self, forward_id: &str) {
        *self.forward_id.lock().await = Some(forward_id.to_string());
        self.entered.cancel();
        self.released.cancelled().await;
    }

    pub async fn entered(&self) {
        self.entered.cancelled().await;
    }

    pub async fn forward_id(&self) -> String {
        self.entered().await;
        self.forward_id.lock().await.clone().unwrap()
    }

    pub fn release(&self) {
        self.released.cancel();
    }
}

impl ForwardStub {
    pub async fn pause_next_register(&self) -> Arc<ForwardBarrier> {
        self.pause_register_after(0).await
    }

    pub async fn pause_register_after(&self, preceding: usize) -> Arc<ForwardBarrier> {
        let barrier = ForwardBarrier::new();
        *self.register_barrier.lock().await = Some((preceding, barrier.clone()));
        barrier
    }

    pub async fn pause_next_remove(&self) -> Arc<ForwardBarrier> {
        let barrier = ForwardBarrier::new();
        *self.remove_barrier.lock().await = Some(barrier.clone());
        barrier
    }

    pub async fn registration_count(&self) -> usize {
        self.registrations.lock().await.len()
    }

    pub async fn wait_removed(&self, forward_id: &str) {
        loop {
            let changed = self.changed.notified();
            tokio::pin!(changed);
            changed.as_mut().enable();
            if self.removed.lock().await.contains(forward_id) {
                return;
            }
            changed.await;
        }
    }

    pub async fn handle(
        &self,
        stream: &mut MuxStream,
        kind: MessageKind,
        body: &[u8],
    ) -> anyhow::Result<()> {
        match kind {
            MessageKind::ForwardRegister => {
                let request: ForwardRegister = serde_json::from_slice(body)?;
                let barrier = {
                    let mut pending = self.register_barrier.lock().await;
                    match &mut *pending {
                        Some((0, _)) => pending.take().map(|(_, barrier)| barrier),
                        Some((preceding, _)) => {
                            *preceding -= 1;
                            None
                        }
                        None => None,
                    }
                };
                if let Some(barrier) = barrier {
                    barrier.pause(&request.forward_id).await;
                }
                self.registrations.lock().await.insert((
                    request.forward_id.clone(),
                    request.role == ForwardRole::Connect,
                ));
                self.removed.lock().await.remove(&request.forward_id);
                write_json(
                    stream,
                    MessageKind::ForwardRegisterAck,
                    &ForwardRegisterAck {
                        forward_id: request.forward_id,
                        listen_endpoint: None,
                        error: None,
                    },
                )
                .await?;
            }
            MessageKind::ForwardRemove => {
                let request: ForwardRemove = serde_json::from_slice(body)?;
                let barrier = self.remove_barrier.lock().await.take();
                if let Some(barrier) = barrier {
                    barrier.pause(&request.forward_id).await;
                }
                self.registrations
                    .lock()
                    .await
                    .retain(|(id, _)| id != &request.forward_id);
                self.removed.lock().await.insert(request.forward_id.clone());
                self.changed.notify_waiters();
                write_json(
                    stream,
                    MessageKind::ForwardRemoveAck,
                    &ForwardRemoveAck {
                        forward_id: request.forward_id,
                    },
                )
                .await?;
            }
            MessageKind::ForwardDial => {
                // Act as an echo destination after the already-consumed
                // dial preface. This preserves UDP frames and TCP bytes
                // without inventing another forwarding protocol decoder.
                let (mut reader, mut writer) = tokio::io::split(stream);
                tokio::io::copy(&mut reader, &mut writer).await?;
            }
            _ => unreachable!("forward stub received unrelated message"),
        }
        Ok(())
    }
}
