//! Shared yamux test client for daemon integration tests.

#![allow(dead_code, reason = "Shared across daemon integration test crates")]

use std::net::SocketAddr;

use remote_exec_mux::{
    BoxedIo, BoxedIoStream, MuxHandle, MuxStream, read_welcome, start_client, write_frame,
    write_hello,
};
use remote_exec_proto::generated::contract::{MAX_PROTOCOL_MINOR, MIN_PROTOCOL_MINOR, MessageKind};
use remote_exec_proto::generated::messages::TlvMessage;
use remote_exec_proto::wire_contract::Hello;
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
            broker_id: canonical_test_broker_id(broker_id),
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

pub(crate) fn canonical_test_broker_id(value: &str) -> String {
    if remote_exec_proto::identity::is_canonical_uuid(value) {
        value.to_owned()
    } else {
        uuid::Uuid::new_v5(&uuid::Uuid::NAMESPACE_OID, value.as_bytes()).to_string()
    }
}

impl TestMux {
    pub async fn activate(&mut self) -> Result<(), remote_exec_mux::MuxError> {
        remote_exec_mux::activate(&mut self.control, &self.welcome.connection_id).await?;
        tokio::io::AsyncWriteExt::shutdown(&mut self.control).await?;
        Ok(())
    }

    pub async fn send_control<M: TlvMessage>(&mut self, value: &M::Payload) {
        if matches!(
            M::KIND,
            MessageKind::ForwardRegister | MessageKind::ForwardRemove
        ) {
            self.control = self.open_stream().await.unwrap();
        }
        remote_exec_mux::write_message::<M>(&mut self.control, value)
            .await
            .unwrap();
    }

    pub async fn read_control<M: TlvMessage>(&mut self) -> M::Payload {
        super::rpc_codec::read_reply::<M>(&mut self.control)
            .await
            .unwrap()
    }

    pub async fn open_stream(&self) -> Result<MuxStream, remote_exec_mux::MuxError> {
        Ok(self
            .client
            .open_stream()
            .await?
            .with_protocol_minor(self.welcome.protocol_minor))
    }

    pub async fn try_write_request<M: TlvMessage>(
        &self,
        value: &M::Payload,
    ) -> Result<MuxStream, remote_exec_mux::RpcError> {
        let mut stream = self.open_stream().await?;
        remote_exec_mux::write_message::<M>(&mut stream, value).await?;
        Ok(stream)
    }

    pub async fn write_request<M: TlvMessage>(&self, value: &M::Payload) -> MuxStream {
        self.try_write_request::<M>(value).await.unwrap()
    }

    /// Send a complete input before handing its stream back to a staged test.
    /// Ordinary operations use the concurrent exchange through DaemonFixture.
    pub async fn exec_write(
        &self,
        request: &remote_exec_proto::rpc::ExecWriteRequest,
    ) -> MuxStream {
        let mut stream = self.open_stream().await.unwrap();
        remote_exec_mux::exec::send_exec_write(&mut stream, request)
            .await
            .unwrap();
        stream
    }

    pub async fn file_write(
        &self,
        request: &remote_exec_proto::rpc::FileWriteRequest,
    ) -> MuxStream {
        let mut stream = self.open_stream().await.unwrap();
        remote_exec_mux::file::send_file_write(&mut stream, request)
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
pub fn frame_bytes<M: TlvMessage>(value: &M::Payload, minor: u16) -> Vec<u8> {
    let message = remote_exec_proto::message_codec::encode::<M>(value, minor).unwrap();
    remote_exec_proto::envelope::encode_frame(M::KIND, message.body()).unwrap()
}

/// Send each byte independently without inventing a second protocol decoder.
pub async fn write_fragmented_frame<M: TlvMessage>(stream: &mut MuxStream, value: &M::Payload) {
    write_fragmented_bytes(stream, &frame_bytes::<M>(value, stream.protocol_minor())).await;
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
        let kind = MessageKind::FileReadRequest;
        let mut stream = self.write_raw(kind, &[]).await;
        let error = tokio::time::timeout(
            std::time::Duration::from_secs(5),
            remote_exec_mux::file::read_file_response(&mut stream, 1024),
        )
        .await
        .unwrap()
        .expect_err("a file request without a path must be rejected");
        assert!(
            matches!(error, remote_exec_mux::RpcError::Remote(error) if error.code.as_str() == "bad_request")
        );
    }
}
