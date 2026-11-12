//! Shared yamux test client for daemon integration tests.

#![allow(dead_code, reason = "Shared across daemon integration test crates")]

use std::net::SocketAddr;

use remote_exec_mux::{
    BoxedIo, BoxedIoStream, MuxHandle, MuxStream, read_frame, read_welcome, start_client,
    write_frame, write_hello, write_json,
};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::Hello;
use serde::Serialize;
use serde::de::DeserializeOwned;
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
    let (client, inbound, _) = start_client(io, Config::default());
    let mut control = client.open_stream().await?;
    write_hello(
        &mut control,
        &Hello {
            protocol_version: 2,
            broker_id: broker_id.to_string(),
            capabilities: vec!["rpc".to_string(), "forward".to_string()],
        },
    )
    .await?;
    let welcome = read_welcome(&mut control).await?;
    Ok(TestMux {
        client,
        control,
        inbound,
        welcome,
    })
}

impl TestMux {
    pub async fn send_control<T: Serialize>(&mut self, kind: MessageKind, value: &T) {
        write_json(&mut self.control, kind, value).await.unwrap();
    }

    pub async fn read_control<T: DeserializeOwned>(&mut self, expected: MessageKind) -> T {
        let (kind, body) = read_frame(&mut self.control).await.unwrap();
        assert_eq!(kind, expected);
        serde_json::from_slice(&body).unwrap()
    }

    pub async fn write_request<T: Serialize>(
        &self,
        operation: remote_exec_mux::RpcOperation,
        value: &T,
    ) -> MuxStream {
        let mut stream = self.client.open_stream().await.unwrap();
        remote_exec_mux::write_request(&mut stream, operation, value)
            .await
            .unwrap();
        stream
    }

    pub async fn write_raw(&self, kind: MessageKind, body: &[u8]) -> MuxStream {
        let mut stream = self.client.open_stream().await.unwrap();
        write_frame(&mut stream, kind, body).await.unwrap();
        stream
    }
}
