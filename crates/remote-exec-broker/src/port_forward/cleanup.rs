//! Remote release runs inside the forward owner after the relay stops.

use std::sync::Arc;
use std::time::Duration;

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::port_forward::ForwardId;
use remote_exec_proto::rpc::RpcErrorCode;
use tokio::time::{Instant, sleep, timeout_at};

use crate::daemon_client::{DaemonClientError, DaemonIdentityDirectory, DaemonInstance};
use crate::daemon_link::DaemonLink;

const RETRY_DELAY: Duration = Duration::from_millis(500);

pub(super) enum CleanupSource {
    Remote(DaemonIdentityDirectory),
    Local(Arc<DaemonLink>),
}

impl CleanupSource {
    pub(super) async fn remove(
        self,
        instance: &DaemonInstance,
        id: &ForwardId,
        deadline: Instant,
    ) -> Result<(), DomainError> {
        let release = async {
            match self {
                Self::Remote(directory) => {
                    let mut changes = directory.subscribe();
                    loop {
                        let snapshot = directory.connection(&instance.daemon_id);
                        let current = snapshot.last_info.as_deref().map(DaemonInstance::from);
                        if current
                            .as_ref()
                            .is_some_and(|current| instance.superseded_by(current))
                        {
                            return Ok(());
                        }
                        if let Some(link) = snapshot
                            .link
                            .filter(|link| current.as_ref() == Some(instance) && !link.is_closed())
                        {
                            if try_remove(&link, id).await? {
                                return Ok(());
                            }
                            drop(link);
                            sleep(RETRY_DELAY).await;
                            continue;
                        }
                        if changes.changed().await.is_err() {
                            return Err("daemon identity directory closed".into());
                        }
                    }
                }
                Self::Local(link) => loop {
                    if link.is_closed() {
                        return Err("local daemon connection closed".into());
                    }
                    if try_remove(&link, id).await? {
                        return Ok(());
                    }
                    sleep(RETRY_DELAY).await;
                },
            }
        };
        let failure: String = if Instant::now() >= deadline {
            "forward close deadline elapsed".into()
        } else {
            match timeout_at(deadline, release).await {
                Ok(Ok(())) => return Ok(()),
                Ok(Err(error)) => error,
                Err(_) => "forward close deadline elapsed".into(),
            }
        };
        Err(DomainError::new(
            RpcErrorCode::ForwardCleanupUnconfirmed,
            format!("remote forward removal unconfirmed: {failure}"),
        )
        .with_instance_id(&instance.instance_id)
        .with_extension(
            "daemon_id",
            remote_exec_proto::id_tlv::extensions::ExtensionValue::string(
                instance.daemon_id.clone(),
            ),
        ))
    }
}

async fn try_remove(link: &DaemonLink, id: &ForwardId) -> Result<bool, String> {
    let Err(error) = link.remove_forward_cleanup(id.as_str()).await else {
        return Ok(true);
    };
    let retryable = match &error {
        DaemonClientError::RequestTimeout(_)
        | DaemonClientError::Transport(_)
        | DaemonClientError::Decode(_) => true,
        DaemonClientError::Rpc { error } => error.retryable,
        _ => false,
    };
    if !retryable {
        return Err(error.to_string());
    }
    tracing::debug!(forward_id = %id, %error, "retrying remote forward removal");
    Ok(false)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::daemon_link::health_tests::{peer_link, peer_link_as};
    use remote_exec_mux::{read_frame, write_message};
    use remote_exec_proto::generated::{contract::MessageKind, messages::message as msg};
    use remote_exec_proto::wire_contract::ForwardRemoveAck;
    use remote_exec_test_support::test_helpers::within;

    async fn acknowledge(stream: &mut remote_exec_mux::MuxStream, id: &str) {
        write_message::<msg::ForwardRemoveAck>(
            stream,
            &ForwardRemoveAck {
                forward_id: id.into(),
            },
        )
        .await
        .unwrap();
    }

    #[tokio::test]
    async fn malformed_ack_is_retried_without_pinning_the_link() {
        within(Duration::from_secs(5), "remove retry", async {
            let (link, _peer, mut inbound, _gate) = peer_link().await;
            let instance = DaemonInstance::from(link.info());
            let release = tokio::spawn({
                let link = link.clone();
                async move {
                    CleanupSource::Local(link)
                        .remove(
                            &instance,
                            &ForwardId::new("retry"),
                            Instant::now() + Duration::from_secs(4),
                        )
                        .await
                }
            });
            let mut first = inbound.recv().await.unwrap();
            assert_eq!(
                read_frame(&mut first).await.unwrap().0,
                MessageKind::ForwardRemove
            );
            assert!(link.is_idle());
            acknowledge(&mut first, "wrong-id").await;
            let mut retry = inbound.recv().await.unwrap();
            assert_eq!(
                read_frame(&mut retry).await.unwrap().0,
                MessageKind::ForwardRemove
            );
            acknowledge(&mut retry, "retry").await;
            release.await.unwrap().unwrap();
        })
        .await;
    }

    #[tokio::test(start_paused = true)]
    async fn reconnect_and_remove_share_one_close_deadline() {
        let (link, _peer, mut inbound, _gate) = peer_link().await;
        let instance = DaemonInstance::from(link.info());
        let directory = DaemonIdentityDirectory::default();
        let target = directory.target("test");
        let deadline = Instant::now() + Duration::from_secs(30);
        let release = tokio::spawn(async move {
            CleanupSource::Remote(directory)
                .remove(&instance, &ForwardId::new("late"), deadline)
                .await
        });
        tokio::time::advance(Duration::from_secs(25)).await;
        target.bind_local(link).unwrap();
        let mut stream = inbound.recv().await.unwrap();
        assert_eq!(
            read_frame(&mut stream).await.unwrap().0,
            MessageKind::ForwardRemove
        );
        tokio::time::advance(Duration::from_secs(5)).await;
        let error = release.await.unwrap().unwrap_err();
        assert_eq!(
            error.code.as_str(),
            RpcErrorCode::ForwardCleanupUnconfirmed.wire_value()
        );
        assert!(Instant::now() < deadline + Duration::from_secs(1));
        stream.abort_handle().closed().await;
    }

    #[tokio::test]
    async fn cleanup_follows_the_original_identity_after_target_rebinding() {
        within(Duration::from_secs(5), "cleanup identity rebind", async {
            let (original, _peer, mut inbound, _gate) = peer_link().await;
            let (foreign, _foreign_peer, mut foreign_inbound, _foreign_gate) =
                peer_link_as("other-daemon", true).await;
            let instance = DaemonInstance::from(original.info());
            let directory = DaemonIdentityDirectory::default();
            let first = directory.target("first");
            let second = directory.target("second");
            first.bind_local(foreign).unwrap();
            let release = tokio::spawn(async move {
                CleanupSource::Remote(directory)
                    .remove(
                        &instance,
                        &ForwardId::new("moved"),
                        Instant::now() + Duration::from_secs(4),
                    )
                    .await
            });
            second.bind_local(original).unwrap();
            let mut stream = inbound.recv().await.unwrap();
            assert_eq!(
                read_frame(&mut stream).await.unwrap().0,
                MessageKind::ForwardRemove
            );
            acknowledge(&mut stream, "moved").await;
            release.await.unwrap().unwrap();
            assert!(matches!(
                foreign_inbound.try_recv(),
                Err(tokio::sync::mpsc::error::TryRecvError::Empty)
            ));
        })
        .await;
    }
}
