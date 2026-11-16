use rmcp::{
    ClientHandler, RoleClient,
    model::{CallToolRequestParams, CallToolResult, ClientInfo, ContentBlock},
    service::RunningService,
};
use tempfile::TempDir;

use super::stub_daemon::{
    ExecStartBehavior, ExecWriteBehavior, StubDaemonState, StubFileEditResponse,
    StubFileReadResponse, StubFileWriteResponse, StubImageReadResponse, set_exec_start_behavior,
    set_exec_write_behavior, set_file_edit_response, set_file_read_response,
    set_file_write_response, set_image_read_response,
};
use super::test_helpers::DEFAULT_TEST_TARGET;

pub struct BrokerFixture {
    pub _tempdir: TempDir,
    pub client: RunningService<RoleClient, DummyClientHandler>,
    pub(crate) stub_state: StubDaemonState,
}

impl BrokerFixture {
    pub fn block_transcript(
        &self,
        kind: Option<remote_exec_proto::generated::contract::MessageKind>,
    ) {
        self.stub_state.transcript_blocked.send_replace(kind);
    }

    pub fn reject_transcript(
        &self,
        kind: Option<remote_exec_proto::generated::contract::MessageKind>,
    ) {
        self.stub_state.transcript_rejected.send_replace(kind);
    }

    pub fn transcript_open_count(&self) -> usize {
        self.stub_state
            .transcript_open_calls
            .load(std::sync::atomic::Ordering::Acquire)
    }

    pub fn transcript_append_count(&self) -> usize {
        self.stub_state
            .transcript_append_calls
            .load(std::sync::atomic::Ordering::Acquire)
    }

    pub fn transcript_read_count(&self) -> usize {
        self.stub_state
            .transcript_read_calls
            .load(std::sync::atomic::Ordering::Acquire)
    }

    pub fn forward_stub(&self) -> std::sync::Arc<super::forward_stub::ForwardStub> {
        self.stub_state.forward.clone()
    }

    pub fn block_exec_release_after_unknown(&self) {
        self.stub_state
            .exec_release_unknown
            .store(true, std::sync::atomic::Ordering::Release);
        self.stub_state.exec_release_blocked.send_replace(true);
    }
    pub fn unblock_exec_release(&self) {
        self.stub_state.exec_release_blocked.send_replace(false);
    }
    pub fn exec_release_calls(&self) -> usize {
        self.stub_state
            .exec_release_calls
            .load(std::sync::atomic::Ordering::Acquire)
    }
    pub async fn set_exec_zero_output(&self) {
        set_exec_start_behavior(&self.stub_state, ExecStartBehavior::ZeroOutput).await;
    }

    pub fn exec_session_active(&self) -> bool {
        self.stub_state
            .exec_active
            .load(std::sync::atomic::Ordering::Acquire)
    }

    pub fn exec_attach_count(&self) -> usize {
        self.stub_state
            .exec_attach_calls
            .load(std::sync::atomic::Ordering::Acquire)
    }

    pub fn exec_terminate_count(&self) -> usize {
        self.stub_state
            .exec_terminate_calls
            .load(std::sync::atomic::Ordering::Acquire)
    }

    pub fn exec_initial_ack_count(&self) -> usize {
        self.stub_state
            .exec_initial_ack_calls
            .load(std::sync::atomic::Ordering::Acquire)
    }

    pub fn finish_exec_session(&self) {
        self.stub_state.exec_finished.send_replace(true);
    }

    pub async fn cancellable_tool_call(
        &self,
        name: &str,
        arguments: serde_json::Value,
    ) -> rmcp::service::RequestHandle<RoleClient> {
        self.client
            .send_cancellable_request(
                rmcp::model::ClientRequest::CallToolRequest(rmcp::model::CallToolRequest::new(
                    CallToolRequestParams::new(mcp_tool_name(name))
                        .with_arguments(arguments.as_object().unwrap().clone()),
                )),
                rmcp::service::PeerRequestOptions::no_options(),
            )
            .await
            .unwrap()
    }

    /// The following MCP ping is an ordered transport barrier: the server has
    /// processed the cancellation notification before acknowledging that ping.
    /// rmcp resolves the local request handle as Cancelled as soon as it sends
    /// the notification, so that local result is not a server acknowledgement.
    pub async fn cancel_tool_call_and_wait(
        &self,
        request: rmcp::service::RequestHandle<RoleClient>,
        reason: &str,
    ) {
        request.cancel(Some(reason.to_owned())).await.unwrap();
        tokio::time::timeout(
            std::time::Duration::from_secs(2),
            self.client
                .send_request(rmcp::model::ClientRequest::PingRequest(
                    rmcp::model::PingRequest::default(),
                )),
        )
        .await
        .expect("server did not process the cancellation barrier")
        .unwrap();
    }

