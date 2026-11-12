mod support;

use axum::http::StatusCode;
use image::{ImageBuffer, Rgba};
use remote_exec_proto::rpc::{RpcErrorBody, RpcErrorCode};
use remote_exec_test_support::test_helpers::{
    DEFAULT_TEST_TARGET, TEST_BEARER_SECRET, XP_TEST_TARGET, utf16le_bom_bytes,
};
use rmcp::model::PaginatedRequestParams;

#[tokio::test]
async fn apply_patch_returns_plain_text_without_structured_output() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let result = fixture
        .call_tool(
            "apply_patch",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "input": "*** Begin Patch\n*** Add File: hello.txt\n+hello\n*** End Patch\n",
                "workdir": "."
            }),
        )
        .await;

    assert!(
        result
            .text_output
            .contains("Success. Updated the following files:")
    );
    assert_eq!(result.structured_content, serde_json::Value::Null);
}

#[tokio::test]
async fn apply_patch_forwards_to_explicitly_enabled_insecure_http_target() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let result = fixture
        .call_tool(
            "apply_patch",
            serde_json::json!({
                "target": XP_TEST_TARGET,
                "input": "*** Begin Patch\n*** Add File: hello.txt\n+hello xp\n*** End Patch\n",
            }),
        )
        .await;

    assert!(
        result
            .text_output
            .contains("Success. Updated the following files:")
    );
    assert_eq!(result.structured_content, serde_json::Value::Null);
    assert_eq!(
        fixture
            .last_patch_request()
            .await
            .expect("patch request")
            .patch,
        "*** Begin Patch\n*** Add File: hello.txt\n+hello xp\n*** End Patch\n"
    );
}

#[tokio::test]
async fn apply_patch_forwards_to_http_target_with_bearer_auth() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_http_auth(TEST_BEARER_SECRET).await;
    let result = fixture
        .call_tool(
            "apply_patch",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "input": "*** Begin Patch\n*** Add File: hello.txt\n+hello auth\n*** End Patch\n",
            }),
        )
        .await;

    assert!(
        result
            .text_output
            .contains("Success. Updated the following files:")
    );
    assert_eq!(
        fixture
            .last_patch_request()
            .await
            .expect("patch request")
            .patch,
        "*** Begin Patch\n*** Add File: hello.txt\n+hello auth\n*** End Patch\n"
    );
}

#[tokio::test]
async fn malformed_patch_footer_is_rejected_by_stub_daemon() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;

    let error = fixture
        .call_tool_error(
            "apply_patch",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "input": "*** Begin Patch\n*** Add File: missing-footer.txt\n+hello\n"
            }),
        )
        .await;

    assert!(
        error.contains("invalid patch footer"),
        "unexpected malformed patch footer error: {error}"
    );
}

#[tokio::test]
async fn list_targets_returns_cached_daemon_info_and_null_for_unavailable_targets() {
    let fixture = support::spawners::spawn_broker_with_reverse_ordered_targets().await;
    let result = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;

    assert!(result.text_output.contains("- builder-a: healthy"));
    assert!(result.text_output.contains("- builder-b: maybe unhealthy"));
    assert!(result.text_output.contains("- local:"));
    let targets = result.structured_content["targets"].as_array().unwrap();
    let remote: Vec<_> = targets
        .iter()
        .filter(|target| target["name"] != "local")
        .cloned()
        .collect();
    assert_eq!(
        remote,
        serde_json::json!([
            {
                "name": DEFAULT_TEST_TARGET,
                "healthy": true,
                "health_status": "healthy",
                "daemon_info": {
                    "daemon_version": "0.1.0",
                    "hostname": "builder-a-host",
                    "platform": "linux",
                    "arch": "x86_64",
                    "supports_exec": true,
                    "supports_apply_patch": true,
                    "supports_pty": true,
                    "supports_port_forward": false,
                    "transfer_stream_protocol_version": 2,
                    "file_tool_protocol_version": 1
                }
            },
            {
                "name": "builder-b",
                "healthy": false,
                "health_status": "maybe_unhealthy",
                "daemon_info": null
            }
        ])
        .as_array()
        .unwrap()
        .clone()
    );
    assert!(targets.iter().any(|target| target["name"] == "local"
        && target["daemon_info"]["supports_exec"] == serde_json::json!(false)
        && target["daemon_info"]["supports_apply_patch"] == serde_json::json!(false)));
}

