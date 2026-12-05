use remote_exec_proto::public::{
    ListTargetDaemonInfo, ListTargetEntry, ListTargetsInput, ListTargetsResult, TargetHealthStatus,
};

use crate::{mcp_server::ToolCallOutput, target::CachedTargetHealthStatus};

pub async fn list_targets(
    state: &crate::BrokerState,
    _input: ListTargetsInput,
) -> anyhow::Result<ToolCallOutput> {
    // list_targets can report multiple configured targets, including unavailable ones,
    // so a synthetic single-target request context would be misleading.
    let snapshots = state.target_status_snapshots().await;
    let mut targets = Vec::with_capacity(snapshots.len());
    for snapshot in snapshots {
        targets.push(ListTargetEntry {
            name: snapshot.name,
            healthy: snapshot.healthy,
            health_status: public_health_status(snapshot.health_status),
            daemon_info: snapshot.daemon_info.map(public_daemon_info),
        });
    }
    let text = format_targets_text(&targets);
    let reachable = targets
        .iter()
        .filter(|target| target.daemon_info.is_some())
        .count();
    tracing::info!(
        tool = "list_targets",
        configured_targets = targets.len(),
        reachable_targets = reachable,
        "list targets summarized"
    );

    ToolCallOutput::text_result(
        text,
        ListTargetsResult { targets },
        !state.disable_structured_content,
    )
}

fn public_daemon_info(
    info: std::sync::Arc<remote_exec_proto::rpc::TargetInfoResponse>,
) -> ListTargetDaemonInfo {
    ListTargetDaemonInfo::from_identity_and_capabilities(
        info.identity.clone(),
        &info.capabilities,
        info.supports_image_read,
    )
}

fn public_health_status(status: Option<CachedTargetHealthStatus>) -> TargetHealthStatus {
    match status {
        None => TargetHealthStatus::Unknown,
        Some(CachedTargetHealthStatus::Healthy) => TargetHealthStatus::Healthy,
        Some(CachedTargetHealthStatus::MaybeUnhealthy) => TargetHealthStatus::MaybeUnhealthy,
        Some(CachedTargetHealthStatus::Unhealthy) => TargetHealthStatus::Unhealthy,
    }
}

fn format_targets_text(targets: &[ListTargetEntry]) -> String {
    if targets.is_empty() {
        return "No configured targets.".to_string();
    }

    let lines = targets
        .iter()
        .map(
            |target| match (&target.health_status, &target.daemon_info) {
                (
                    TargetHealthStatus::Healthy | TargetHealthStatus::MaybeUnhealthy,
                    Some(info),
                ) => {
                    let status_label =
                        if matches!(&target.health_status, TargetHealthStatus::Healthy) {
                            "healthy"
                        } else {
                            "maybe unhealthy"
                        };
                    format!(
                        "- {}: {status_label}, {}/{}, host={}, version={}, exec={}, apply_patch={}, pty={}, forward_ports={}, file_tools={}, view_image={}, transfer_files={}",
                        target.name,
                        info.identity.platform.as_str(),
                        info.identity.arch.as_str(),
                        info.identity.hostname.as_str(),
                        info.identity.daemon_version.as_str(),
                        if info.supports_exec { "yes" } else { "no" },
                        if info.supports_apply_patch { "yes" } else { "no" },
                        if info.supports_pty { "yes" } else { "no" },
                        if info.supports_port_forward {
                            "yes"
                        } else {
                            "no"
                        },
                        if info.supports_file_tools { "yes" } else { "no" },
                        if info.supports_image_read { "yes" } else { "no" },
                        if info.supports_transfer { "yes" } else { "no" },
                    )
                }
                (TargetHealthStatus::MaybeUnhealthy, None) => {
                    format!("- {}: maybe unhealthy (no cached daemon info)", target.name)
                }
                (TargetHealthStatus::Unhealthy, Some(_)) => format!("- {}: unhealthy", target.name),
                (TargetHealthStatus::Unhealthy, None) => {
                    format!("- {}: unavailable (no cached daemon info)", target.name)
                }
                (TargetHealthStatus::Unknown, _) | (TargetHealthStatus::Healthy, None) => {
                    format!("- {}: unavailable (no cached daemon info)", target.name)
                }
            },
        )
        .collect::<Vec<_>>();

    format!("Configured targets:\n{}", lines.join("\n"))
}

#[cfg(test)]
mod tests {
    use remote_exec_proto::public::ListTargetsInput;

    use super::list_targets;
    use crate::{BrokerState, session_store::SessionStore, state::BrokerStateInit};

    #[tokio::test]
    async fn list_targets_returns_empty_text_and_array_for_empty_state() {
        let root = tempfile::tempdir().unwrap();
        let sessions = SessionStore::load_unlocked_for_test(
            root.path().join(crate::session_store::STORE_FILE_NAME),
            "broker-test",
            64,
        )
        .await
        .unwrap();
        let state = BrokerState::new(BrokerStateInit {
            broker_id: "test-broker".into(),
            admin_enabled: false,
            admin_password: None,
            enable_transfer_compression: true,
            exec_transcripts: None,
            local_endpoint: crate::state::LocalEndpoint::None,
            connection_rotate_after: None,
            disable_structured_content: false,
            prepend_tool_names: true,
            tools: crate::config::BrokerToolsConfig::default(),
            port_forward_limits: crate::port_forward::BrokerPortForwardLimits::default(),
            sessions,
            state_lock: std::sync::Arc::new(
                remote_exec_host::state_lock::StateLock::acquire(root.path()).unwrap(),
            ),
            port_forwards: crate::port_forward::PortForwardStore::default(),
            targets: Default::default(),
            reverse_transport: None,
        });

        let result = list_targets(&state, ListTargetsInput {}).await.unwrap();
        let call_result = result.into_call_tool_result(true);
        let text = call_result
            .content
            .iter()
            .filter_map(|content| content.as_text().map(|text| text.text.as_str()))
            .collect::<Vec<_>>()
            .join("\n");

        assert_eq!(text, "No configured targets.");
        assert_eq!(
            call_result.structured_content,
            Some(serde_json::json!({ "targets": [] }))
        );
    }
}
