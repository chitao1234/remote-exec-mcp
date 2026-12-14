use std::net::SocketAddr;
use std::path::PathBuf;
use std::thread::JoinHandle;

use remote_exec_mux::{BoxedIo, MuxError, RpcError};
use remote_exec_proto::generated::messages::{Rpc, RpcRequest, RpcResponse, message};
use remote_exec_proto::rpc::{
    ExecControlResponse, ExecStartRequest, ExecWriteRequest, FileReadRequest, FileReadResponse,
    FileWriteRequest, FileWriteResponse, ImageReadRequest, ImageReadResponse,
};
use remote_exec_proto::wire_contract::ExecOpen;
use tempfile::TempDir;
use tokio::sync::oneshot;

#[derive(Clone)]
#[cfg_attr(not(feature = "tls"), allow(dead_code))]
pub struct TlsClientConfig {
    pub cert_pem: PathBuf,
    pub key_pem: PathBuf,
    pub ca_pem: PathBuf,
    pub server_name: String,
}

impl TlsClientConfig {
    #[cfg(feature = "tls")]
    pub(super) fn broker_id(&self) -> anyhow::Result<String> {
        let pem = std::fs::read(&self.cert_pem)?;
        let certificate = rustls_pemfile::certs(&mut &pem[..])
            .next()
            .transpose()?
            .ok_or_else(|| anyhow::anyhow!("missing broker leaf"))?;
        remote_exec_pki::required_principal_id(
            certificate.as_ref(),
            remote_exec_pki::Principal::Broker(String::new()),
            "test broker",
        )
    }

    #[cfg(feature = "tls")]
    pub fn from_certs(certs: &super::certs::TestCerts, server_name: impl Into<String>) -> Self {
        Self {
            cert_pem: certs.client_cert.clone(),
            key_pem: certs.client_key.clone(),
            ca_pem: certs.ca_cert.clone(),
            server_name: server_name.into(),
        }
    }
}

pub struct DaemonFixture {
    pub(super) exec_offsets: tokio::sync::Mutex<std::collections::HashMap<String, u64>>,
    pub _tempdir: TempDir,
    pub addr: SocketAddr,
    broker_id: String,
    tls: Option<TlsClientConfig>,
    #[allow(dead_code, reason = "Shared across daemon integration test crates")]
    pub workdir: PathBuf,
    shutdown: Option<oneshot::Sender<()>>,
    server_thread: Option<JoinHandle<anyhow::Result<()>>>,
}

