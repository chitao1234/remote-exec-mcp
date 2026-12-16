mod support;

use image::{ImageBuffer, Rgba};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_test_support::test_helpers::{
    DEFAULT_TEST_TARGET, XP_TEST_TARGET, utf16le_bom_bytes,
};
use rmcp::model::PaginatedRequestParams;

async fn list_targets_after_connection(
    fixture: &support::fixture::BrokerFixture,
    target: &str,
) -> support::fixture::ToolResult {
    tokio::time::timeout(std::time::Duration::from_secs(10), async {
        loop {
            let listed = fixture
                .call_tool("list_targets", serde_json::json!({}))
                .await;
            if listed
                .text_output()
                .contains(&format!("- {target}: healthy"))
            {
                return listed;
            }
            tokio::time::sleep(std::time::Duration::from_millis(10)).await;
        }
    })
    .await
    .expect("target connection must publish its cached metadata")
}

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
            .text_output()
            .contains("Success. Updated the following files:")
    );
    assert_eq!(result.structured_content, serde_json::Value::Null);
    fixture.shutdown().await;
}

#[tokio::test]
async fn apply_patch_forwards_to_explicitly_enabled_insecure_http_target() {
    let fixture = support::spawn_broker_with_plain_mux_stub_daemon().await;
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
            .text_output()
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
    fixture.shutdown().await;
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
    fixture.shutdown().await;
}

#[tokio::test]
async fn list_targets_returns_cached_daemon_info_and_null_for_unavailable_targets() {
    let fixture = support::spawners::spawn_broker_with_reverse_ordered_targets().await;
    let result = support::forward_io::wait_for_value(
        std::time::Duration::from_secs(10),
        "both targets publish their cached connection status",
        || fixture.call_tool("list_targets", serde_json::json!({})),
        |result| {
            let targets = result.structured_content["targets"].as_array().unwrap();
            targets.iter().any(|target| {
                target["name"] == DEFAULT_TEST_TARGET && target["health_status"] == "healthy"
            }) && targets.iter().any(|target| {
                target["name"] == "builder-b" && target["health_status"] == "unhealthy"
            })
        },
    )
    .await;

    assert!(result.text_output().contains("- builder-a: healthy"));
    assert!(result.text_output().contains("- builder-b: unavailable"));
    assert!(result.text_output().contains("- local:"));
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
                    "supports_file_tools": true,
                    "supports_image_read": true,
                    "supports_transfer": true
                }
            },
            {
                "name": "builder-b",
                "healthy": false,
                "health_status": "unhealthy",
                "daemon_info": null
            }
        ])
        .as_array()
        .unwrap()
        .clone()
    );
    assert!(targets.iter().any(|target| target["name"] == "local"
        && target["daemon_info"]["supports_exec"] == serde_json::json!(false)
        && target["daemon_info"]["supports_apply_patch"] == serde_json::json!(false)
        && target["daemon_info"]["supports_file_tools"] == serde_json::json!(false)
        && target["daemon_info"]["supports_image_read"] == serde_json::json!(false)
        && target["daemon_info"]["supports_transfer"] == serde_json::json!(true)));
    fixture.shutdown().await;
}

#[tokio::test]
async fn list_targets_omits_structured_content_when_broker_disables_it() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_and_structured_content_disabled().await;
    let result = list_targets_after_connection(&fixture, DEFAULT_TEST_TARGET).await;

    assert!(
        result
            .text_output()
            .starts_with("Configured targets:\n- builder-a: healthy")
    );
    assert!(result.text_output().contains("- local:"));
    assert_eq!(result.structured_content, serde_json::Value::Null);
    fixture.shutdown().await;
}

#[tokio::test]
async fn list_targets_formats_windows_metadata_and_truthful_pty_support() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_platform("windows", false).await;
    let result = list_targets_after_connection(&fixture, DEFAULT_TEST_TARGET).await;

    assert!(result.text_output().contains(
        "- builder-a: healthy, windows/x86_64, host=builder-a-host, version=0.1.0, exec=yes, apply_patch=yes, pty=no, forward_ports=no"
    ));
    assert!(result.text_output().contains("- local:"));
    fixture.shutdown().await;
}

