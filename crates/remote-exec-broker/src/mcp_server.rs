use anyhow::Context;
use axum::Router;
use rmcp::{
    ServerHandler, ServiceExt,
    handler::server::{router::tool::ToolRoute, router::tool::ToolRouter, tool::ToolCallContext},
    model::{
        CallToolResult, ContentBlock, CustomRequest, CustomResult, ErrorCode, ServerCapabilities,
        ServerConfig,
    },
    service::RequestContext as McpRequestContext,
    tool_handler,
    transport::{StreamableHttpServerConfig, StreamableHttpService},
};
use std::future::Future;
use std::pin::Pin;
use std::sync::Arc;
use std::time::Instant;
use tokio_util::sync::CancellationToken;

use crate::request_context::{RequestContext, RequestContextSnapshot};
use crate::tools::registry::BrokerTool;
use remote_exec_proto::error::Error;
use remote_exec_proto::rpc::RpcErrorCode;

pub struct ToolCallOutput {
    pub content: Vec<ContentBlock>,
    pub structured: Option<serde_json::Value>,
    exec_handoff: Option<crate::exec_transcripts::ExecFetchHandoff>,
    forward_handoff: Option<crate::port_forward::ForwardResultHandoff>,
}

pub(crate) type ToolCallFuture<'a> =
    Pin<Box<dyn Future<Output = anyhow::Result<ToolCallOutput>> + Send + 'a>>;

impl ToolCallOutput {
    pub(crate) fn text_result(
        text: String,
        result: impl serde::Serialize,
        include_structured: bool,
    ) -> anyhow::Result<Self> {
        if include_structured {
            Ok(Self::text_and_structured(
                text,
                serde_json::to_value(result)?,
            ))
        } else {
            Ok(Self::text(text))
        }
    }

    pub fn text_and_structured(text: String, structured: serde_json::Value) -> Self {
        Self {
            content: vec![ContentBlock::text(text)],
            structured: Some(structured),
            exec_handoff: None,
            forward_handoff: None,
        }
    }

    pub fn text(text: String) -> Self {
        Self {
            content: vec![ContentBlock::text(text)],
            structured: None,
            exec_handoff: None,
            forward_handoff: None,
        }
    }

    pub fn content(content: Vec<ContentBlock>) -> Self {
        Self {
            content,
            structured: None,
            exec_handoff: None,
            forward_handoff: None,
        }
    }

    pub(crate) fn with_exec_handoff(
        mut self,
        handoff: crate::exec_transcripts::ExecFetchHandoff,
    ) -> Self {
        self.exec_handoff = Some(handoff);
        self
    }

    pub(crate) fn with_forward_handoff(
        mut self,
        handoff: crate::port_forward::ForwardResultHandoff,
    ) -> Self {
        self.forward_handoff = Some(handoff);
        self
    }

    pub fn into_call_tool_result(self, include_structured_content: bool) -> CallToolResult {
        let mut result = CallToolResult::success(self.content);
        if include_structured_content {
            result.structured_content = self.structured;
        }
        if let Some(handoff) = self.exec_handoff {
            handoff.publish();
        }
        if let Some(handoff) = self.forward_handoff {
            handoff.accept();
        }
        result
    }
}

pub fn tool_error(error: Error, include_structured_content: bool) -> CallToolResult {
    format_domain_error(
        error,
        include_structured_content,
        crate::request_context::current().as_ref(),
    )
}

fn format_domain_error(
    error: Error,
    include_structured_content: bool,
    context: Option<&RequestContextSnapshot>,
) -> CallToolResult {
    let error = render_tool_error(error, context);
    let mut result = error_content(error.render_text(), context);
    if include_structured_content {
        result.structured_content = Some(serde_json::json!({ "error": error }));
    }
    result
}

fn render_tool_error(error: Error, context: Option<&RequestContextSnapshot>) -> Error {
    let mut error = crate::error_context::render(error);
    if let Some(context) = context {
        error.operation = Some(context.tool().to_string());
        if error.target.is_none() {
            error.target = context.target().map(str::to_string);
        }
        if error.request_id.is_none() {
            error.request_id = Some(context.request_id().to_string());
        }
    }
    error
}

fn error_content(text: String, context: Option<&RequestContextSnapshot>) -> CallToolResult {
    let text = match context {
        Some(context) => format_correlated_error(&text, context),
        None => text,
    };
    CallToolResult::error(vec![ContentBlock::text(text)])
}

