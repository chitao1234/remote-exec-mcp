use super::rpc_codec::read_response_json;
use std::net::SocketAddr;
use std::path::PathBuf;
use std::thread::JoinHandle;

use remote_exec_mux::BoxedIo;
use remote_exec_proto::error::Error as DomainError;
use serde::Serialize;
use serde::de::DeserializeOwned;
use tempfile::TempDir;
use tokio::sync::oneshot;

#[derive(Clone)]
pub struct TlsClientConfig {
    pub cert_pem: PathBuf,
    pub key_pem: PathBuf,
    pub ca_pem: PathBuf,
    pub server_name: String,
}

impl TlsClientConfig {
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
        Self::new_with_broker_id(
            tempdir,
            addr,
            tls,
            workdir,
            shutdown,
            server_thread,
            unique_broker_id(),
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

    pub async fn rpc<Req, Resp>(&self, path: &str, body: &Req) -> Resp
    where
        Req: Serialize,
        Resp: DeserializeOwned,
    {
        self.rpc_result(path, body).await.unwrap()
    }

    pub async fn rpc_result<Req, Resp>(&self, path: &str, body: &Req) -> anyhow::Result<Resp>
    where
        Req: Serialize,
        Resp: DeserializeOwned,
    {
        let operation = operation_for_path(path);
        let io = connect_io(self.addr, self.tls.as_ref()).await?;
        let mux = super::mux_client::try_connect_io(io, &self.broker_id).await?;
        let mut stream = if operation == remote_exec_mux::RpcOperation::ExecOpen {
            let start = serde_json::from_value(serde_json::to_value(body).unwrap()).unwrap();
            mux.write_request(
                operation,
                &remote_exec_proto::wire_contract::ExecOpen::Start(start),
            )
            .await
        } else {
            mux.write_request(operation, body).await
        };
        let response = read_response_json(&mut stream, operation)
            .await
            .map_err(|error| anyhow::anyhow!(error))?;
        if operation == remote_exec_mux::RpcOperation::ExecOpen {
            super::exec::accept_start(&mut stream).await;
        }
        Ok(response)
    }

    pub async fn rpc_error<Req>(&self, path: &str, body: &Req) -> DomainError
    where
        Req: Serialize,
    {
        let operation = operation_for_path(path);
        let mux = super::mux_client::connect_io(
            connect_io(self.addr, self.tls.as_ref()).await.unwrap(),
            &self.broker_id,
        )
        .await;
        let mut stream = if operation == remote_exec_mux::RpcOperation::ExecOpen {
            let start = serde_json::from_value(serde_json::to_value(body).unwrap()).unwrap();
            mux.write_request(
                operation,
                &remote_exec_proto::wire_contract::ExecOpen::Start(start),
            )
            .await
        } else {
            mux.write_request(operation, body).await
        };
        match read_response_json::<serde_json::Value>(&mut stream, operation).await {
            Ok(value) => panic!("expected an RPC error, got {value}"),
            Err(error) => match error {
                remote_exec_mux::RpcError::Remote(error) => error,
                other => panic!("unexpected RPC failure: {other}"),
            },
        }
    }
}

fn unique_broker_id() -> String {
    format!("daemon-test-{}", uuid::Uuid::new_v4())
}

fn operation_for_path(path: &str) -> remote_exec_mux::RpcOperation {
    match path {
        "/v1/exec/start" => remote_exec_mux::RpcOperation::ExecOpen,
        "/v1/exec/write" => remote_exec_mux::RpcOperation::ExecWrite,
        "/v1/patch/apply" => remote_exec_mux::RpcOperation::PatchApply,
        "/v1/image/read" => remote_exec_mux::RpcOperation::ImageRead,
        "/v1/file/read" => remote_exec_mux::RpcOperation::FileRead,
        "/v1/file/write" => remote_exec_mux::RpcOperation::FileWrite,
        "/v1/file/edit" => remote_exec_mux::RpcOperation::FileEdit,
        other => panic!("unsupported daemon test RPC path `{other}`"),
    }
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
