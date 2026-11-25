//! Deterministic barriers for MCP forward setup and cleanup cancellation tests.

use remote_exec_mux::write_message;
use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::message_codec;

use std::collections::{HashMap, HashSet};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};

use remote_exec_mux::{MuxHandle, MuxStream};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::{
    ForwardAccept, ForwardProtocol, ForwardRegister, ForwardRegisterAck, ForwardRemove,
    ForwardRemoveAck, ForwardRole,
};
use tokio::sync::{Mutex, Notify};
use tokio_util::sync::CancellationToken;

#[derive(Default)]
pub struct ForwardStub {
    registrations: Mutex<HashSet<(String, bool)>>,
    register_calls: AtomicUsize,
    connections: AtomicUsize,
    register_barrier: Mutex<Option<(usize, Arc<ForwardBarrier>)>>,
    remove_barrier: Mutex<Option<(bool, Arc<ForwardBarrier>)>>,
    removed: Mutex<HashSet<String>>,
    changed: Notify,
    suppress_udp_lane: AtomicBool,
    udp_lanes: Mutex<HashMap<String, CancellationToken>>,
    mux: Mutex<Option<MuxHandle>>,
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
    pub fn connected(&self) {
        self.connections.fetch_add(1, Ordering::Relaxed);
    }

    pub fn connection_count(&self) -> usize {
        self.connections.load(Ordering::Relaxed)
    }

    pub fn suppress_udp_lane(&self, suppress: bool) {
        self.suppress_udp_lane.store(suppress, Ordering::Release);
    }

    pub async fn end_udp_lanes(&self) {
        for (_, lane) in self.udp_lanes.lock().await.drain() {
            lane.cancel();
        }
    }

    pub async fn ping(&self) -> anyhow::Result<()> {
        let handle = self
            .mux
            .lock()
            .await
            .clone()
            .expect("stub has handled a forward request");
        handle.ping(std::time::Duration::from_secs(1)).await?;
        Ok(())
    }

    pub async fn pause_next_register(&self) -> Arc<ForwardBarrier> {
        self.pause_register_after(0).await
    }

    pub async fn pause_register_after(&self, preceding: usize) -> Arc<ForwardBarrier> {
        let barrier = ForwardBarrier::new();
        *self.register_barrier.lock().await = Some((preceding, barrier.clone()));
        barrier
    }

    pub async fn pause_next_remove(&self) -> Arc<ForwardBarrier> {
        self.pause_remove(false).await
    }

    pub async fn pause_removes(&self) -> Arc<ForwardBarrier> {
        self.pause_remove(true).await
    }

    async fn pause_remove(&self, repeat: bool) -> Arc<ForwardBarrier> {
        let barrier = ForwardBarrier::new();
        *self.remove_barrier.lock().await = Some((repeat, barrier.clone()));
        barrier
    }

    pub fn register_call_count(&self) -> usize {
        self.register_calls.load(Ordering::Acquire)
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
        mux: &MuxHandle,
        kind: MessageKind,
        body: &[u8],
    ) -> anyhow::Result<()> {
        *self.mux.lock().await = Some(mux.clone());
        match kind {
            MessageKind::ForwardRegister => {
                self.register_calls.fetch_add(1, Ordering::Release);
                let request: ForwardRegister =
                    message_codec::decode::<msg::ForwardRegister>(body, stream.protocol_minor())?;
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
                    let mut byte = [0u8; 1];
                    tokio::select! {
                        _ = barrier.pause(&request.forward_id) => {},
                        _ = tokio::io::AsyncReadExt::read(stream, &mut byte) => return Ok(()),
                    }
                }
                self.registrations.lock().await.insert((
                    request.forward_id.clone(),
                    request.role == ForwardRole::Connect,
                ));
                self.removed.lock().await.remove(&request.forward_id);
                write_message::<msg::ForwardRegisterAck>(
                    stream,
                    &ForwardRegisterAck {
                        forward_id: request.forward_id.clone(),
                        listen_endpoint: None,
                        error: None,
                    },
                )
                .await?;
                if request.role == ForwardRole::Listen
                    && request.protocol == ForwardProtocol::Udp
                    && !self.suppress_udp_lane.load(Ordering::Acquire)
                {
                    let cancel = CancellationToken::new();
                    if let Some(old) = self
                        .udp_lanes
                        .lock()
                        .await
                        .insert(request.forward_id.clone(), cancel.clone())
                    {
                        old.cancel();
                    }
                    let mux = mux.clone();
                    tokio::spawn(async move {
                        let opening = async {
                            let mut lane = mux.open_stream().await?;
                            write_message::<msg::ForwardAccept>(
                                &mut lane,
                                &ForwardAccept {
                                    forward_id: request.forward_id,
                                    stream_seq: 0,
                                    peer: String::new(),
                                },
                            )
                            .await?;
                            // Keep this healthy lane until remove/reset. No fake
                            // liveness event substitutes for a ForwardAccept.
                            let mut byte = [0u8; 1];
                            let _ = tokio::io::AsyncReadExt::read(&mut lane, &mut byte).await;
                            anyhow::Ok(())
                        };
                        tokio::select! { _ = cancel.cancelled() => {}, _ = opening => {} }
                    });
                }
            }
            MessageKind::ForwardRemove => {
                let request: ForwardRemove =
                    message_codec::decode::<msg::ForwardRemove>(body, stream.protocol_minor())?;
                let barrier = {
                    let mut pending = self.remove_barrier.lock().await;
                    if pending.as_ref().is_some_and(|(repeat, _)| *repeat) {
                        pending.as_ref().map(|(_, barrier)| barrier.clone())
                    } else {
                        pending.take().map(|(_, barrier)| barrier)
                    }
                };
                if let Some(barrier) = barrier {
                    barrier.pause(&request.forward_id).await;
                }
                if let Some(lane) = self.udp_lanes.lock().await.remove(&request.forward_id) {
                    lane.cancel();
                }
                self.registrations
                    .lock()
                    .await
                    .retain(|(id, _)| id != &request.forward_id);
                self.removed.lock().await.insert(request.forward_id.clone());
                self.changed.notify_waiters();
                write_message::<msg::ForwardRemoveAck>(
                    stream,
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