fn format_tool_error_without_logging(
    err: anyhow::Error,
    include_structured_content: bool,
    context: Option<&RequestContextSnapshot>,
) -> CallToolResult {
    if let Some(failure) = crate::error_context::transfer_failure(&err) {
        return format_transfer_failure(failure, include_structured_content, context);
    }
    format_domain_error(extract_error(&err), include_structured_content, context)
}

fn format_transfer_failure(
    failure: remote_exec_proto::transfer::TransferFailure,
    include_structured_content: bool,
    context: Option<&RequestContextSnapshot>,
) -> CallToolResult {
    let error = render_tool_error(failure.cause, context);
    let cleanup_error = failure.cleanup_error.map(crate::error_context::render);
    tracing::warn!(
        code = error.code.as_str(),
        kind = error.kind.as_str(),
        message = %error.message,
        side = error.details.get("side").and_then(|value| value.as_str()).unwrap_or("-"),
        phase = error.details.get("phase").and_then(|value| value.as_str()).unwrap_or("-"),
        path = error.details.get("path").and_then(|value| value.as_str()).unwrap_or("-"),
        reason = error.details.get("reason").and_then(|value| value.as_str()).unwrap_or("-"),
        system_error = error.system.as_ref().map(|system| system.kind.as_str()).unwrap_or("-"),
        os_code = error.system.as_ref().and_then(|system| system.os_code),
        destination = ?failure.destination,
        cleanup_error = ?cleanup_error.as_ref().map(|error| error.message.as_str()),
        "transfer failed"
    );
    let mut text = error.render_text();
    let diagnostics = transfer_failure_diagnostics(&error);
    if !diagnostics.is_empty() {
        text.push('\n');
        text.push_str(&diagnostics);
    }
    text.push('\n');
    text.push_str(&transfer_destination_text(&failure.destination));
    if let Some(cleanup) = &cleanup_error {
        text.push_str("\nBroker cleanup failed: ");
        text.push_str(&cleanup.render_text());
    }
    let mut result = error_content(text, context);
    if include_structured_content {
        result.structured_content = Some(serde_json::json!({
            "error": error,
            "transfer": {
                "destination": failure.destination,
                "cleanup_error": cleanup_error,
            }
        }));
    }
    result
}

fn transfer_failure_diagnostics(error: &Error) -> String {
    let mut lines = Vec::new();
    for (name, label) in [
        ("side", "Transfer side"),
        ("phase", "Transfer phase"),
        ("path", "Transfer path"),
        ("reason", "Transfer reason"),
    ] {
        if let Some(value) = error.details.get(name).and_then(|value| value.as_str()) {
            lines.push(format!("{label}: {value}"));
        }
    }
    if let Some(native) = error
        .details
        .get("native_message")
        .and_then(|value| value.as_str())
    {
        lines.push(format!("Native error: {native}"));
    }
    if let Some(system) = &error.system {
        match system.os_code {
            Some(code) => lines.push(format!("System error: {} (os_code {code})", system.kind)),
            None => lines.push(format!("System error: {}", system.kind)),
        }
    }
    if lines.is_empty() {
        String::new()
    } else {
        lines.join("\n")
    }
}

fn transfer_destination_text(
    destination: &remote_exec_proto::wire_contract::TransferOutcome,
) -> String {
    use remote_exec_proto::wire_contract::{DestinationState, TransferOutcome};

    match destination {
        TransferOutcome::Snapshot(snapshot) => format!(
            "Destination result: {} after copying {} files, {} directories, and {} bytes. Committed roots: {}.",
            match snapshot.destination_state {
                DestinationState::Unchanged => "unchanged",
                DestinationState::Created => "created",
                DestinationState::Merged => "merged",
                DestinationState::Replaced => "replaced",
                DestinationState::Partial => "partial",
            },
            snapshot.files,
            snapshot.directories,
            snapshot.bytes,
            snapshot.committed_roots.join(", ")
        ),
        TransferOutcome::Unconfirmed(_) => "Destination result is unconfirmed.".to_string(),
    }
}

fn extract_error(err: &anyhow::Error) -> Error {
    crate::error_context::domain_error(err)
        .unwrap_or_else(|| Error::new(RpcErrorCode::Internal, format!("{err:#}")))
}