    pub async fn set_exec_attach_delay(&self, delay: std::time::Duration) {
        *self.stub_state.exec_attach_delay.lock().await = delay;
    }

    pub fn block_exec_attach(&self, blocked: bool) {
        self.stub_state.exec_attach_blocked.send_replace(blocked);
    }

    pub async fn set_exec_start_delay(&self, delay: std::time::Duration) {
        *self.stub_state.exec_start_delay.lock().await = delay;
    }

    pub async fn target_info_call_count(&self) -> usize {
        *self.stub_state.target_info_calls.lock().await
    }

    pub async fn set_welcome_daemon_id(&self, daemon_id: &str) {
        *self.stub_state.welcome_daemon_id.lock().await = daemon_id.to_string();
    }

    pub fn local_workdir(&self) -> std::path::PathBuf {
        self._tempdir.path().join("local-work")
    }

    pub async fn call_tool(&self, name: &str, arguments: serde_json::Value) -> ToolResult {
        let result = self.raw_call_tool(name, arguments).await;
        assert!(
            !result.is_error,
            "expected successful tool call, got {}",
            result.text_output
        );
        result
    }

    pub async fn raw_call_tool(&self, name: &str, arguments: serde_json::Value) -> ToolResult {
        let name = mcp_tool_name(name);
        let result = self
            .client
            .call_tool(
                CallToolRequestParams::new(name)
                    .with_arguments(arguments.as_object().unwrap().clone()),
            )
            .await
            .unwrap();

        ToolResult::from_call_tool_result(result)
    }

    pub async fn open_remote_tcp_forward(&self, connect_endpoint: &str) -> ToolResult {
        self.call_tool(
            "forward_ports",
            serde_json::json!({
                "action": "open",
                "listen_side": DEFAULT_TEST_TARGET,
                "connect_side": "local",
                "forwards": [{
                    "listen_endpoint": "127.0.0.1:0",
                    "connect_endpoint": connect_endpoint,
                    "protocol": "tcp"
                }]
            }),
        )
        .await
    }
}

pub fn mcp_tool_name(name: &str) -> String {
    if name.starts_with("remote_") {
        name.to_string()
    } else {
        format!("remote_{name}")
    }
}

#[allow(dead_code, reason = "Shared across broker integration test crates")]
impl BrokerFixture {
    pub async fn raw_tool_result(&self, name: &str, arguments: serde_json::Value) -> ToolResult {
        self.raw_call_tool(name, arguments).await
    }

    pub async fn call_tool_error_result(
        &self,
        name: &str,
        arguments: serde_json::Value,
    ) -> ToolResult {
        let result = self.raw_call_tool(name, arguments).await;
        assert!(
            result.is_error,
            "expected tool error, text={}, structured={}, raw={}",
            result.text_output,
            result.structured_content,
            serde_json::Value::Array(result.raw_content.clone())
        );
        result
    }

    pub async fn call_tool_error(&self, name: &str, arguments: serde_json::Value) -> String {
        let result = self.raw_call_tool(name, arguments).await;
        assert!(
            result.is_error,
            "expected tool error, text={}, structured={}, raw={}",
            result.text_output,
            result.structured_content,
            serde_json::Value::Array(result.raw_content.clone())
        );
        result.text_output
    }

    pub async fn exec_start_calls(&self) -> usize {
        *self.stub_state.exec_start_calls.lock().await
    }

    pub async fn last_patch_request(&self) -> Option<remote_exec_proto::rpc::PatchApplyRequest> {
        self.stub_state.last_patch_request.lock().await.clone()
    }

    pub async fn last_file_read_request(&self) -> Option<remote_exec_proto::rpc::FileReadRequest> {
        self.stub_state.last_file_read_request.lock().await.clone()
    }

    pub async fn last_file_write_request(
        &self,
    ) -> Option<remote_exec_proto::rpc::FileWriteRequest> {
        self.stub_state.last_file_write_request.lock().await.clone()
    }

    pub async fn last_file_edit_request(&self) -> Option<remote_exec_proto::rpc::FileEditRequest> {
        self.stub_state.last_file_edit_request.lock().await.clone()
    }

    pub async fn last_exec_write_request(
        &self,
    ) -> Option<remote_exec_proto::rpc::ExecWriteRequest> {
        self.stub_state.last_exec_write_request.lock().await.clone()
    }

    pub async fn set_image_read_response(&self, response: StubImageReadResponse) {
        set_image_read_response(&self.stub_state, response).await;
    }

