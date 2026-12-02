mod support;

use remote_exec_broker::{Connection, RemoteExecClient};
use remote_exec_test_support::test_helpers::DEFAULT_TEST_TARGET;
use rmcp::model::{CallToolRequestParams, ErrorCode, PaginatedRequestParams};

fn toml_path(path: &std::path::Path) -> String {
    toml::Value::String(path.display().to_string()).to_string()
}

#[tokio::test]
async fn hidden_file_tools_are_not_listed_by_default() {
    let fixture = support::spawners::spawn_broker_with_local_target().await;

    let tools = fixture
        .client
        .list_tools(Some(PaginatedRequestParams::default()))
        .await
        .expect("list tools");
    let names = tools
        .tools
        .iter()
        .map(|tool| tool.name.as_ref())
        .collect::<std::collections::BTreeSet<_>>();

    assert!(!names.contains("remote_read"));
    assert!(!names.contains("remote_write"));
    assert!(!names.contains("remote_edit"));
    fixture.shutdown().await;
}

#[tokio::test]
async fn legacy_mcp_tool_names_are_advertised_when_prefixing_is_disabled() {
    let fixture = support::spawners::spawn_broker_with_local_and_forward_stub_config(
        "prepend_tool_names = false",
    )
    .await;

    let tools = fixture
        .client
        .list_tools(Some(PaginatedRequestParams::default()))
        .await
        .expect("list tools");
    let names = tools
        .tools
        .iter()
        .map(|tool| tool.name.as_ref())
        .collect::<std::collections::BTreeSet<_>>();

    assert!(names.contains("list_targets"));
    assert!(names.contains("exec_command"));
    assert!(!names.contains("remote_list_targets"));
    assert!(!names.contains("remote_exec_command"));
    fixture.shutdown().await;
}

