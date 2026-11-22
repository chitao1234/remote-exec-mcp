use std::borrow::Cow;
use std::collections::BTreeSet;
use std::path::{Path, PathBuf};

use anyhow::Context;
use rmcp::{
    ClientHandler, RoleClient, ServiceExt,
    model::{
        CallToolRequestParams, CallToolResult, ClientInfo, ClientRequest, ContentBlock,
        CustomRequest, CustomResult, PaginatedRequestParams, ServerResult,
    },
    service::RunningService,
    transport::StreamableHttpClientTransport,
    transport::streamable_http_client::StreamableHttpClientTransportConfig,
};
use serde_json::{Map, Value};

use crate::tools::registry::BrokerTool;

#[derive(Debug, Clone)]
pub enum Connection {
    Config { config_path: PathBuf },
    StreamableHttp { url: String },
}

pub struct RemoteExecClient {
    transport: ClientTransport,
}

enum ClientTransport {
    Direct(DirectBrokerClient),
    Mcp(McpBrokerClient),
}

struct DirectBrokerClient {
    state: crate::BrokerState,
}

struct McpBrokerClient {
    service: RunningService<RoleClient, RemoteExecClientHandler>,
    tool_names: BTreeSet<String>,
}

impl RemoteExecClient {
    /// Close the client and wait for work owned by its broker runtime.
    pub async fn close(&mut self) -> anyhow::Result<()> {
        match &mut self.transport {
            ClientTransport::Direct(client) => {
                crate::port_forward::close_all(&client.state.port_forwards).await;
                client.state.shutdown_connections().await;
            }
            ClientTransport::Mcp(client) => {
                client.service.close().await?;
            }
        }
        Ok(())
    }

    pub async fn connect(connection: Connection) -> anyhow::Result<Self> {
        let transport = match connection {
            Connection::Config { config_path } => {
                ClientTransport::Direct(connect_direct(&config_path).await?)
            }
            Connection::StreamableHttp { url } => {
                ClientTransport::Mcp(connect_streamable_http(&url, None).await?)
            }
        };

        Ok(Self { transport })
    }

    pub async fn admin(
        connection: Connection,
        password: Option<&str>,
        command: crate::admin::AdminCommand,
    ) -> anyhow::Result<crate::admin::AdminResponse> {
        match connection {
            Connection::Config { config_path } => {
                let config = crate::config::BrokerConfig::load(config_path)
                    .await?
                    .into_inner();
                let configured_password =
                    config.admin.as_ref().map(|admin| admin.password.as_str());
                let password = password.or(configured_password).context(
                    "admin access requires [admin].password or REMOTE_EXEC_ADMIN_PASSWORD",
                )?;
                crate::admin_ipc::call_local(&config.broker_id, password, command).await
            }
            Connection::StreamableHttp { url } => {
                let password = password
                    .context("HTTP admin access requires REMOTE_EXEC_ADMIN_PASSWORD to be set")?;
                let mut client = connect_streamable_http(&url, Some(password)).await?;
                let params = crate::admin::AdminRequest {
                    command,
                    password: None,
                };
                let request = ClientRequest::CustomRequest(CustomRequest::new(
                    crate::admin::CUSTOM_METHOD,
                    Some(serde_json::to_value(params)?),
                ));
                let result = client.service.send_request(request).await?;
                client.service.close().await?;
                match result {
                    ServerResult::CustomResult(CustomResult(value)) => {
                        Ok(serde_json::from_value(value)?)
                    }
                    _ => anyhow::bail!("broker returned an unexpected admin response"),
                }
            }
        }
    }

    pub fn ensure_tool_available(&self, name: &str) -> anyhow::Result<()> {
        match &self.transport {
            ClientTransport::Direct(client) => client.ensure_tool_available(name),
            ClientTransport::Mcp(client) => client.ensure_tool_available(name),
        }
    }

    pub fn local_paths_use_client_cwd(&self) -> bool {
        matches!(&self.transport, ClientTransport::Direct(client)
            if !matches!(client.state.local_endpoint, crate::state::LocalEndpoint::Relay(_)))
    }

