use std::time::Duration;

use remote_exec_daemon::config::{DaemonConnectionMode, ProcessEnvironment, PtyMode};
use remote_exec_proto::handshake::{PREFACE_LEN, protocol_preface};
use remote_exec_proto::id_tlv::value;
use remote_exec_proto::reverse::ReverseRegistrationAck;
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio_util::sync::CancellationToken;

mod support;

#[tokio::test]
async fn reverse_shutdown_joins_both_registration_and_yamux_candidate_work() {
    for complete_registration in [false, true] {
        let temp = tempfile::tempdir().unwrap();
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let mut config = support::spawn::base_daemon_config(
            "reverse-shutdown",
            listener.local_addr().unwrap(),
            temp.path(),
            PtyMode::Auto,
            ProcessEnvironment::capture_current(),
        );
        config.state_dir = Some(temp.path().join("state"));
        config.connection_mode = DaemonConnectionMode::Reverse;
        config.reverse = Some(
            toml::from_str(&format!(
                "broker_addr = {:?}\ntransport = \"http\"\nallow_insecure_http = true\nregistration_timeout_ms = 60000\n",
                listener.local_addr().unwrap().to_string(),
            ))
            .unwrap(),
        );
        let stop = CancellationToken::new();
        let shutdown = stop.clone();
        let daemon = tokio::spawn(remote_exec_daemon::run_until(
            config.into_validated().unwrap(),
            async move {
                shutdown.cancelled().await;
            },
        ));
        let (mut socket, _) = tokio::time::timeout(Duration::from_secs(3), listener.accept())
            .await
            .unwrap()
            .unwrap();
        let mut magic = [0; PREFACE_LEN];
        socket.read_exact(&mut magic).await.unwrap();
        assert_eq!(&magic, &protocol_preface());
        let length = socket.read_u32().await.unwrap();
        let mut registration = vec![0; length as usize];
        socket.read_exact(&mut registration).await.unwrap();
        let candidate = if complete_registration {
            let ack = value::encode(
                &ReverseRegistrationAck {
                    accepted: true,
                    message: "accepted".into(),
                },
                0,
            )
            .unwrap();
            socket.write_all(&protocol_preface()).await.unwrap();
            socket.write_u32(ack.len() as u32).await.unwrap();
            socket.write_all(&ack).await.unwrap();
            Some(
                support::mux_client::try_candidate_io(Box::new(socket), "owner")
                    .await
                    .unwrap(),
            )
        } else {
            None
        };
        stop.cancel();
        tokio::time::timeout(Duration::from_secs(2), daemon)
            .await
            .expect("reverse owner outlived daemon shutdown")
            .unwrap()
            .unwrap();
        if let Some(candidate) = candidate {
            tokio::time::timeout(Duration::from_secs(1), candidate.client.wait_closed())
                .await
                .unwrap();
        }
    }
}