#[tokio::test]
async fn list_targets_omits_structured_content_when_broker_disables_it() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_and_structured_content_disabled().await;
    let result = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;

    assert!(
        result
            .text_output
            .starts_with("Configured targets:\n- builder-a: healthy")
    );
    assert!(result.text_output.contains("- local:"));
    assert_eq!(result.structured_content, serde_json::Value::Null);
}

#[tokio::test]
async fn list_targets_formats_windows_metadata_and_truthful_pty_support() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_platform("windows", false).await;
    let result = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;

    assert!(result.text_output.contains(
        "- builder-a: healthy, windows/x86_64, host=builder-a-host, version=0.1.0, exec=yes, apply_patch=yes, pty=no, forward_ports=no"
    ));
    assert!(result.text_output.contains("- local:"));
}

#[tokio::test]
async fn list_targets_reports_version_checked_port_forward_support() {
    let fixture = support::spawners::spawn_broker_with_stub_port_forward_version(4).await;
    let result = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;

    assert_eq!(
        result.structured_content["targets"][0]["daemon_info"]["supports_port_forward"],
        serde_json::json!(true)
    );
    assert!(
        result.structured_content["targets"][0]["daemon_info"]
            .get("port_forward_protocol_version")
            .is_none()
    );
    assert!(
        result.text_output.contains("forward_ports=yes")
            && !result.text_output.contains("forward_protocol"),
        "unexpected text: {}",
        result.text_output
    );
}

#[tokio::test]
async fn list_targets_rejects_port_forward_support_without_v4_protocol() {
    let fixture = support::spawners::spawn_broker_with_stub_port_forward_version(3).await;
    let result = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;

    assert_eq!(
        result.structured_content["targets"][0]["daemon_info"]["supports_port_forward"],
        serde_json::json!(false)
    );
    assert!(
        result.structured_content["targets"][0]["daemon_info"]
            .get("port_forward_protocol_version")
            .is_none()
    );
    assert!(
        result.text_output.contains("forward_ports=no")
            && !result.text_output.contains("forward_protocol"),
        "unexpected text: {}",
        result.text_output
    );
}

#[tokio::test]
async fn list_targets_includes_enabled_local_target() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let result = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;

    assert_eq!(result.structured_content["targets"][0]["name"], "local");
    assert_eq!(result.structured_content["targets"][0]["healthy"], true);
    assert_eq!(
        result.structured_content["targets"][0]["daemon_info"]["platform"],
        std::env::consts::OS
    );
    assert!(
        result
            .text_output
            .starts_with("Configured targets:\n- local:"),
        "unexpected text output: {}",
        result.text_output
    );
}

#[tokio::test]
async fn apply_patch_runs_against_enabled_local_target() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let workdir = fixture.local_workdir();
    let result = fixture
        .call_tool(
            "apply_patch",
            serde_json::json!({
                "target": "local",
                "input": "*** Begin Patch\n*** Add File: hello.txt\n+hello local\n*** End Patch\n",
                "workdir": workdir.display().to_string()
            }),
        )
        .await;

    assert!(
        result
            .text_output
            .contains("Success. Updated the following files:")
    );
    assert_eq!(
        std::fs::read_to_string(workdir.join("hello.txt")).unwrap(),
        "hello local\n"
    );
}