#[tokio::test]
async fn list_targets_reports_port_forward_support() {
    let fixture = support::spawners::spawn_broker_with_forward_stub().await;
    let result = list_targets_after_connection(&fixture, DEFAULT_TEST_TARGET).await;

    assert_eq!(
        result.structured_content["targets"][0]["daemon_info"]["supports_port_forward"],
        serde_json::json!(true)
    );
    assert!(
        result.text_output().contains("forward_ports=yes")
            && !result.text_output().contains("forward_protocol"),
        "unexpected text: {}",
        result.text_output()
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn list_targets_includes_enabled_local_target() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let result = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;

    assert_eq!(result.structured_content["targets"][0]["name"], "local");
    assert_eq!(result.structured_content["targets"][0]["healthy"], true);
    let version = result.structured_content["targets"][0]["daemon_info"]["daemon_version"]
        .as_str()
        .expect("local daemon version should be reported through MCP");
    assert!(version.contains("+rust."), "unexpected version: {version}");
    assert_eq!(
        result.structured_content["targets"][0]["daemon_info"]["supports_image_read"],
        true
    );
    assert_eq!(
        result.structured_content["targets"][0]["daemon_info"]["supports_file_tools"],
        true
    );
    assert_eq!(
        result.structured_content["targets"][0]["daemon_info"]["platform"],
        std::env::consts::OS
    );
    assert!(
        result
            .text_output()
            .starts_with("Configured targets:\n- local:"),
        "unexpected text output: {}",
        result.text_output()
    );
    fixture.shutdown().await;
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
            .text_output()
            .contains("Success. Updated the following files:")
    );
    assert_eq!(
        std::fs::read_to_string(workdir.join("hello.txt")).unwrap(),
        "hello local\n"
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn apply_patch_renders_the_local_parser_reason_and_path() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let result = fixture
        .raw_tool_result(
            "apply_patch",
            serde_json::json!({
                "target": "local",
                "input": "*** Begin Patch\n*** Add File: note.txt\nmissing prefix\n*** End Patch\n",
                "workdir": fixture.local_workdir()
            }),
        )
        .await;

    assert!(result.is_error);
    let output = result.text_output();
    assert!(
        output.contains("An added file line must start with `+`."),
        "{output}"
    );
    assert!(output.contains("File `note.txt`."), "{output}");
    fixture.shutdown().await;
}

#[tokio::test]
async fn local_relay_routes_patch_and_image_to_backing_remote() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_and_extra_config("local = \"builder-a\"")
            .await;

    let listed = list_targets_after_connection(&fixture, "local").await;
    assert_eq!(listed.structured_content["targets"][0]["name"], "local");
    assert_eq!(
        listed.structured_content["targets"][0]["daemon_info"]["supports_image_read"],
        true
    );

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
    assert!(patch.text_output().contains("Success."));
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
    assert_eq!(image.structured_content, serde_json::Value::Null);
    assert_eq!(image.raw_content[0]["type"], "input_image");
    fixture.shutdown().await;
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
    assert!(result.text_output().contains(" tool=remote_apply_patch "));
    assert!(result.text_output().contains(" target=local: "));
    assert_eq!(std::fs::read_to_string(path).unwrap(), "after\n");
    fixture.shutdown().await;
}

