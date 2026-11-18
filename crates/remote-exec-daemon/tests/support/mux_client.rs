//! Shared yamux test client for daemon integration tests.

#![allow(dead_code, reason = "Shared across daemon integration test crates")]

use remote_exec_test_support::wire_fixture::write_json;
use std::net::SocketAddr;

use remote_exec_mux::{
    BoxedIo, BoxedIoStream, MuxHandle, MuxStream, read_frame, read_welcome, start_client,
    write_frame, write_hello,
};
use remote_exec_proto::generated::contract::{MAX_PROTOCOL_MINOR, MIN_PROTOCOL_MINOR, MessageKind};
use remote_exec_proto::wire_contract::Hello;
use serde::Serialize;
use tokio::net::TcpStream;
use yamux::Config;

pub struct TestMux {
    pub client: MuxHandle,
    pub control: MuxStream,
    pub inbound: tokio::sync::mpsc::Receiver<MuxStream>,
    pub welcome: remote_exec_proto::wire_contract::Welcome,
}

pub async fn connect(addr: SocketAddr, broker_id: &str) -> TestMux {
    let tcp = TcpStream::connect(addr).await.unwrap();
    connect_io(Box::new(tcp) as Box<dyn BoxedIoStream>, broker_id).await
}

pub async fn connect_io(io: BoxedIo, broker_id: &str) -> TestMux {
    try_connect_io(io, broker_id).await.unwrap()
}

pub async fn try_connect_io(
    io: BoxedIo,
    broker_id: &str,
) -> Result<TestMux, remote_exec_mux::MuxError> {
    let mut mux = try_candidate_io(io, broker_id).await?;
    mux.activate().await?;
    Ok(mux)
}

pub async fn try_candidate_io(
    io: BoxedIo,
    broker_id: &str,
) -> Result<TestMux, remote_exec_mux::MuxError> {
    let (client, inbound, _) = start_client(io, Config::default());
    let mut control = client.open_stream().await?;
    write_hello(
        &mut control,
        &Hello {
            min_minor: MIN_PROTOCOL_MINOR,
            max_minor: MAX_PROTOCOL_MINOR,
            broker_id: broker_id.to_string(),
        },
    )
    .await?;
    let welcome = read_welcome(&mut control).await?;
    let control = control.with_protocol_minor(welcome.protocol_minor);
    Ok(TestMux {
        client,
        control,
        inbound,
        welcome,
    })
}

impl TestMux {
    pub async fn activate(&mut self) -> Result<(), remote_exec_mux::MuxError> {
        remote_exec_mux::activate(&mut self.control, &self.welcome.connection_id).await?;
        tokio::io::AsyncWriteExt::shutdown(&mut self.control).await?;
        Ok(())
    }

    pub async fn send_control<T: Serialize>(&mut self, kind: MessageKind, value: &T) {
        if matches!(
            kind,
            MessageKind::ForwardRegister | MessageKind::ForwardRemove
        ) {
            self.control = self.client.open_stream().await.unwrap();
        }
        write_json(&mut self.control, kind, value).await.unwrap();
    }

    pub async fn read_control<T: remote_exec_proto::id_tlv::value::Value>(
        &mut self,
        expected: MessageKind,
    ) -> T {
        let (kind, body) = read_frame(&mut self.control).await.unwrap();
        assert_eq!(kind, expected);
        remote_exec_test_support::wire_fixture::decode(&body).unwrap()
    }

    pub async fn write_request<T: Serialize>(
        &self,
        operation: remote_exec_mux::RpcOperation,
        value: &T,
    ) -> MuxStream {
        let mut stream = self
            .client
            .open_stream()
            .await
            .unwrap()
            .with_protocol_minor(self.welcome.protocol_minor);
        remote_exec_mux::write_frame(
            &mut stream,
            operation.request_kind(),
            &super::rpc_codec::encode_request(operation.request_kind(), value),
        )
        .await
        .unwrap();
        stream
    }

    pub async fn write_raw(&self, kind: MessageKind, body: &[u8]) -> MuxStream {
        let mut stream = self
            .client
            .open_stream()
            .await
            .unwrap()
            .with_protocol_minor(self.welcome.protocol_minor);
        write_frame(&mut stream, kind, body).await.unwrap();
        stream
    }
}

/// Encode a frame for deliberate byte fragmentation and truncation tests.
pub fn frame_bytes<T: Serialize>(kind: MessageKind, value: &T) -> Vec<u8> {
    remote_exec_proto::envelope::encode_frame(kind, &super::rpc_codec::encode_request(kind, value))
        .unwrap()
}

/// Send each byte independently without inventing a second protocol decoder.
pub async fn write_fragmented_frame<T: Serialize>(
    stream: &mut MuxStream,
    kind: MessageKind,
    value: &T,
) {
    write_fragmented_bytes(stream, &frame_bytes(kind, value)).await;
}

pub async fn write_fragmented_bytes(stream: &mut MuxStream, frame: &[u8]) {
    use tokio::io::AsyncWriteExt;
    for byte in frame {
        stream.write_all(std::slice::from_ref(byte)).await.unwrap();
        tokio::task::yield_now().await;
    }
    stream.flush().await.unwrap();
}

impl TestMux {
    /// A typed rejection on an unrelated RPC proves that a partial business
    /// stream did not block request dispatch. This performs no filesystem I/O.
    pub async fn assert_alive(&self) {
        let operation = remote_exec_mux::RpcOperation::FileRead;
        let mut stream = self.write_raw(operation.request_kind(), &[]).await;
        let error = tokio::time::timeout(
            std::time::Duration::from_secs(5),
            remote_exec_mux::read_response_tlv::<remote_exec_proto::rpc::FileReadResponse>(
                &mut stream,
                operation,
            ),
        )
        .await
        .unwrap()
        .expect_err("a file request without a path must be rejected");
        assert!(
            matches!(error, remote_exec_mux::RpcError::Remote(error) if error.code.as_str() == "bad_request")
        );
    }
}