#[tokio::test]
async fn local_relay_routes_patch_and_image_to_backing_remote() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_and_extra_config("local = \"builder-a\"")
            .await;

    let patch = fixture
        .call_tool(
            "apply_patch",
            serde_json::json!({
                "target": "local",
                "input": "*** Begin Patch\n*** Add File: relay.txt\n+relay\n*** End Patch\n",
                "workdir": "/relay"
            }),
        )
        .await;
    assert!(patch.text_output.contains("Success."));
    assert_eq!(
        fixture.last_patch_request().await.unwrap().workdir,
        Some("/relay".to_string())
    );

    let image = fixture
        .call_tool(
            "view_image",
            serde_json::json!({
                "target": "local",
                "path": "/relay/chart.png",
                "detail": "original"
            }),
        )
        .await;
    assert_eq!(image.structured_content["target"], "local");
    assert_eq!(image.raw_content[0]["type"], "input_image");
}

#[tokio::test]
async fn apply_patch_local_target_preserves_earlier_updates_after_later_failure() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let workdir = fixture.local_workdir();
    let path = workdir.join("first.txt");
    std::fs::write(&path, "before\n").unwrap();

    let result = fixture
        .raw_tool_result(
            "apply_patch",
            serde_json::json!({
                "target": "local",
                "input": concat!(
                    "*** Begin Patch\n",
                    "*** Update File: first.txt\n",
                    "@@\n",
                    "-before\n",
                    "+after\n",
                    "*** Delete File: missing.txt\n",
                    "*** End Patch\n",
                ),
                "workdir": workdir.display().to_string()
            }),
        )
        .await;

    assert!(result.is_error, "expected patch error");
    assert!(result.text_output.contains(" tool=remote_apply_patch "));
    assert!(result.text_output.contains(" target=local: "));
    assert_eq!(std::fs::read_to_string(path).unwrap(), "after\n");
}

#[tokio::test]
async fn apply_patch_local_target_can_autodetect_existing_target_encoding_when_enabled() {
    let fixture =
        support::spawners::spawn_broker_with_local_target_apply_patch_encoding_autodetect().await;
    let workdir = fixture.local_workdir();
    let path = workdir.join("utf16.txt");
    std::fs::write(&path, utf16le_bom_bytes("hello\r\nworld\r\n")).unwrap();

    let result = fixture
        .call_tool(
            "apply_patch",
            serde_json::json!({
                "target": "local",
                "input": concat!(
                    "*** Begin Patch\n",
                    "*** Update File: utf16.txt\n",
                    "@@\n",
                    "-hello\n",
                    "+hello local\n",
                    "*** End Patch\n",
                ),
                "workdir": workdir.display().to_string()
            }),
        )
        .await;

    assert!(result.text_output.contains("M utf16.txt"));
    assert_eq!(
        std::fs::read(path).unwrap(),
        utf16le_bom_bytes("hello local\r\nworld\r\n")
    );
}

#[tokio::test]
async fn view_image_returns_input_image_content_and_structured_content() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let result = fixture
        .call_tool(
            "view_image",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "path": "chart.png",
                "detail": "original"
            }),
        )
        .await;

    assert_eq!(result.raw_content[0]["type"], "input_image");
    assert_eq!(
        result.raw_content[0]["image_url"],
        "data:image/png;base64,AAAA"
    );
    assert_eq!(result.structured_content["target"], DEFAULT_TEST_TARGET);
    assert_eq!(result.structured_content["detail"], "original");
}

#[tokio::test]
async fn view_image_reads_from_enabled_local_target() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let image_path = fixture.local_workdir().join("chart.png");
    let image = ImageBuffer::<Rgba<u8>, _>::from_pixel(2, 2, Rgba([0, 128, 255, 255]));
    image.save(&image_path).unwrap();

    let result = fixture
        .call_tool(
            "view_image",
            serde_json::json!({
                "target": "local",
                "path": image_path.display().to_string(),
                "detail": "original"
            }),
        )
        .await;

    assert_eq!(result.raw_content[0]["type"], "input_image");
    assert_eq!(result.structured_content["target"], "local");
    assert_eq!(result.structured_content["detail"], "original");
}

#[tokio::test]
async fn view_image_keeps_input_image_content_when_broker_disables_structured_content() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_and_structured_content_disabled().await;
    let result = fixture
        .call_tool(
            "view_image",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "path": "chart.png",
                "detail": "original"
            }),
        )
        .await;

    assert_eq!(result.raw_content[0]["type"], "input_image");
    assert_eq!(
        result.raw_content[0]["image_url"],
        "data:image/png;base64,AAAA"
    );
    assert_eq!(result.structured_content, serde_json::Value::Null);
}

