//! Real stdio broker process shared by reverse-daemon fixtures.

use std::net::SocketAddr;
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::time::Duration;

use anyhow::Context;
use remote_exec_broker::ToolResponse;
use rmcp::{RoleClient, ServiceExt, model::CallToolRequestParams, service::RunningService};
use serde::Serialize;

use super::blocking_child_process::BlockingChildProcess;
use super::fixture::{DummyClientHandler, ToolResult, mcp_tool_name};

const PROCESS_TIMEOUT: Duration = Duration::from_secs(15);

pub struct BrokerProcess {
    pub client: RunningService<RoleClient, DummyClientHandler>,
    log_path: PathBuf,
}

impl BrokerProcess {
    pub async fn spawn(config_path: &Path, log_path: &Path) -> Self {
        let mut command = tokio::process::Command::new(env!("CARGO_BIN_EXE_remote-exec-broker"));
        command
            .arg(config_path)
            .env("REMOTE_EXEC_LOG", "warn,remote_exec_broker=info")
            .stderr(Stdio::from(std::fs::File::create(log_path).unwrap()));
        let transport = BlockingChildProcess::spawn(command).unwrap();
        let client = tokio::time::timeout(PROCESS_TIMEOUT, DummyClientHandler.serve(transport))
            .await
            .expect("broker MCP initialization timed out")
            .unwrap();
        Self {
            client,
            log_path: log_path.to_owned(),
        }
    }

    pub fn logs(&self) -> String {
        std::fs::read_to_string(&self.log_path).expect("read broker fixture log")
    }

    pub fn reverse_addr(&self) -> SocketAddr {
        self.reverse_listener_addr("default")
    }

    pub fn reverse_listener_addr(&self, name: &str) -> SocketAddr {
        // MCP initialize completes after build_state binds and logs each listener.
        let logs = self.logs();
        logs.lines()
            .filter(|line| {
                line.contains("broker reverse listener bound")
                    && line.split_whitespace().any(|field| {
                        field
                            .strip_prefix("listener=")
                            .map(|name| name.trim_matches('"'))
                            == Some(name)
                    })
            })
            .find_map(|line| {
                let start = line.find("listen=")? + "listen=".len();
                line[start..]
                    .split_whitespace()
                    .next()?
                    .trim_matches('"')
                    .parse()
                    .ok()
            })
            .unwrap_or_else(|| {
                panic!("broker did not report the address of reverse listener {name}:\n{logs}")
            })
    }

    pub async fn call_tool<T: Serialize + ?Sized>(
        &self,
        name: &str,
        arguments: &T,
    ) -> anyhow::Result<ToolResponse> {
        let arguments = serde_json::to_value(arguments)?;
        let result = tokio::time::timeout(
            PROCESS_TIMEOUT,
            self.client.call_tool(
                CallToolRequestParams::new(mcp_tool_name(name))
                    .with_arguments(arguments.as_object().expect("MCP tool arguments").clone()),
            ),
        )
        .await
        .unwrap_or_else(|_| panic!("broker `{name}` did not finish:\n{}", self.logs()))?;
        let result = ToolResult::from_call_tool_result(result);
        Ok(result.into_response())
    }

    pub async fn close(&mut self) -> anyhow::Result<()> {
        tokio::time::timeout(PROCESS_TIMEOUT, self.client.close())
            .await
            .with_context(|| format!("broker did not complete shutdown:\n{}", self.logs()))?
            .with_context(|| format!("broker shutdown failed:\n{}", self.logs()))?;
        Ok(())
    }
}
