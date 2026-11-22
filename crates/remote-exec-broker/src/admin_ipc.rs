use std::io;

use rmcp::{
    ServiceExt,
    model::{ClientRequest, CustomRequest, CustomResult, ServerResult},
};
use tokio::io::{AsyncRead, AsyncWrite};

use crate::admin::{AdminCommand, AdminRequest, AdminResponse, CUSTOM_METHOD};

trait AdminIo: AsyncRead + AsyncWrite + Unpin + Send {}
impl<T: AsyncRead + AsyncWrite + Unpin + Send> AdminIo for T {}
type BoxedAdminIo = Box<dyn AdminIo>;

#[cfg(unix)]
pub(crate) struct LocalAdminListener {
    listener: tokio::net::UnixListener,
    path: std::path::PathBuf,
}

#[cfg(windows)]
pub(crate) struct LocalAdminListener {
    name: String,
    server: Option<tokio::net::windows::named_pipe::NamedPipeServer>,
}

#[cfg(unix)]
pub(crate) async fn bind(broker_id: &str) -> anyhow::Result<LocalAdminListener> {
    use std::os::unix::fs::{FileTypeExt, PermissionsExt};

    let path = crate::admin::local_endpoint(broker_id);
    if let Ok(metadata) = std::fs::symlink_metadata(&path) {
        anyhow::ensure!(
            metadata.file_type().is_socket(),
            "local admin endpoint path exists and is not a socket"
        );
        match tokio::net::UnixStream::connect(&path).await {
            Ok(_) => anyhow::bail!("a local admin endpoint is already listening"),
            Err(error) if error.kind() == io::ErrorKind::ConnectionRefused => {
                std::fs::remove_file(&path)?;
            }
            Err(error) if error.kind() == io::ErrorKind::NotFound => {}
            Err(error) => return Err(error.into()),
        }
    }
    let listener = tokio::net::UnixListener::bind(&path)?;
    std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600))?;
    Ok(LocalAdminListener { listener, path })
}

#[cfg(windows)]
pub(crate) async fn bind(broker_id: &str) -> anyhow::Result<LocalAdminListener> {
    use tokio::net::windows::named_pipe::ServerOptions;

    let name = crate::admin::local_endpoint(broker_id);
    let server = ServerOptions::new()
        .first_pipe_instance(true)
        .create(&name)?;
    Ok(LocalAdminListener {
        name,
        server: Some(server),
    })
}

pub(crate) async fn serve(
    listener: LocalAdminListener,
    state: crate::BrokerState,
    cancel: tokio_util::sync::CancellationToken,
) -> anyhow::Result<()> {
    let mut clients = tokio::task::JoinSet::new();
    #[cfg(windows)]
    let LocalAdminListener { name, mut server } = listener;

    loop {
        #[cfg(unix)]
        let accepted = tokio::select! {
            biased;
            _ = cancel.cancelled() => break,
            accepted = listener.listener.accept() => accepted.map(|(stream, _)| Box::new(stream) as BoxedAdminIo),
        };
        #[cfg(windows)]
        let accepted = {
            use tokio::net::windows::named_pipe::ServerOptions;
            let instance = match server.take() {
                Some(server) => server,
                None => ServerOptions::new().create(&name)?,
            };
            tokio::select! {
                biased;
                _ = cancel.cancelled() => break,
                result = instance.connect() => result.map(|()| Box::new(instance) as BoxedAdminIo),
            }
        };

        match accepted {
            Ok(stream) => {
                let state = state.clone();
                clients.spawn(async move {
                    serve_admin_client(stream, state).await;
                });
                while clients.try_join_next().is_some() {}
            }
            Err(error) if error.kind() == io::ErrorKind::Interrupted => continue,
            Err(error) => return Err(error.into()),
        }
    }

    clients.abort_all();
    while clients.join_next().await.is_some() {}
    Ok(())
}

async fn serve_admin_client<T>(stream: T, state: crate::BrokerState)
where
    T: AsyncRead + AsyncWrite + Unpin + Send + 'static,
{
    let service = crate::mcp_server::BrokerServer::new_admin(state);
    match service.serve(stream).await {
        Ok(running) => {
            let _ = running.waiting().await;
        }
        Err(error) => {
            tracing::debug!(%error, "local admin MCP connection closed during initialization");
        }
    }
}

#[cfg(unix)]
impl Drop for LocalAdminListener {
    fn drop(&mut self) {
        if let Err(error) = std::fs::remove_file(&self.path) {
            if error.kind() != io::ErrorKind::NotFound {
                tracing::warn!(path = %self.path.display(), %error, "removing local admin socket failed");
            }
        }
    }
}

pub(crate) async fn call_local(
    broker_id: &str,
    password: &str,
    command: AdminCommand,
) -> anyhow::Result<AdminResponse> {
    #[cfg(unix)]
    let stream: BoxedAdminIo =
        Box::new(tokio::net::UnixStream::connect(crate::admin::local_endpoint(broker_id)).await?);
    #[cfg(windows)]
    let stream: BoxedAdminIo = Box::new(
        tokio::net::windows::named_pipe::ClientOptions::new()
            .open(crate::admin::local_endpoint(broker_id))?,
    );

    call_over_local_stream(stream, password, command).await
}

async fn call_over_local_stream(
    stream: BoxedAdminIo,
    password: &str,
    command: AdminCommand,
) -> anyhow::Result<AdminResponse> {
    let mut service = ().serve(stream).await?;
    let params = AdminRequest {
        command,
        password: Some(password.to_owned()),
    };
    let request = ClientRequest::CustomRequest(CustomRequest::new(
        CUSTOM_METHOD,
        Some(serde_json::to_value(params)?),
    ));
    let result = service.send_request(request).await?;
    service.close().await?;
    match result {
        ServerResult::CustomResult(CustomResult(value)) => Ok(serde_json::from_value(value)?),
        _ => anyhow::bail!("broker returned an unexpected admin response"),
    }
}