fn format_correlated_error(
    message: &str,
    context: &crate::request_context::RequestContextSnapshot,
) -> String {
    let tgt = context
        .target()
        .map(|t| format!(" target={t}"))
        .unwrap_or_default();
    format!(
        "request_id={} tool={}{}: {}",
        context.request_id(),
        context.tool(),
        tgt,
        message
    )
}

#[derive(Clone)]
pub struct BrokerServer {
    state: crate::BrokerState,
    tool_router: Arc<ToolRouter<Self>>,
    exec_attachment: Arc<crate::exec_streaming::Attachment>,
}

impl BrokerServer {
    pub(crate) fn new(state: crate::BrokerState, tool_router: Arc<ToolRouter<Self>>) -> Self {
        Self::with_exec_attachment(state, tool_router, Arc::default())
    }

    fn with_exec_attachment(
        state: crate::BrokerState,
        tool_router: Arc<ToolRouter<Self>>,
        exec_attachment: Arc<crate::exec_streaming::Attachment>,
    ) -> Self {
        Self {
            state,
            tool_router,
            exec_attachment,
        }
    }

    fn tool_router(
        prepend_tool_names: bool,
        tools: &crate::config::BrokerToolsConfig,
    ) -> ToolRouter<Self> {
        let mut tool_router = ToolRouter::new();
        for tool in BrokerTool::ALL {
            if tool.enabled_by_config(tools) {
                tool_router.add_route(tool_route(*tool, prepend_tool_names));
            }
        }
        tool_router
    }

    pub(crate) fn shared_tool_router(state: &crate::BrokerState) -> Arc<ToolRouter<Self>> {
        Arc::new(Self::tool_router(state.prepend_tool_names, &state.tools))
    }

    fn include_structured_content(&self) -> bool {
        !self.state.disable_structured_content
    }
}

fn tool_route(tool: BrokerTool, prepend_tool_names: bool) -> ToolRoute<BrokerServer> {
    let mcp_name = tool.mcp_name(prepend_tool_names);
    ToolRoute::new_dyn(
        tool.mcp_tool(mcp_name.clone()),
        move |context: ToolCallContext<'_, BrokerServer>| {
            let mcp_name = mcp_name.clone();
            Box::pin(async move {
                let cancel = context.request_context.ct.clone();
                let arguments = context.arguments.unwrap_or_default();
                let call = tool.call_mcp(
                    &context.service.state,
                    mcp_name,
                    arguments,
                    context.service.include_structured_content(),
                );
                tokio::select! {
                    biased;
                    _ = cancel.cancelled() => Err(rmcp::ErrorData::new(
                        rmcp::model::ErrorCode(-32800), "request cancelled", None,
                    )),
                    result = call => result.map(rmcp::model::CallToolResponse::from),
                }
            })
        },
    )
}

pub(crate) async fn finish_scoped_tool_call_named(
    tool_name: String,
    include_structured_content: bool,
    future: ToolCallFuture<'_>,
) -> CallToolResult {
    let context = RequestContext::new(tool_name);
    crate::request_context::scope(context.clone(), async {
        let started = Instant::now();
        tracing::info!(
            request_id = %context.request_id(),
            tool = context.tool(),
            "broker tool started"
        );

        let result = future.await;
        let snapshot = crate::request_context::current()
            .expect("finish_scoped_tool_call called outside a scope() block");
        let elapsed_ms = started.elapsed().as_millis() as u64;
        match &result {
            Ok(_) => {
                tracing::info!(
                    request_id = %snapshot.request_id(),
                    tool = snapshot.tool(),
                    target = snapshot.target().unwrap_or("-"),
                    elapsed_ms,
                    "broker tool completed"
                );
            }
            Err(err) => {
                tracing::warn!(
                    request_id = %snapshot.request_id(),
                    tool = snapshot.tool(),
                    target = snapshot.target().unwrap_or("-"),
                    elapsed_ms,
                    error = %format_args!("{err:#}"),
                    "broker tool failed"
                );
            }
        }

        match result {
            Ok(output) => output.into_call_tool_result(include_structured_content),
            Err(err) => {
                format_tool_error_without_logging(err, include_structured_content, Some(&snapshot))
            }
        }
    })
    .await
}