    pub async fn target_names(&self) -> anyhow::Result<BTreeSet<String>> {
        if let ClientTransport::Direct(client) = &self.transport {
            return Ok(client
                .state
                .target_status_snapshots()
                .await
                .into_iter()
                .map(|target| target.name)
                .collect());
        }

        self.ensure_tool_available("list_targets")?;
        let response = self
            .call_tool(
                "list_targets",
                &remote_exec_proto::public::ListTargetsInput::default(),
            )
            .await?;
        target_names_from_response(&response)
    }

    pub async fn call_tool<T>(&self, name: &str, arguments: &T) -> anyhow::Result<ToolResponse>
    where
        T: serde::Serialize + ?Sized,
    {
        let arguments = serde_json::to_value(arguments)
            .with_context(|| format!("serializing arguments for `{name}`"))?;
        let serde_json::Value::Object(arguments) = arguments else {
            anyhow::bail!("tool `{name}` arguments must serialize to a JSON object");
        };

        let result = match &self.transport {
            ClientTransport::Direct(client) => client.call_tool(name, arguments).await,
            ClientTransport::Mcp(client) => {
                let mcp_name = client.tool_name(name);
                let result = client
                    .service
                    .call_tool(
                        CallToolRequestParams::new(mcp_name.clone()).with_arguments(arguments),
                    )
                    .await
                    .with_context(|| format!("calling `{mcp_name}`"))?;
                ToolResponse::from_call_tool_result(result)
            }
        };

        Ok(result)
    }
}

fn target_names_from_response(response: &ToolResponse) -> anyhow::Result<BTreeSet<String>> {
    anyhow::ensure!(
        !response.is_error,
        "list-targets failed: {}",
        response.text_output()
    );
    if !response.structured_content.is_null() {
        let targets = response.structured_content["targets"]
            .as_array()
            .context("list-targets response must contain a targets array")?;
        return targets
            .iter()
            .map(|target| {
                target["name"]
                    .as_str()
                    .map(str::to_owned)
                    .context("list-targets entry is missing a target name")
            })
            .collect();
    }

    let output = response.text_output();
    let mut lines = output.trim_end_matches(['\r', '\n']).lines();
    match lines.next() {
        Some("No configured targets.") if lines.next().is_none() => Ok(BTreeSet::new()),
        Some("Configured targets:") if lines.clone().next().is_some() => lines
            .map(|line| {
                let entry = line
                    .strip_prefix("- ")
                    .context("unrecognized list-targets entry")?;
                let mut names = entry.match_indices(": ").filter_map(|(index, separator)| {
                    let status = &entry[index + separator.len()..];
                    (matches!(
                        status,
                        "unhealthy"
                            | "unavailable (no cached daemon info)"
                            | "maybe unhealthy (no cached daemon info)"
                    ) || status.starts_with("healthy, ")
                        || status.starts_with("maybe unhealthy, "))
                    .then_some(&entry[..index])
                });
                let name = names
                    .next()
                    .filter(|name| !name.is_empty())
                    .context("unrecognized list-targets entry")?;
                anyhow::ensure!(names.next().is_none(), "ambiguous list-targets entry");
                Ok(name.to_owned())
            })
            .collect(),
        _ => anyhow::bail!("unrecognized list-targets response"),
    }
}

#[derive(Debug, Clone)]
pub struct ToolResponse {
    pub is_error: bool,
    pub structured_content: serde_json::Value,
    pub raw_content: Vec<serde_json::Value>,
}

impl ToolResponse {
    pub fn from_call_tool_result(result: CallToolResult) -> Self {
        Self {
            is_error: result.is_error.unwrap_or(false),
            structured_content: result.structured_content.unwrap_or(serde_json::Value::Null),
            raw_content: result.content.into_iter().map(normalize_content).collect(),
        }
    }