#[allow(dead_code, reason = "Shared across daemon integration test crates")]
impl DaemonFixture {
    pub(crate) fn new(
        tempdir: TempDir,
        addr: SocketAddr,
        tls: Option<TlsClientConfig>,
        workdir: PathBuf,
        shutdown: oneshot::Sender<()>,
        server_thread: JoinHandle<anyhow::Result<()>>,
    ) -> Self {
        let broker_id = {
            #[cfg(feature = "tls")]
            {
                tls.as_ref()
                    .map(|tls| tls.broker_id().unwrap())
                    .unwrap_or_else(unique_broker_id)
            }
            #[cfg(not(feature = "tls"))]
            {
                unique_broker_id()
            }
        };
        Self::new_with_broker_id(
            tempdir,
            addr,
            tls,
            workdir,
            shutdown,
            server_thread,
            broker_id,
        )
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn new_with_broker_id(
        tempdir: TempDir,
        addr: SocketAddr,
        tls: Option<TlsClientConfig>,
        workdir: PathBuf,
        shutdown: oneshot::Sender<()>,
        server_thread: JoinHandle<anyhow::Result<()>>,
        broker_id: String,
    ) -> Self {
        Self {
            exec_offsets: Default::default(),
            _tempdir: tempdir,
            addr,
            broker_id,
            tls,
            workdir,
            shutdown: Some(shutdown),
            server_thread: Some(server_thread),
        }
    }

    pub async fn connect_mux(&self) -> super::mux_client::TestMux {
        let io = connect_io(self.addr, self.tls.as_ref()).await.unwrap();
        super::mux_client::connect_io(io, &self.broker_id).await
    }

    pub async fn metadata(&self) -> remote_exec_proto::rpc::TargetInfoResponse {
        self.metadata_result().await.unwrap()
    }

    pub async fn metadata_result(
        &self,
    ) -> anyhow::Result<remote_exec_proto::rpc::TargetInfoResponse> {
        let io = connect_io(self.addr, self.tls.as_ref()).await?;
        let mux = super::mux_client::try_connect_io(io, &self.broker_id).await?;
        Ok(mux.welcome.metadata)
    }

    pub async fn connect_candidate_as(
        &self,
        broker_id: &str,
    ) -> Result<super::mux_client::TestMux, remote_exec_mux::MuxError> {
        let io = connect_io(self.addr, self.tls.as_ref())
            .await
            .expect("fixture TLS connect");
        super::mux_client::try_candidate_io(io, broker_id).await
    }

    pub async fn shutdown(&mut self) {
        if let Some(shutdown) = self.shutdown.take() {
            let _ = shutdown.send(());
        }
        if let Some(thread) = self.server_thread.take() {
            tokio::task::spawn_blocking(move || super::spawn::join_server_thread(thread))
                .await
                .unwrap()
                .unwrap();
        }
    }

    pub async fn connect_mux_as(
        &self,
        broker_id: &str,
    ) -> Result<super::mux_client::TestMux, remote_exec_mux::MuxError> {
        let io = connect_io(self.addr, self.tls.as_ref())
            .await
            .expect("fixture TLS connect");
        super::mux_client::try_connect_io(io, broker_id).await
    }

    async fn try_mux(&self) -> Result<super::mux_client::TestMux, RpcError> {
        let io = connect_io(self.addr, self.tls.as_ref())
            .await
            .map_err(|error| MuxError::Io(std::io::Error::other(error)))?;
        Ok(super::mux_client::try_connect_io(io, &self.broker_id).await?)
    }

    pub async fn rpc<R: Rpc>(&self, request: &RpcRequest<R>) -> Result<RpcResponse<R>, RpcError> {
        let mux = self.try_mux().await?;
        let mut stream = mux.try_write_request::<R::RequestMessage>(request).await?;
        remote_exec_mux::rpc::read_response_tlv::<R>(&mut stream).await
    }

    pub async fn file_read(&self, request: &FileReadRequest) -> Result<FileReadResponse, RpcError> {
        let mux = self.try_mux().await?;
        let mut stream = mux
            .try_write_request::<message::FileReadRequest>(request)
            .await?;
        let abort = stream.abort_guard();
        let result = remote_exec_mux::file::read_file_response(&mut stream, 16 * 1024 * 1024).await;
        if matches!(&result, Ok(_) | Err(RpcError::Remote(_))) {
            abort.disarm();
        }
        result
    }

    pub async fn file_write(
        &self,
        request: &FileWriteRequest,
    ) -> Result<FileWriteResponse, RpcError> {
        let mux = self.try_mux().await?;
        let stream = mux.open_stream().await?;
        remote_exec_mux::file::file_write(stream, request).await
    }

    pub async fn image_read(
        &self,
        request: &ImageReadRequest,
    ) -> Result<ImageReadResponse, RpcError> {
        let mux = self.try_mux().await?;
        let mut stream = mux
            .try_write_request::<message::ImageReadRequest>(request)
            .await?;
        let abort = stream.abort_guard();
        let result = remote_exec_mux::image::read_image_response(
            &mut stream,
            remote_exec_host::image::MAX_IMAGE_BYTES,
        )
        .await;
        if matches!(&result, Ok(_) | Err(RpcError::Remote(_))) {
            abort.disarm();
        }
        result
    }

    pub async fn exec_start(
        &self,
        request: &ExecStartRequest,
    ) -> Result<ExecControlResponse, RpcError> {
        let mux = self.try_mux().await?;
        let mut stream = mux
            .try_write_request::<message::ExecOpen>(&ExecOpen::Start(request.clone()))
            .await?;
        let response = super::rpc_codec::read_reply::<message::ExecOpened>(&mut stream).await?;
        super::exec::accept_start(&mut stream).await;
        Ok(response)
    }

    pub async fn exec_write(
        &self,
        request: &ExecWriteRequest,
    ) -> Result<ExecControlResponse, RpcError> {
        let mux = self.try_mux().await?;
        let stream = mux.open_stream().await?;
        remote_exec_mux::exec::exec_write(stream, request).await
    }
}

fn unique_broker_id() -> String {
    format!("daemon-test-{}", uuid::Uuid::new_v4())
}

pub async fn connect_io(
    addr: SocketAddr,
    tls: Option<&TlsClientConfig>,
) -> anyhow::Result<BoxedIo> {
    let stream = tokio::net::TcpStream::connect(addr).await?;
    stream.set_nodelay(true)?;
    match tls {
        None => Ok(Box::new(stream)),
        Some(tls) => connect_tls(stream, tls).await,
    }
}

#[cfg(feature = "tls")]
async fn connect_tls(
    stream: tokio::net::TcpStream,
    tls: &TlsClientConfig,
) -> anyhow::Result<BoxedIo> {
    use rustls::RootCertStore;
    use rustls::pki_types::ServerName;

    let (cert_pem, key_pem, ca_pem) = tokio::try_join!(
        tokio::fs::read(&tls.cert_pem),
        tokio::fs::read(&tls.key_pem),
        tokio::fs::read(&tls.ca_pem),
    )?;
    let mut cert_reader = cert_pem.as_slice();
    let certs = rustls_pemfile::certs(&mut cert_reader).collect::<Result<Vec<_>, _>>()?;
    let mut key_reader = key_pem.as_slice();
    let key = rustls_pemfile::private_key(&mut key_reader)?.expect("missing client key");
    let mut roots = RootCertStore::empty();
    let mut ca_reader = ca_pem.as_slice();
    for cert in rustls_pemfile::certs(&mut ca_reader) {
        roots.add(cert?)?;
    }
    let client = rustls::ClientConfig::builder()
        .with_root_certificates(roots)
        .with_client_auth_cert(certs, key)?;
    let server_name = ServerName::try_from(tls.server_name.clone())?;
    let connector = tokio_rustls::TlsConnector::from(std::sync::Arc::new(client));
    Ok(Box::new(connector.connect(server_name, stream).await?))
}

#[cfg(not(feature = "tls"))]
async fn connect_tls(
    _stream: tokio::net::TcpStream,
    _tls: &TlsClientConfig,
) -> anyhow::Result<BoxedIo> {
    anyhow::bail!("TLS daemon tests require the daemon `tls` feature")
}

impl Drop for DaemonFixture {
    fn drop(&mut self) {
        if let Some(shutdown) = self.shutdown.take() {
            let _ = shutdown.send(());
        }
        if let Some(server_thread) = self.server_thread.take() {
            let _ = server_thread.join();
        }
    }
}