#[tool_handler(router = self.tool_router)]
impl ServerHandler for BrokerServer {
    fn get_info(&self) -> ServerConfig {
        ServerConfig::new(ServerCapabilities::builder().enable_tools().build())
            .with_instructions("Remote exec MCP broker")
    }

    async fn on_custom_request(
        &self,
        request: CustomRequest,
        context: McpRequestContext<rmcp::RoleServer>,
    ) -> Result<CustomResult, rmcp::model::ErrorData> {
        if request.method == crate::exec_streaming::STREAM_METHOD {
            return crate::exec_streaming::serve(
                &self.state,
                &self.exec_attachment,
                request,
                context,
            )
            .await;
        }
        if request.method == crate::exec_streaming::INPUT_METHOD {
            return crate::exec_streaming::input(&self.state, &self.exec_attachment, request).await;
        }
        if request.method == crate::exec_streaming::ACK_METHOD {
            return crate::exec_streaming::acknowledge(&self.exec_attachment, request);
        }
        if request.method != crate::admin::CUSTOM_METHOD {
            return Err(rmcp::model::ErrorData::new(
                ErrorCode::METHOD_NOT_FOUND,
                request.method,
                None,
            ));
        }
        let params = request
            .params_as::<crate::admin::AdminRequest>()
            .map_err(|_| {
                rmcp::model::ErrorData::new(
                    ErrorCode::INVALID_PARAMS,
                    "invalid admin request",
                    None,
                )
            })?
            .ok_or_else(|| {
                rmcp::model::ErrorData::new(
                    ErrorCode::INVALID_PARAMS,
                    "admin request parameters are required",
                    None,
                )
            })?;
        if !self.state.admin_enabled() {
            return Err(rmcp::model::ErrorData::new(
                ErrorCode(-32001),
                "admin operations are disabled",
                None,
            ));
        }
        let password = match context.extensions.get::<axum::http::request::Parts>() {
            Some(parts) => parts
                .headers
                .get(axum::http::header::AUTHORIZATION)
                .and_then(|value| value.to_str().ok())
                .and_then(|value| value.strip_prefix("Bearer ")),
            None => params.password.as_deref(),
        };
        if params.command.requires_password() && !self.state.admin_password_matches(password) {
            return Err(rmcp::model::ErrorData::new(
                ErrorCode(-32001),
                "admin authentication failed",
                None,
            ));
        }
        let result = match params.command {
            crate::admin::AdminCommand::Status => {
                crate::admin::AdminResponse::Status(self.state.admin_status().await)
            }
            crate::admin::AdminCommand::TargetsList => {
                crate::admin::AdminResponse::Targets(self.state.admin_targets())
            }
            crate::admin::AdminCommand::TargetsShow { target } => {
                crate::admin::AdminResponse::Target(self.state.admin_target(&target).map_err(
                    |error| {
                        rmcp::model::ErrorData::new(
                            ErrorCode::INVALID_PARAMS,
                            format!("showing target failed: {error:#}"),
                            None,
                        )
                    },
                )?)
            }
            crate::admin::AdminCommand::TargetsReconnect { target } => {
                crate::admin::AdminResponse::TargetAction(
                    self.state
                        .admin_reconnect_target(&target)
                        .map_err(|error| {
                            rmcp::model::ErrorData::new(
                                ErrorCode::INVALID_PARAMS,
                                format!("reconnecting target failed: {error:#}"),
                                None,
                            )
                        })?,
                )
            }
            crate::admin::AdminCommand::TargetsEvict { target } => {
                crate::admin::AdminResponse::TargetAction(
                    self.state.admin_evict_target(&target).map_err(|error| {
                        rmcp::model::ErrorData::new(
                            ErrorCode::INVALID_PARAMS,
                            format!("evicting target failed: {error:#}"),
                            None,
                        )
                    })?,
                )
            }
            crate::admin::AdminCommand::SessionsList { target } => {
                crate::admin::AdminResponse::Sessions(self.state.admin_sessions(target.as_deref()))
            }
            crate::admin::AdminCommand::SessionsShow { session_id } => {
                crate::admin::AdminResponse::Session(
                    self.state.admin_session(&session_id).map_err(|error| {
                        rmcp::model::ErrorData::new(
                            ErrorCode::INVALID_PARAMS,
                            crate::error_context::render(error).message,
                            None,
                        )
                    })?,
                )
            }
            crate::admin::AdminCommand::SessionsStop { session_id } => {
                crate::admin::AdminResponse::Stop(
                    self.state
                        .admin_stop_session(&session_id)
                        .await
                        .map_err(|error| {
                            let message = crate::error_context::domain_error(&error)
                                .map(crate::error_context::render)
                                .map_or_else(|| format!("{error:#}"), |error| error.message);
                            rmcp::model::ErrorData::new(
                                ErrorCode::INVALID_PARAMS,
                                format!("stopping exec session failed: {message}"),
                                None,
                            )
                        })?,
                )
            }
            crate::admin::AdminCommand::ForwardsList => {
                crate::admin::AdminResponse::Forwards(self.state.admin_forwards().await)
            }
            crate::admin::AdminCommand::ForwardsClose { forward_ids } => {
                crate::admin::AdminResponse::ForwardClose(
                    self.state
                        .admin_close_forwards(&forward_ids)
                        .await
                        .map_err(|error| {
                            rmcp::model::ErrorData::new(
                                ErrorCode::INVALID_PARAMS,
                                format!("closing forwards failed: {error:#}"),
                                None,
                            )
                        })?,
                )
            }
        };
        serde_json::to_value(result)
            .map(CustomResult)
            .map_err(|error| {
                rmcp::model::ErrorData::new(
                    ErrorCode::INTERNAL_ERROR,
                    format!("encoding admin response failed: {error}"),
                    None,
                )
            })
    }
}