    /// One canonical content owner; ordinary single-block text is borrowed.
    pub fn text_output(&self) -> Cow<'_, str> {
        let mut texts = self.raw_content.iter().filter_map(|content| {
            (content.get("type")?.as_str()? == "text").then(|| content.get("text")?.as_str())?
        });
        let Some(first) = texts.next() else {
            return Cow::Borrowed("");
        };
        let Some(second) = texts.next() else {
            return Cow::Borrowed(first);
        };
        let mut joined = String::with_capacity(first.len() + second.len() + 1);
        joined.push_str(first);
        joined.push('\n');
        joined.push_str(second);
        for text in texts {
            joined.push('\n');
            joined.push_str(text);
        }
        Cow::Owned(joined)
    }

    pub fn first_image_url(&self) -> Option<&str> {
        self.raw_content.iter().find_map(|content| {
            content
                .get("type")
                .and_then(serde_json::Value::as_str)
                .filter(|kind| *kind == "input_image")
                .and_then(|_| content.get("image_url"))
                .and_then(serde_json::Value::as_str)
        })
    }
}

#[derive(Debug, Clone, Default)]
struct RemoteExecClientHandler;

const CLIENT_NAME: &str = "remote-exec";

impl ClientHandler for RemoteExecClientHandler {
    fn get_info(&self) -> ClientInfo {
        let mut info = ClientInfo::default();
        info.client_info.name = CLIENT_NAME.to_string();
        info.client_info.version = env!("REMOTE_EXEC_BUILD_VERSION").to_string();
        info
    }
}

async fn connect_direct(config_path: &Path) -> anyhow::Result<DirectBrokerClient> {
    crate::install_crypto_provider()?;
    let config = crate::config::BrokerConfig::load(config_path).await?;
    let state = crate::build_state(config).await?;
    Ok(DirectBrokerClient { state })
}

async fn connect_streamable_http(
    url: &str,
    admin_password: Option<&str>,
) -> anyhow::Result<McpBrokerClient> {
    crate::broker_tls::ensure_broker_url_supported(url)?;
    crate::install_crypto_provider()?;
    let client = reqwest::Client::builder()
        .build()
        .context("building streamable HTTP reqwest client")?;
    let mut transport_config = StreamableHttpClientTransportConfig::with_uri(url.to_string());
    if let Some(password) = admin_password {
        transport_config = transport_config.auth_header(password.to_string());
    }
    let transport = StreamableHttpClientTransport::with_client(client, transport_config);
    let service = RemoteExecClientHandler
        .serve(transport)
        .await
        .context("connecting to broker over streamable HTTP")?;
    let tools = service
        .list_tools(Some(PaginatedRequestParams::default()))
        .await
        .context("listing broker MCP tools")?;

    Ok(McpBrokerClient {
        service,
        tool_names: tools
            .tools
            .into_iter()
            .map(|tool| tool.name.into_owned())
            .collect(),
    })
}

impl DirectBrokerClient {
    fn ensure_tool_available(&self, name: &str) -> anyhow::Result<()> {
        let Some(tool) = BrokerTool::from_name(name) else {
            anyhow::bail!("unknown remote-exec tool `{name}`");
        };
        anyhow::ensure!(
            tool.enabled_by_config(&self.state.tools),
            "{}",
            unavailable_tool_message(name)
        );
        Ok(())
    }

    async fn call_tool(&self, name: &str, arguments: Map<String, Value>) -> ToolResponse {
        ToolResponse::from_call_tool_result(
            BrokerTool::call_direct(
                &self.state,
                name,
                arguments,
                !self.state.disable_structured_content,
            )
            .await,
        )
    }
}

impl McpBrokerClient {
    fn tool_name(&self, name: &str) -> String {
        resolve_mcp_tool_name(&self.tool_names, name)
    }

    fn ensure_tool_available(&self, name: &str) -> anyhow::Result<()> {
        let mcp_name = self.tool_name(name);
        anyhow::ensure!(
            self.tool_names.contains(&mcp_name),
            "{}",
            unavailable_tool_message(name)
        );
        Ok(())
    }
}

fn unavailable_tool_message(name: &str) -> String {
    match name {
        "read" | "write" | "edit" => format!(
            "tool `{name}` is not enabled by the broker; set `tools.file.{name} = true` in the broker config to enable it"
        ),
        _ => format!(
            "tool `{name}` is not advertised by the broker; check the broker configuration and version"
        ),
    }
}

fn resolve_mcp_tool_name(tool_names: &BTreeSet<String>, name: &str) -> String {
    if tool_names.contains(name) {
        return name.to_string();
    }

    let prefixed = format!("remote_{name}");
    if tool_names.contains(&prefixed) {
        prefixed
    } else {
        name.to_string()
    }
}