#[tokio::test]
async fn apply_patch_size_failure_keeps_earlier_updates_and_allows_a_later_delete() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let workdir = fixture.local_workdir();
    let oversized = workdir.join("oversized.txt");
    std::fs::File::create(&oversized)
        .unwrap()
        .set_len(16 * 1024 * 1024 + 1)
        .unwrap();

    let rejected = fixture
        .raw_tool_result(
            "apply_patch",
            serde_json::json!({
                "target": "local",
                "input": concat!(
                    "*** Begin Patch\n",
                    "*** Add File: first.txt\n+kept\n",
                    "*** Update File: oversized.txt\n@@\n-old\n+new\n",
                    "*** End Patch\n",
                ),
            }),
        )
        .await;
    assert!(rejected.is_error);
    assert!(rejected.text_output().contains("patch_limit_exceeded"));
    assert_eq!(
        rejected.structured_content["error"]["details"]["updated_paths"],
        serde_json::json!(["A first.txt"])
    );
    assert_eq!(
        std::fs::read_to_string(workdir.join("first.txt")).unwrap(),
        "kept\n"
    );
    assert_eq!(
        std::fs::metadata(&oversized).unwrap().len(),
        16 * 1024 * 1024 + 1
    );

    let deleted = fixture
        .call_tool(
            "apply_patch",
            serde_json::json!({
                "target": "local",
                "input": "*** Begin Patch\n*** Delete File: oversized.txt\n*** End Patch\n",
            }),
        )
        .await;
    assert!(deleted.text_output().contains("D oversized.txt"));
    assert!(!oversized.exists());
    fixture.shutdown().await;
}

#[tokio::test]
async fn apply_patch_local_add_replaces_binary_and_oversized_old_contents() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let workdir = fixture.local_workdir();
    std::fs::write(workdir.join("binary.txt"), [0xff, 0xfe, 0x00]).unwrap();
    std::fs::File::create(workdir.join("large.txt"))
        .unwrap()
        .set_len(16 * 1024 * 1024 + 1)
        .unwrap();
    let result = fixture
        .raw_tool_result(
            "apply_patch",
            serde_json::json!({
                "target": "local",
                "input": concat!(
                    "*** Begin Patch\n",
                    "*** Add File: binary.txt\n+first\n",
                    "*** Add File: large.txt\n+second\n",
                    "*** End Patch\n",
                ),
            }),
        )
        .await;
    assert!(!result.is_error, "{}", result.text_output());
    assert!(result.text_output().contains("A binary.txt"));
    assert!(result.text_output().contains("A large.txt"));
    assert_eq!(
        std::fs::read(workdir.join("binary.txt")).unwrap(),
        b"first\n"
    );
    assert_eq!(
        std::fs::read(workdir.join("large.txt")).unwrap(),
        b"second\n"
    );
    fixture.shutdown().await;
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

    assert!(result.text_output().contains("M utf16.txt"));
    assert_eq!(
        std::fs::read(path).unwrap(),
        utf16le_bom_bytes("hello local\r\nworld\r\n")
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn view_image_returns_one_image_payload() {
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
    assert_eq!(result.raw_content.len(), 1);
    assert!(result.text_output().is_empty());
    assert_eq!(result.structured_content, serde_json::Value::Null);
    fixture.shutdown().await;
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
    assert_eq!(result.raw_content.len(), 1);
    assert_eq!(result.structured_content, serde_json::Value::Null);
    fixture.shutdown().await;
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
    fixture.shutdown().await;
}

#[tokio::test]
async fn view_image_returns_text_only_errors_without_input_image_content() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    fixture
        .set_image_read_response(support::stub_daemon::StubImageReadResponse::Error(DomainError::new(
                RpcErrorCode::ImageMissing,
                "unable to locate image at `/tmp/chart.png`: No such file or directory (os error 2)",
            ))
        )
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
        &result.text_output(),
        "view_image",
        Some(DEFAULT_TEST_TARGET),
        "unable to locate image at `/tmp/chart.png`: No such file or directory (os error 2)",
    );
    assert_eq!(
        result.raw_content,
        vec![serde_json::json!({
            "type": "text",
            "text": result.text_output()
        })]
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn view_image_does_not_publish_data_before_success_terminal() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    fixture
        .set_image_read_response(support::stub_daemon::StubImageReadResponse::PartialError(
            DomainError::new(RpcErrorCode::FileReadFailed, "")
                .with_extension(
                    "reason",
                    remote_exec_proto::id_tlv::extensions::ExtensionValue::string(
                        "source_truncated",
                    ),
                )
                .with_extension(
                    "offset",
                    remote_exec_proto::id_tlv::extensions::ExtensionValue::uint(65536),
                ),
        ))
        .await;
    let result = fixture
        .raw_tool_result(
            "view_image",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET, "path": "chart.png"
            }),
        )
        .await;
    assert!(result.is_error);
    let output = result.text_output();
    assert!(output.contains("file_read_failed"), "{output}");
    assert!(
        output.contains("The image source ended before its declared size."),
        "{output}"
    );
    assert!(output.contains("Offset 65536 bytes."), "{output}");
    assert!(
        result
            .raw_content
            .iter()
            .all(|content| content["type"] == "text")
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn view_image_invalid_detail_matches_daemon_message() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    fixture
        .set_image_read_response(support::stub_daemon::StubImageReadResponse::Error(DomainError::new(
                RpcErrorCode::InvalidDetail,
                "view_image.detail only supports `original`; omit `detail` for default resized behavior, got `low`",
            ).with_extension(
                "accepted_detail",
                remote_exec_proto::id_tlv::extensions::ExtensionValue::string("original"),
            ))
        )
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
    assert_eq!(
        result.structured_content["error"]["details"]["accepted_detail"],
        "original"
    );
    support::assert_correlated_tool_error(
        &result.text_output(),
        "view_image",
        Some(DEFAULT_TEST_TARGET),
        "view_image.detail only supports `original`; omit `detail` for default resized behavior, got `low`",
    );
    fixture.shutdown().await;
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
    fixture.shutdown().await;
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
    fixture.shutdown().await;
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
        assert!(result.is_error, "{tool}: {}", result.text_output());
        assert_eq!(result.structured_content["error"]["kind"], "unsupported");
        assert_eq!(result.structured_content["error"]["code"], code);
    }
    fixture.shutdown().await;
}