#[cfg(test)]
mod tool_router_contract_tests {
    use std::sync::Arc;

    use super::BrokerServer;
    use crate::tools::registry::BrokerTool;

    #[test]
    fn tool_router_matches_registry_names() {
        let mut tools = crate::config::BrokerToolsConfig::default();
        tools.file.read = true;
        tools.file.write = true;
        tools.file.edit = true;
        let router = BrokerServer::tool_router(true, &tools);
        let mut actual: Vec<_> = router
            .list_all()
            .into_iter()
            .map(|tool| tool.name.into_owned())
            .collect();
        let mut expected: Vec<_> = BrokerTool::ALL
            .iter()
            .map(|tool| tool.mcp_name(true))
            .collect();
        actual.sort_unstable();
        expected.sort_unstable();
        assert_eq!(actual, expected);
    }

    #[test]
    fn tool_router_metadata_matches_registry() {
        let mut tools = crate::config::BrokerToolsConfig::default();
        tools.file.read = true;
        tools.file.write = true;
        tools.file.edit = true;
        let router = BrokerServer::tool_router(true, &tools);
        for tool in BrokerTool::ALL {
            let name = tool.mcp_name(true);
            let route = router.get(&name).expect("registered tool is routed");
            assert_eq!(route.description.as_deref(), Some(tool.description()));
            let read_only_hint = route
                .annotations
                .as_ref()
                .and_then(|annotations| annotations.read_only_hint);
            assert_eq!(read_only_hint, tool.read_only_hint());
        }
    }

    #[tokio::test]
    async fn default_server_hides_hidden_file_tools() {
        let root = tempfile::tempdir().unwrap();
        let sessions = crate::session_store::SessionStore::load_unlocked_for_test(
            root.path().join(crate::session_store::STORE_FILE_NAME),
            "broker-test",
            64,
        )
        .await
        .unwrap();
        let state = crate::BrokerState::new(crate::state::BrokerStateInit {
            broker_id: "test-broker".into(),
            admin_enabled: false,
            admin_password: None,
            enable_transfer_compression: true,
            exec_transcripts: None,
            local_endpoint: crate::state::LocalEndpoint::None,
            connection_rotate_after: None,
            disable_structured_content: false,
            prepend_tool_names: true,
            tools: Default::default(),
            port_forward_limits: Default::default(),
            sessions,
            state_lock: std::sync::Arc::new(
                remote_exec_host::state_lock::StateLock::acquire(root.path()).unwrap(),
            ),
            port_forwards: Default::default(),
            routes: Default::default(),
            reverse_transport: None,
        });
        let router = BrokerServer::shared_tool_router(&state);
        let names: std::collections::BTreeSet<_> = router
            .list_all()
            .into_iter()
            .map(|tool| tool.name.into_owned())
            .collect();

        assert!(!names.contains("remote_read"));
        assert!(!names.contains("remote_write"));
        assert!(!names.contains("remote_edit"));
    }