    pub async fn set_file_read_response(&self, response: StubFileReadResponse) {
        set_file_read_response(&self.stub_state, response).await;
    }

    pub async fn set_file_write_response(&self, response: StubFileWriteResponse) {
        set_file_write_response(&self.stub_state, response).await;
    }

    pub async fn set_file_edit_response(&self, response: StubFileEditResponse) {
        set_file_edit_response(&self.stub_state, response).await;
    }

    pub async fn set_exec_start_warnings(
        &self,
        warnings: Vec<remote_exec_proto::rpc::ExecWarning>,
    ) {
        *self.stub_state.exec_start_warnings.lock().await = warnings;
    }

    pub async fn set_exec_capture_failure(&self, first_event: bool) {
        set_exec_start_behavior(
            &self.stub_state,
            if first_event {
                ExecStartBehavior::CaptureFailureFirst
            } else {
                ExecStartBehavior::CaptureFailure
            },
        )
        .await;
    }

    pub async fn set_exec_replay_gap(&self) {
        set_exec_start_behavior(&self.stub_state, ExecStartBehavior::ReplayGap).await;
    }

    pub async fn set_malformed_exec_start_missing_session_id(&self) {
        set_exec_start_behavior(
            &self.stub_state,
            ExecStartBehavior::RunningMissingDaemonSessionId,
        )
        .await;
    }

    pub async fn set_malformed_exec_write_missing_exit_code(&self) {
        set_exec_write_behavior(
            &self.stub_state,
            ExecWriteBehavior::MalformedCompletedMissingExitCode,
        )
        .await;
    }

    pub async fn set_stub_daemon_instance_id(&self, daemon_instance_id: &str) {
        *self.stub_state.daemon_instance_id.lock().await = daemon_instance_id.to_string();
    }

    pub async fn stub_daemon_session_id(&self) -> String {
        self.stub_state.daemon_session_id.lock().await.clone()
    }

    pub async fn set_stub_daemon_session_id(&self, daemon_session_id: &str) {
        *self.stub_state.daemon_session_id.lock().await = daemon_session_id.to_string();
    }

    pub async fn assert_no_stub_task_panics(&self) {
        super::stub_daemon::assert_no_stub_task_panics(&self.stub_state).await;
    }

    pub async fn start_running_session(&self) -> String {
        let result = self
            .call_tool(
                "exec_command",
                serde_json::json!({
                    "target": DEFAULT_TEST_TARGET,
                    "cmd": "printf ready; sleep 2",
                    "tty": true,
                    "yield_time_ms": 10
                }),
            )
            .await;

        result.structured_content["session_id"]
            .as_str()
            .expect("running session")
            .to_string()
    }
}

pub struct ToolResult {
    pub is_error: bool,
    pub text_output: String,
    pub structured_content: serde_json::Value,
    pub raw_content: Vec<serde_json::Value>,
}

impl ToolResult {
    pub fn from_call_tool_result(result: CallToolResult) -> Self {
        assert!(
            result.meta.is_none(),
            "tool responses should not populate MCP _meta"
        );
        let text_output = result
            .content
            .iter()
            .filter_map(|content| content.as_text().map(|text| text.text.as_str()))
            .collect::<Vec<_>>()
            .join("\n");
        let raw_content = result.content.iter().map(normalize_content).collect();

        Self {
            is_error: result.is_error.unwrap_or(false),
            text_output,
            structured_content: result.structured_content.unwrap_or(serde_json::Value::Null),
            raw_content,
        }
    }

    pub fn forward_id(&self) -> String {
        self.structured_content["forwards"][0]["forward_id"]
            .as_str()
            .expect("forward result should include forward_id")
            .to_string()
    }

    pub fn listen_endpoint(&self) -> String {
        self.structured_content["forwards"][0]["listen_endpoint"]
            .as_str()
            .expect("forward result should include listen_endpoint")
            .to_string()
    }
}

fn normalize_content(content: &ContentBlock) -> serde_json::Value {
    if let Some(text) = content.as_text() {
        return serde_json::json!({
            "type": "text",
            "text": text.text,
        });
    }

    if let Some(image) = content.as_image() {
        return serde_json::json!({
            "type": "input_image",
            "image_url": format!("data:{};base64,{}", image.mime_type, image.data),
        });
    }

    serde_json::to_value(content).unwrap()
}

#[derive(Debug, Clone, Default)]
pub struct DummyClientHandler;

impl ClientHandler for DummyClientHandler {
    fn get_info(&self) -> ClientInfo {
        ClientInfo::default()
    }
}