#[tokio::test]
async fn list_targets_reads_connection_snapshot_without_network_requests() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    list_targets_after_connection(&fixture, DEFAULT_TEST_TARGET).await;
    let metadata_before = fixture.target_info_call_count().await;
    for _ in 0..3 {
        let listed = fixture
            .call_tool("list_targets", serde_json::json!({}))
            .await;
        assert!(listed.structured_content["targets"][0]["daemon_info"].is_object());
    }
    assert_eq!(fixture.target_info_call_count().await, metadata_before);
    fixture.shutdown().await;
}

#[tokio::test]
async fn view_image_local_keeps_large_and_exact_limit_images_in_one_content_block() {
    use remote_exec_test_support::images::{large_png, png_at_file_size};

    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let path = fixture.local_workdir().join("large.png");
    for original in [large_png().to_vec(), png_at_file_size(20 * 1024 * 1024)] {
        std::fs::write(&path, &original).unwrap();
        let result = fixture
            .call_tool(
                "view_image",
                serde_json::json!({
                    "target": "local",
                    "path": path.display().to_string(),
                    "detail": "original",
                }),
            )
            .await;
        assert!(result.text_output().is_empty());
        assert!(result.structured_content.is_null());
        support::assert_single_png_content(&result.raw_content, &original);
    }
    fixture.shutdown().await;
}

#[tokio::test]
async fn view_image_local_reports_image_limits_without_publishing_an_image() {
    use remote_exec_test_support::images::{blank_png, png_at_file_size};

    let fixture = support::spawners::spawn_broker_with_local_target().await;
    let path = fixture.local_workdir().join("limited.png");
    for original in [
        png_at_file_size(20 * 1024 * 1024 + 1),
        blank_png(8001, 1),
        blank_png(4096, 4097),
    ] {
        std::fs::write(&path, original).unwrap();
        let result = fixture
            .call_tool_error_result(
                "view_image",
                serde_json::json!({
                    "target": "local",
                    "path": path.display().to_string(),
                }),
            )
            .await;
        assert_eq!(
            result.structured_content["error"]["code"],
            "image_limit_exceeded"
        );
        assert_eq!(
            result.structured_content["error"]["kind"],
            "resource_exhausted"
        );
        assert!(
            result
                .raw_content
                .iter()
                .all(|content| content["type"] == "text")
        );
    }
    fixture.shutdown().await;
}