    #[tokio::test]
    async fn broker_servers_share_the_prebuilt_tool_router() {
        let root = tempfile::tempdir().unwrap();
        let sessions = crate::session_store::SessionStore::load_unlocked_for_test(
            root.path().join(crate::session_store::STORE_FILE_NAME),
            "broker-test",
            64,
        )
        .await
        .unwrap();
        let state = crate::BrokerState::new(crate::state::BrokerStateInit {
            broker_id: "test-broker".into(),
            admin_enabled: false,
            admin_password: None,
            enable_transfer_compression: true,
            exec_transcripts: None,
            local_endpoint: crate::state::LocalEndpoint::None,
            connection_rotate_after: None,
            disable_structured_content: false,
            prepend_tool_names: true,
            tools: Default::default(),
            port_forward_limits: Default::default(),
            sessions,
            state_lock: std::sync::Arc::new(
                remote_exec_host::state_lock::StateLock::acquire(root.path()).unwrap(),
            ),
            port_forwards: Default::default(),
            routes: Default::default(),
            reverse_transport: None,
        });
        let router = BrokerServer::shared_tool_router(&state);
        let first = BrokerServer::new(state.clone(), router.clone());
        let second = BrokerServer::new(state, router.clone());
        assert!(Arc::ptr_eq(&first.tool_router, &second.tool_router));
        assert!(Arc::ptr_eq(&router, &second.tool_router));
    }
}

async fn serve_stdio(
    state: crate::BrokerState,
    shutdown: impl std::future::Future<Output = ()> + Send,
) -> anyhow::Result<()> {
    tracing::info!("starting broker MCP stdio service");
    let tool_router = BrokerServer::shared_tool_router(&state);
    let server = BrokerServer::new(state.clone(), tool_router);
    let cancel = CancellationToken::new();
    let service = async {
        use rmcp::service::ServerInitializeError;
        let running = match server
            .serve_with_ct(
                crate::stdio::stdio().context("opening broker process stdio")?,
                cancel.clone(),
            )
            .await
        {
            Ok(running) => running,
            // EOF is also a normal stdio lifecycle boundary before initialize.
            Err(ServerInitializeError::ConnectionClosed(_)) => return Ok(()),
            Err(ServerInitializeError::Cancelled) if cancel.is_cancelled() => return Ok(()),
            Err(error) => return Err(error).context("starting broker MCP service"),
        };
        running
            .waiting()
            .await
            .context("waiting for broker MCP service")?;
        Ok(())
    };
    tokio::pin!(service);
    let result = tokio::select! {
        result = &mut service => result,
        _ = shutdown => {
            cancel.cancel();
            service.await
        }
    };
    crate::port_forward::close_all(&state.port_forwards).await;
    result?;
    tracing::info!("broker MCP stdio service stopped");
    Ok(())
}

pub async fn serve(
    state: crate::BrokerState,
    config: &crate::config::McpServerConfig,
    shutdown: impl std::future::Future<Output = ()> + Send,
) -> anyhow::Result<()> {
    match config {
        crate::config::McpServerConfig::Stdio => serve_stdio(state, shutdown).await,
        crate::config::McpServerConfig::StreamableHttp {
            listen,
            path,
            stateful,
            sse_keep_alive,
            sse_retry,
        } => {
            let listen = *listen;
            let stateful = *stateful;
            let sse_keep_alive = sse_keep_alive.as_duration();
            let sse_retry = sse_retry.as_duration();

            let cancellation_token = CancellationToken::new();
            let server_state = state.clone();
            let tool_router = BrokerServer::shared_tool_router(&state);
            let exec_attachment = Arc::new(crate::exec_streaming::Attachment::default());
            let service_attachment = exec_attachment.clone();
            let service: StreamableHttpService<
                _,
                rmcp::transport::streamable_http_server::session::local::LocalSessionManager,
            > = StreamableHttpService::new(
                move || {
                    Ok(BrokerServer::with_exec_attachment(
                        server_state.clone(),
                        tool_router.clone(),
                        service_attachment.clone(),
                    ))
                },
                Default::default(),
                StreamableHttpServerConfig::default()
                    .with_sse_keep_alive(sse_keep_alive)
                    .with_sse_retry(sse_retry)
                    .with_legacy_session_mode(stateful)
                    .with_cancellation_token(cancellation_token.child_token()),
            );
            let router = Router::new().nest_service(path.as_str(), service);
            let listener = tokio::net::TcpListener::bind(listen)
                .await
                .with_context(|| {
                    format!("binding broker MCP streamable HTTP listener on {listen}")
                })?;
            let local_addr = listener
                .local_addr()
                .context("reading broker listener address")?;

            tracing::info!(
                listen = %local_addr,
                path,
                stateful,
                sse_keep_alive_ms = sse_keep_alive.map(|d| d.as_millis() as u64),
                sse_retry_ms = sse_retry.map(|d| d.as_millis() as u64),
                "starting broker MCP streamable HTTP service"
            );

            let server = axum::serve(listener, router)
                .with_graceful_shutdown(cancellation_token.clone().cancelled_owned())
                .into_future();
            tokio::pin!(server);
            let result = tokio::select! {
                result = &mut server => result,
                _ = shutdown => {
                    cancellation_token.cancel();
                    server.await
                }
            }
            .context("running broker MCP streamable HTTP service");
            crate::port_forward::close_all(&state.port_forwards).await;
            result?;

            tracing::info!("broker MCP streamable HTTP service stopped");
            Ok(())
        }
    }
}