impl serde::Serialize for ToolResponse {
    fn serialize<S: serde::Serializer>(&self, serializer: S) -> Result<S::Ok, S::Error> {
        use serde::ser::SerializeStruct;
        let mut result = serializer.serialize_struct("ToolResponse", 4)?;
        result.serialize_field("is_error", &self.is_error)?;
        result.serialize_field("text_output", &self.text_output())?;
        result.serialize_field("structured_content", &self.structured_content)?;
        result.serialize_field("raw_content", &self.raw_content)?;
        result.end()
    }
}

fn normalize_content(content: ContentBlock) -> serde_json::Value {
    match content {
        ContentBlock::Text(text) => Value::Object(Map::from_iter([
            ("type".into(), Value::String("text".into())),
            ("text".into(), Value::String(text.text)),
        ])),
        ContentBlock::Image(image) => {
            let mut url = image.data;
            url.insert_str(0, &format!("data:{};base64,", image.mime_type));
            Value::Object(Map::from_iter([
                ("type".into(), Value::String("input_image".into())),
                ("image_url".into(), Value::String(url)),
            ]))
        }
        other => serde_json::to_value(other).unwrap_or_else(|err| {
            tracing::warn!(error = %err, "failed to serialize raw MCP content");
            serde_json::json!({
                "type": "unsupported_content",
                "error": err.to_string(),
            })
        }),
    }
}

#[cfg(test)]
mod tests {
    use std::collections::BTreeSet;

    use super::{ToolResponse, resolve_mcp_tool_name, target_names_from_response};

    #[test]
    fn discovers_target_names_with_and_without_structured_content() {
        use rmcp::model::{CallToolResult, ContentBlock};

        let mut response = ToolResponse::from_call_tool_result(CallToolResult::success(vec![
            ContentBlock::text(
                "Configured targets:\n- 98: unavailable (no cached daemon info)\n- C: unhealthy\n- name: with colon: unhealthy",
            ),
        ]));
        assert_eq!(
            target_names_from_response(&response).unwrap(),
            BTreeSet::from(["98".into(), "C".into(), "name: with colon".into()])
        );
        response.structured_content = serde_json::json!({ "targets": [{ "name": "builder" }] });
        assert_eq!(
            target_names_from_response(&response).unwrap(),
            BTreeSet::from(["builder".into()])
        );
        response.is_error = true;
        assert!(target_names_from_response(&response).is_err());
    }

    #[test]
    fn text_projection_borrows_the_content_owner_and_preserves_cli_json_fields() {
        use super::ToolResponse;
        use rmcp::model::{CallToolResult, ContentBlock};

        let response =
            ToolResponse::from_call_tool_result(CallToolResult::success(vec![ContentBlock::text(
                "large text",
            )]));
        let text = response.text_output();
        assert!(matches!(text, std::borrow::Cow::Borrowed(_)));
        assert_eq!(
            text.as_ptr(),
            response.raw_content[0]["text"].as_str().unwrap().as_ptr()
        );
        let json = serde_json::to_value(&response).unwrap();
        assert_eq!(json["text_output"], "large text");
        assert_eq!(json["raw_content"][0]["text"], "large text");

        let response = ToolResponse::from_call_tool_result(CallToolResult::success(vec![
            ContentBlock::text("one"),
            ContentBlock::text("two"),
        ]));
        assert_eq!(response.text_output(), "one\ntwo");
        assert_eq!(
            serde_json::to_value(response).unwrap()["text_output"],
            "one\ntwo"
        );
    }

    #[test]
    fn resolves_prefixed_and_legacy_mcp_tool_names() {
        let prefixed = BTreeSet::from(["remote_exec_command".to_string()]);
        assert_eq!(
            resolve_mcp_tool_name(&prefixed, "exec_command"),
            "remote_exec_command"
        );
        assert_eq!(
            resolve_mcp_tool_name(&prefixed, "remote_exec_command"),
            "remote_exec_command"
        );

        let legacy = BTreeSet::from(["exec_command".to_string()]);
        assert_eq!(
            resolve_mcp_tool_name(&legacy, "exec_command"),
            "exec_command"
        );
    }
}
