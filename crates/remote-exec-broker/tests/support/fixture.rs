use rmcp::{
    ClientHandler, RoleClient,
    model::{CallToolRequestParams, CallToolResult, ClientConfig},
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
    pub async fn restart(&mut self) {
        self.client.close().await.unwrap();
        self.client =
            super::spawners::spawn_broker_child(&self._tempdir.path().join("broker.toml")).await;
    }

    pub async fn shutdown(mut self) {
        tokio::time::timeout(std::time::Duration::from_secs(15), self.client.close())
            .await
            .expect("broker fixture shutdown exceeded 15s")
            .expect("broker fixture shutdown failed");
    }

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

    pub fn forward_stub(&self) -> std::sync::Arc<super::forward_stub::ForwardStub> {
        self.stub_state.forward.clone()
    }

    pub fn block_exec_release_after_retryable_error(&self) {
        self.stub_state
            .exec_release_unavailable_once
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

    pub fn set_exec_profile_output_bytes(&self, bytes: usize) {
        super::stub_daemon::set_exec_profile_output_bytes(&self.stub_state, bytes);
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
        cancellable_tool_call(&self.client, name, arguments).await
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
        cancel_tool_call_and_wait(&self.client, request, reason).await;
    }

    pub fn block_exec_attach(&self, blocked: bool) {
        self.stub_state.exec_attach_blocked.send_replace(blocked);
    }

    pub async fn set_exec_start_delay(&self, delay: std::time::Duration) {
        *self.stub_state.exec_start_delay.lock().await = delay;
    }

    pub async fn target_info_call_count(&self) -> usize {
        self.stub_state.metadata_calls().await
    }

    pub async fn set_welcome_daemon_id(&self, daemon_id: &str) {
        self.stub_state.set_welcome_identity(daemon_id).await;
    }

    pub fn local_workdir(&self) -> std::path::PathBuf {
        self._tempdir.path().join("local-work")
    }

    pub async fn call_tool(&self, name: &str, arguments: serde_json::Value) -> ToolResult {
        let result = self.raw_call_tool(name, arguments).await;
        assert!(
            !result.is_error,
            "expected successful tool call, got {}",
            result.text_output()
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
}

pub async fn cancellable_tool_call(
    client: &RunningService<RoleClient, DummyClientHandler>,
    name: &str,
    arguments: serde_json::Value,
) -> rmcp::service::RequestHandle<RoleClient> {
    client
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

/// Wait for the server to process cancellation using an ordered MCP ping.
pub async fn cancel_tool_call_and_wait(
    client: &RunningService<RoleClient, DummyClientHandler>,
    request: rmcp::service::RequestHandle<RoleClient>,
    reason: &str,
) {
    request.cancel(Some(reason.to_owned())).await.unwrap();
    tokio::time::timeout(
        std::time::Duration::from_secs(2),
        client.send_request(rmcp::model::ClientRequest::PingRequest(
            rmcp::model::PingRequest::default(),
        )),
    )
    .await
    .expect("server did not process the cancellation barrier")
    .unwrap();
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
            result.text_output(),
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
            result.text_output(),
            result.structured_content,
            serde_json::Value::Array(result.raw_content.clone())
        );
        result.text_output().into_owned()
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

    pub async fn set_malformed_exec_write_missing_instance_id(&self) {
        set_exec_write_behavior(
            &self.stub_state,
            ExecWriteBehavior::MalformedMissingInstanceId,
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

pub struct ToolResult(remote_exec_broker::ToolResponse);

impl std::ops::Deref for ToolResult {
    type Target = remote_exec_broker::ToolResponse;
    fn deref(&self) -> &Self::Target {
        &self.0
    }
}

impl ToolResult {
    pub fn from_call_tool_result(result: CallToolResult) -> Self {
        assert!(
            result.meta.is_none(),
            "tool responses should not populate MCP _meta"
        );
        Self(remote_exec_broker::ToolResponse::from_call_tool_result(
            result,
        ))
    }

    pub fn into_response(self) -> remote_exec_broker::ToolResponse {
        self.0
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

#[derive(Debug, Clone, Default)]
pub struct DummyClientHandler;

impl ClientHandler for DummyClientHandler {
    fn get_info(&self) -> ClientConfig {
        ClientConfig::default()
    }
}