#[cfg(test)]
mod tests {
    use super::format_tool_error_without_logging;
    use crate::request_context::RequestContext;
    use remote_exec_proto::error::Error;
    use remote_exec_proto::id_tlv::extensions::ExtensionValue;
    use remote_exec_proto::rpc::RpcErrorCode;
    use remote_exec_proto::transfer::TransferFailure;
    use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;

    #[test]
    fn disabled_structured_output_does_not_serialize_the_result() {
        struct NoSerialization;
        impl serde::Serialize for NoSerialization {
            fn serialize<S: serde::Serializer>(&self, _: S) -> Result<S::Ok, S::Error> {
                panic!("disabled structured output must not build a DOM");
            }
        }

        let output = super::ToolCallOutput::text_result("text".into(), NoSerialization, false)
            .unwrap()
            .into_call_tool_result(false);
        assert_eq!(output.content[0].as_text().unwrap().text, "text");
        assert!(output.structured_content.is_none());
    }

    fn error_text(result: rmcp::model::CallToolResult) -> String {
        result.content[0]
            .as_text()
            .expect("text content")
            .text
            .to_string()
    }

    #[test]
    fn transfer_failure_text_includes_structured_diagnostics() {
        let error = Error::new(
            RpcErrorCode::Internal,
            "could not open the destination: permission denied",
        )
        .with_operation("transfer")
        .with_extension("side", ExtensionValue::string("destination"))
        .with_extension("phase", ExtensionValue::string("destination_open"))
        .with_extension("path", ExtensionValue::string("C:\\chi\\daemon.exe"))
        .with_extension("reason", ExtensionValue::string("permission_denied"));
        let failure = TransferFailure::unconfirmed(error, None);
        let text = error_text(format_tool_error_without_logging(
            anyhow::Error::new(failure),
            true,
            None,
        ));

        assert!(text.contains("Transfer phase: destination_open"), "{text}");
        assert!(
            text.contains("Transfer path: C:\\chi\\daemon.exe"),
            "{text}"
        );
        assert!(
            text.contains("Transfer reason: permission_denied"),
            "{text}"
        );
    }

    #[tokio::test]
    async fn tool_errors_include_request_context_and_preserve_suffix() {
        let context = RequestContext::new("exec_command");
        context.set_target(DEFAULT_TEST_TARGET);

        let text = crate::request_context::scope(context, async {
            error_text(format_tool_error_without_logging(
                anyhow::anyhow!("daemon unavailable"),
                true,
                crate::request_context::current().as_ref(),
            ))
        })
        .await;

        assert!(text.starts_with("request_id=req_"), "{text}");
        assert!(
            text.contains(" tool=exec_command target=builder-a: "),
            "{text}"
        );
        assert!(text.contains("internal_error"), "{text}");
        assert!(text.contains("daemon unavailable"), "{text}");
    }