#[tokio::test]
async fn hidden_file_tools_are_listed_when_enabled() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        hidden_file_tools_config(),
    )
    .await;

    let tools = fixture
        .client
        .list_tools(Some(PaginatedRequestParams::default()))
        .await
        .expect("list tools");
    let names = tools
        .tools
        .iter()
        .map(|tool| tool.name.as_ref())
        .collect::<std::collections::BTreeSet<_>>();

    assert!(names.contains("remote_read"));
    assert!(names.contains("remote_write"));
    assert!(names.contains("remote_edit"));

    let read = tools
        .tools
        .into_iter()
        .find(|tool| tool.name.as_ref() == "remote_read")
        .expect("remote_read tool");
    assert_eq!(
        read.annotations
            .as_ref()
            .and_then(|annotations| annotations.read_only_hint),
        Some(true)
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn each_file_tool_can_be_enabled_without_exposing_the_others() {
    for enabled in ["read", "write", "edit"] {
        let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(&format!(
            "[tools.file]\n{enabled} = true\n"
        ))
        .await;
        let path = fixture.local_workdir().join("sample.txt");
        std::fs::write(&path, "before\n").unwrap();
        let tools = fixture.client.list_all_tools().await.unwrap();
        let file_tools = tools
            .iter()
            .map(|tool| tool.name.as_ref())
            .filter(|name| matches!(*name, "remote_read" | "remote_write" | "remote_edit"))
            .collect::<Vec<_>>();
        assert_eq!(file_tools, [format!("remote_{enabled}")]);

        for (tool, arguments) in [
            (
                "read",
                serde_json::json!({"target":"local", "file_path":"sample.txt"}),
            ),
            (
                "write",
                serde_json::json!({"target":"local", "file_path":"sample.txt", "content":"written\n"}),
            ),
            (
                "edit",
                serde_json::json!({"target":"local", "file_path":"sample.txt", "old_string":"before", "new_string":"after"}),
            ),
        ] {
            let result = fixture
                .client
                .call_tool(
                    CallToolRequestParams::new(format!("remote_{tool}"))
                        .with_arguments(arguments.as_object().unwrap().clone()),
                )
                .await;
            if tool == enabled {
                let result = result.expect("the enabled file tool must be callable");
                assert_ne!(result.is_error, Some(true), "{result:?}");
            } else {
                let rmcp::service::ServiceError::McpError(error) =
                    result.expect_err("an unadvertised file tool must not be callable")
                else {
                    panic!("a disabled tool must return an MCP routing error");
                };
                assert_eq!(error.code, ErrorCode::INVALID_PARAMS);
                assert_eq!(error.message, "tool not found");
            }
        }
        assert_eq!(
            std::fs::read_to_string(path).unwrap(),
            match enabled {
                "write" => "written\n",
                "edit" => "after\n",
                _ => "before\n",
            }
        );
        fixture.shutdown().await;
    }
}

#[tokio::test]
async fn direct_client_rejects_hidden_file_tools_when_disabled() {
    let tempdir = tempfile::tempdir().unwrap();
    let workdir = tempdir.path().join("work");
    std::fs::create_dir_all(&workdir).unwrap();
    let config_path = tempdir.path().join("broker.toml");
    std::fs::write(
        &config_path,
        format!(
            "state_dir = {}\n[exec_output]\ndir = {}\n[local]\ndefault_workdir = {}\n",
            toml_path(&tempdir.path().join("state")),
            toml_path(&tempdir.path().join("transcripts")),
            toml_path(&workdir)
        ),
    )
    .unwrap();
    let client = RemoteExecClient::connect(Connection::Config { config_path })
        .await
        .unwrap();

    let result = client
        .call_tool(
            "read",
            &serde_json::json!({
                "target": "local",
                "file_path": "missing.txt"
            }),
        )
        .await
        .unwrap();

    assert!(result.is_error);
    assert!(
        result.text_output().contains("unknown tool `read`"),
        "{}",
        result.text_output()
    );
}

#[tokio::test]
async fn enabled_file_read_formats_line_numbers_and_reminders() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        hidden_file_tools_config(),
    )
    .await;
    let file_path = fixture.local_workdir().join("sample.txt");
    std::fs::write(&file_path, "one\ntwo\nthree\n").unwrap();

    let result = fixture
        .call_tool(
            "read",
            serde_json::json!({
                "target": "local",
                "file_path": "sample.txt",
                "offset": 0,
                "limit": 2
            }),
        )
        .await;

    assert_eq!(
        result.text_output(),
        "1: one\n2: two\n\n(showing lines 1-2; total lines unknown)"
    );
    assert_eq!(result.structured_content, serde_json::Value::Null);

    let result = fixture
        .call_tool(
            "read",
            serde_json::json!({
                "target": "local",
                "file_path": "sample.txt",
                "offset": 99,
                "limit": 2
            }),
        )
        .await;

    assert_eq!(
        result.text_output(),
        "(offset out of range, file only has 3 lines)"
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn remote_file_tools_keep_the_read_response_budget_at_the_broker() {
    use remote_exec_proto::rpc::FileReadResponse;
    use support::stub_daemon::StubFileReadResponse;

    let fixture = support::spawners::spawn_broker_with_stub_daemon_and_extra_config(
        &hidden_file_tools_config().replace("max_read_bytes = 1048576", "max_read_bytes = 8"),
    )
    .await;

    let request = serde_json::json!({"target": DEFAULT_TEST_TARGET, "file_path": "sample.txt"});
    let rejected = fixture.raw_call_tool("read", request.clone()).await;
    assert!(rejected.is_error);
    assert_eq!(
        rejected.structured_content["error"]["code"],
        "file_too_large"
    );
    fixture
        .set_file_read_response(StubFileReadResponse::Success(FileReadResponse {
            output: "1: short".into(),
            lines_returned: 1,
            total_lines: Some(1),
            eof: true,
        }))
        .await;
    let read = fixture.call_tool("read", request).await;
    assert_eq!(read.text_output(), "1: short");

    fixture
        .call_tool(
            "write",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "file_path": "sample.txt",
                "content": "updated content\n"
            }),
        )
        .await;
    assert_eq!(
        fixture.last_file_write_request().await.unwrap().content,
        "updated content\n"
    );

    fixture
        .call_tool(
            "edit",
            serde_json::json!({
                "target": DEFAULT_TEST_TARGET,
                "file_path": "sample.txt",
                "old_string": "before",
                "new_string": "after"
            }),
        )
        .await;
    assert_eq!(
        fixture.last_file_edit_request().await.unwrap().new_string,
        "after"
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn hidden_file_tools_route_local_relay_to_backing_remote() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_and_extra_config(concat!(
        "local = \"builder-a\"\n",
        "\n",
        "[tools.file]\n",
        "read = true\n",
        "write = true\n",
        "edit = true\n",
    ))
    .await;

    let result = fixture
        .call_tool(
            "read",
            serde_json::json!({"target": "local", "file_path": "/relay/file.txt"}),
        )
        .await;
    assert!(result.text_output().contains("hello"));
    assert_eq!(
        fixture.last_file_read_request().await.unwrap().path,
        "/relay/file.txt"
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn remote_file_tools_reject_targets_without_file_capability() {
    for target in [DEFAULT_TEST_TARGET, "local"] {
        let extra = format!(
            "{}\n{}",
            if target == "local" {
                "local = \"builder-a\""
            } else {
                ""
            },
            hidden_file_tools_config()
        );
        let fixture =
            support::spawners::spawn_broker_with_stub_daemon_without_file_tool_support(&extra)
                .await;
        for (tool, arguments) in file_calls(target, "sample.txt") {
            let result = fixture.raw_call_tool(tool, arguments).await;
            assert!(result.is_error, "{}", result.text_output());
            assert_eq!(result.structured_content["error"]["kind"], "unsupported");
            assert_eq!(
                result.structured_content["error"]["code"],
                "file_tools_disabled"
            );
            assert_eq!(result.structured_content["error"]["target"], target);
        }
        assert!(fixture.last_file_read_request().await.is_none());
        assert!(fixture.last_file_write_request().await.is_none());
        assert!(fixture.last_file_edit_request().await.is_none());
        fixture.shutdown().await;
    }
}

fn file_calls(target: &str, path: &str) -> [(&'static str, serde_json::Value); 3] {
    [
        (
            "read",
            serde_json::json!({"target": target, "file_path": path}),
        ),
        (
            "write",
            serde_json::json!({"target": target, "file_path": path, "content": "changed"}),
        ),
        (
            "edit",
            serde_json::json!({"target": target, "file_path": path, "old_string": "original", "new_string": "changed"}),
        ),
    ]
}

#[tokio::test]
async fn exposing_file_tools_does_not_enable_an_unconfigured_local_endpoint() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_and_extra_config(
        hidden_file_tools_config(),
    )
    .await;
    let path = fixture._tempdir.path().join("protected.txt");
    std::fs::write(&path, "original").unwrap();
    for (tool, arguments) in file_calls("local", &path.display().to_string()) {
        let result = fixture.raw_call_tool(tool, arguments).await;
        assert!(result.is_error, "{}", result.text_output());
        assert_eq!(result.structured_content["error"]["kind"], "unsupported");
        assert_eq!(
            result.structured_content["error"]["code"],
            "file_tools_disabled"
        );
    }
    assert_eq!(std::fs::read_to_string(&path).unwrap(), "original");
    // The global tool switch still enables file tools on capable remote targets.
    fixture
        .call_tool(
            "read",
            serde_json::json!({"target": DEFAULT_TEST_TARGET, "file_path": "sample.txt"}),
        )
        .await;
    assert!(fixture.last_file_read_request().await.is_some());
    fixture.shutdown().await;
}

#[tokio::test]
async fn enabled_file_write_creates_and_updates_files() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        hidden_file_tools_config(),
    )
    .await;

    let result = fixture
        .call_tool(
            "write",
            serde_json::json!({
                "target": "local",
                "file_path": "created.txt",
                "content": "alpha\nbeta\n"
            }),
        )
        .await;

    assert_eq!(
        result.text_output(),
        "file created successfully with 2 lines"
    );
    assert_eq!(
        std::fs::read_to_string(fixture.local_workdir().join("created.txt")).unwrap(),
        "alpha\nbeta\n"
    );

    let result = fixture
        .call_tool(
            "write",
            serde_json::json!({
                "target": "local",
                "file_path": "created.txt",
                "content": "gamma\n"
            }),
        )
        .await;

    assert_eq!(
        result.text_output(),
        "file updated successfully with 1 lines"
    );
    assert_eq!(
        std::fs::read_to_string(fixture.local_workdir().join("created.txt")).unwrap(),
        "gamma\n"
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn enabled_file_edit_rejects_ambiguous_matches_without_changing_the_file() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        hidden_file_tools_config(),
    )
    .await;
    let file_path = fixture.local_workdir().join("edit.txt");
    std::fs::write(&file_path, "red blue red\n").unwrap();

    let err = fixture
        .call_tool_error_result(
            "edit",
            serde_json::json!({
                "target": "local",
                "file_path": "edit.txt",
                "old_string": "red",
                "new_string": "green"
            }),
        )
        .await;
    assert_eq!(
        err.structured_content["error"]["code"],
        "file_old_string_ambiguous",
        "{}",
        err.text_output()
    );

    assert_eq!(
        std::fs::read_to_string(&file_path).unwrap(),
        "red blue red\n"
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn enabled_file_edit_replaces_all_matches() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        hidden_file_tools_config(),
    )
    .await;
    let file_path = fixture.local_workdir().join("edit.txt");
    std::fs::write(&file_path, "red blue red\n").unwrap();

    let result = fixture
        .call_tool(
            "edit",
            serde_json::json!({
                "target": "local",
                "file_path": "edit.txt",
                "old_string": "red",
                "new_string": "green",
                "replace_all": true
            }),
        )
        .await;

    assert_eq!(
        result.text_output(),
        "file updated successfully with 1 lines, 2 replacements"
    );
    assert_eq!(
        std::fs::read_to_string(file_path).unwrap(),
        "green blue green\n"
    );
    fixture.shutdown().await;
}