#[tokio::test]
async fn view_image_returns_text_only_errors_without_input_image_content() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    fixture
        .set_image_read_response(support::stub_daemon::StubImageReadResponse::Error {
            status: StatusCode::BAD_REQUEST,
            body: RpcErrorBody::new(
                RpcErrorCode::ImageMissing,
                "unable to locate image at `/tmp/chart.png`: No such file or directory (os error 2)",
            ),
        })
        .await;

    let result = fixture
        .raw_tool_result(
            "view_image",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "path": "chart.png"
            }),
        )
        .await;

    assert!(result.is_error);
    support::assert_correlated_tool_error(
        &result.text_output,
        "view_image",
        Some(DEFAULT_TEST_TARGET),
        "unable to locate image at `/tmp/chart.png`: No such file or directory (os error 2)",
    );
    assert_eq!(
        result.raw_content,
        vec![serde_json::json!({
            "type": "text",
            "text": result.text_output
        })]
    );
}

#[tokio::test]
async fn view_image_invalid_detail_matches_daemon_message() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    fixture
        .set_image_read_response(support::stub_daemon::StubImageReadResponse::Error {
            status: StatusCode::BAD_REQUEST,
            body: RpcErrorBody::new(
                RpcErrorCode::InvalidDetail,
                "view_image.detail only supports `original`; omit `detail` for default resized behavior, got `low`",
            ),
        })
        .await;

    let result = fixture
        .raw_tool_result(
            "view_image",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "path": "chart.png",
                "detail": "low"
            }),
        )
        .await;

    assert!(result.is_error);
    support::assert_correlated_tool_error(
        &result.text_output,
        "view_image",
        Some(DEFAULT_TEST_TARGET),
        "view_image.detail only supports `original`; omit `detail` for default resized behavior, got `low`",
    );
}

#[tokio::test]
async fn list_targets_is_advertised_as_read_only() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;

    let tools = fixture
        .client
        .list_tools(Some(PaginatedRequestParams::default()))
        .await
        .expect("list tools");

    let list_targets = tools
        .tools
        .into_iter()
        .find(|tool| tool.name.as_ref() == "remote_list_targets")
        .expect("remote_list_targets tool");

    assert_eq!(
        list_targets
            .annotations
            .as_ref()
            .and_then(|annotations| annotations.read_only_hint),
        Some(true)
    );
}

#[tokio::test]
async fn view_image_is_advertised_as_read_only() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;

    let tools = fixture
        .client
        .list_tools(Some(PaginatedRequestParams::default()))
        .await
        .expect("list tools");

    let view_image = tools
        .tools
        .into_iter()
        .find(|tool| tool.name.as_ref() == "remote_view_image")
        .expect("remote_view_image tool");

    assert_eq!(
        view_image
            .annotations
            .as_ref()
            .and_then(|annotations| annotations.read_only_hint),
        Some(true)
    );
}

#[tokio::test]
async fn local_target_reports_unsupported_exec_patch_and_image_without_a_local_section() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;

    for (tool, arguments, code) in [
        (
            "exec_command",
            serde_json::json!({"target": "local", "cmd": "true"}),
            "exec_disabled",
        ),
        (
            "apply_patch",
            serde_json::json!({
                "target": "local",
                "input": "*** Begin Patch\n*** Add File: x.txt\n+x\n*** End Patch\n"
            }),
            "patch_disabled",
        ),
        (
            "view_image",
            serde_json::json!({"target": "local", "path": "/tmp/missing.png"}),
            "image_disabled",
        ),
    ] {
        let result = fixture.call_tool_error_result(tool, arguments).await;
        assert!(result.is_error, "{tool}: {}", result.text_output);
        assert_eq!(result.structured_content["error"]["kind"], "unsupported");
        assert_eq!(result.structured_content["error"]["code"], code);
    }
}