    #[tokio::test]
    async fn tool_errors_omit_unknown_target_context() {
        let context = RequestContext::new("list_targets");

        let text = crate::request_context::scope(context, async {
            error_text(format_tool_error_without_logging(
                anyhow::anyhow!("bad list"),
                true,
                crate::request_context::current().as_ref(),
            ))
        })
        .await;

        assert!(text.starts_with("request_id=req_"), "{text}");
        assert!(text.contains(" tool=list_targets: "), "{text}");
        assert!(!text.contains(" target="), "{text}");
        assert!(text.contains("bad list"), "{text}");
    }

    #[tokio::test]
    async fn tool_errors_include_structured_content() {
        use remote_exec_proto::error::Error;
        use remote_exec_proto::rpc::RpcErrorCode;

        let context = RequestContext::new("read");
        let result = crate::request_context::scope(context, async {
            super::tool_error(Error::new(RpcErrorCode::SandboxDenied, "no"), true)
        })
        .await;

        assert_eq!(result.is_error, Some(true));
        let structured = result.structured_content.expect("structured error");
        assert_eq!(structured["error"]["code"], "sandbox_denied");
        assert_eq!(structured["error"]["kind"], "permission_denied");
        assert_eq!(structured["error"]["operation"], "read");
        assert!(
            structured["error"]["request_id"]
                .as_str()
                .expect("request id")
                .starts_with("req_")
        );
    }

    #[test]
    fn contextual_domain_projection_preserves_unknown_fields_and_classification() {
        use remote_exec_proto::error::Error;
        let mut future_extension = remote_exec_proto::id_tlv::extensions::Extensions::new();
        future_extension.insert(
            "value",
            remote_exec_proto::id_tlv::extensions::ExtensionValue::uint(17),
        );
        let mut original = Error::unknown("backend_paused", "native leaf cause").with_extension(
            "future_extension",
            remote_exec_proto::id_tlv::extensions::ExtensionValue::map(&future_extension).unwrap(),
        );
        original.retryable = true;
        original.retry_after_ms = Some(123);
        original.operation = Some("exec_write".into());
        let wrapped = anyhow::Error::new(original.clone())
            .context("writing terminal input")
            .context("write_stdin failed");
        let projected = super::extract_error(&wrapped);
        assert_eq!(projected, original);
        assert_eq!(
            super::extract_error(&anyhow::Error::new(original.clone())),
            original
        );
        let unknown_session = crate::state::unknown_process_error("sess_test");
        let projected = super::extract_error(
            &anyhow::Error::new(unknown_session.clone()).context("write_stdin failed"),
        );
        assert_eq!(projected, unknown_session);
        assert!(!projected.message.contains("write_stdin failed"));
    }

    #[test]
    fn tool_errors_skip_structured_serialization_when_disabled() {
        use remote_exec_proto::error::Error;
        use remote_exec_proto::rpc::RpcErrorCode;

        let result = super::tool_error(Error::new(RpcErrorCode::SandboxDenied, "no"), false);
        assert_eq!(result.is_error, Some(true));
        assert!(result.structured_content.is_none());
    }

    #[tokio::test]
    async fn write_stdin_operation_is_rendered_once_at_the_tool_boundary() {
        let context = RequestContext::new("write_stdin");
        let error = crate::state::unknown_process_error("sess_test");
        let result = crate::request_context::scope(context, async {
            format_tool_error_without_logging(
                anyhow::Error::new(error).context("write_stdin failed"),
                true,
                crate::request_context::current().as_ref(),
            )
        })
        .await;

        let text = result.content[0]
            .as_text()
            .expect("text content")
            .text
            .to_string();
        assert!(text.contains("tool=write_stdin"), "{text}");
        assert!(text.contains("Unknown process id sess_test"), "{text}");
        assert!(!text.contains("write_stdin failed"), "{text}");
        let structured = result.structured_content.expect("structured error");
        assert_eq!(structured["error"]["operation"], "write_stdin");
    }

    #[tokio::test]
    async fn tool_errors_omit_structured_content_when_disabled() {
        let result = super::finish_scoped_tool_call_named(
            "read".to_string(),
            false,
            Box::pin(async { Err(anyhow::anyhow!("boom")) }),
        )
        .await;

        assert_eq!(result.is_error, Some(true));
        assert!(result.structured_content.is_none());
        let text = error_text(result);
        assert!(text.contains("request_id=req_"), "{text}");
        assert!(text.contains("boom"), "{text}");
    }
}