fn hidden_file_tools_config() -> &'static str {
    r#"[tools.file]
read = true
write = true
edit = true
default_read_limit_lines = 2
max_read_limit_lines = 20
max_read_bytes = 1048576
"#
}

#[tokio::test]
async fn enabled_read_returns_a_small_range_from_a_large_file() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        hidden_file_tools_config(),
    )
    .await;
    let path = fixture.local_workdir().join("large.txt");
    let mut source = vec![b'x'; 2 * 1024 * 1024];
    source.extend_from_slice(b"\nselected\nmore\n");
    std::fs::write(path, source).unwrap();
    let oversized = fixture
        .raw_call_tool(
            "read",
            serde_json::json!({
                "target":"local", "file_path":"large.txt", "limit":1,
            }),
        )
        .await;
    assert!(oversized.is_error);
    assert_eq!(
        oversized.structured_content["error"]["code"],
        "file_too_large"
    );
    let result = fixture
        .call_tool(
            "read",
            serde_json::json!({
                "target":"local", "file_path":"large.txt", "offset":2,"limit":1,
            }),
        )
        .await;
    assert_eq!(
        result.text_output(),
        "2: selected\n\n(showing lines 2-2; total lines unknown)"
    );
    assert!(result.structured_content.is_null());
    fixture.shutdown().await;
}
