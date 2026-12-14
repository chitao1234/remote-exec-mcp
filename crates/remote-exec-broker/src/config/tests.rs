use std::path::Path;
#[cfg(windows)]
use std::path::PathBuf;

use remote_exec_test_support::test_helpers::{DEFAULT_TEST_TARGET, XP_TEST_TARGET};

use crate::local::TARGET_NAME;

use super::{BrokerConfig, McpServerConfig, SseInterval, ValidatedBrokerConfig};

fn valid_target_config(name: &str) -> String {
    if cfg!(feature = "broker-tls") {
        format!(
            r#"[targets.{name}]
base_url = "https://127.0.0.1:8443"
ca_pem = "/tmp/ca.pem"
client_cert_pem = "/tmp/broker.pem"
client_key_pem = "/tmp/broker.key"
expected_daemon_name = "{name}"
"#
        )
    } else {
        format!(
            r#"[targets.{name}]
base_url = "http://127.0.0.1:8181"
allow_insecure_http = true
expected_daemon_name = "{name}"
"#
        )
    }
}

fn toml_string(path: &Path) -> toml::Value {
    toml::Value::String(path.display().to_string())
}

async fn load_config(
    dir: &tempfile::TempDir,
    text: impl AsRef<str>,
) -> anyhow::Result<ValidatedBrokerConfig> {
    let config_path = dir.path().join("broker.toml");
    tokio::fs::write(&config_path, text.as_ref()).await?;
    BrokerConfig::load(&config_path).await
}

#[cfg(feature = "broker-tls")]
#[tokio::test]
async fn initial_tls_identity_is_imported_once_and_never_replaced() {
    let dir = tempfile::tempdir().unwrap();
    let certs = remote_exec_test_support::certs::write_test_certs(dir.path());
    let config_path = dir.path().join("broker.toml");
    tokio::fs::write(&config_path, format!(
        "[targets.builder]\nbase_url = \"https://localhost:9443\"\nca_pem = {}\nclient_cert_pem = {}\nclient_key_pem = {}\n",
        toml_string(&certs.ca_cert), toml_string(&certs.client_cert), toml_string(&certs.client_key),
    )).await.unwrap();
    let config = BrokerConfig::load(&config_path).await.unwrap();
    assert_eq!(
        config.broker_id,
        remote_exec_test_support::certs::TEST_BROKER_ID
    );
    remote_exec_test_support::certs::replace_broker_uri_sans(
        &certs,
        &["remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-0000000000a2"],
    );
    let reloaded = BrokerConfig::load(&config_path).await.unwrap();
    assert_eq!(reloaded.broker_id, config.broker_id);
}

#[tokio::test]
async fn load_rejects_reserved_local_target_name() {
    let dir = tempfile::tempdir().unwrap();
    let err = load_config(&dir, valid_target_config(TARGET_NAME))
        .await
        .unwrap_err();
    assert!(
        err.to_string()
            .contains("configured target name `local` is reserved"),
        "unexpected error: {err}"
    );
}

#[tokio::test]
async fn load_accepts_non_reserved_target_names() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(&dir, valid_target_config(DEFAULT_TEST_TARGET))
        .await
        .unwrap();
    assert!(config.targets.contains_key(DEFAULT_TEST_TARGET));
}

#[tokio::test]
async fn load_accepts_ordered_alternative_target_addresses() {
    let dir = tempfile::tempdir().unwrap();
    let scheme = if cfg!(feature = "broker-tls") {
        "https"
    } else {
        "http"
    };
    let config = load_config(
        &dir,
        format!(
            "{}alternative_addresses = [\"{scheme}://builder-a-vpn.example.com:9443\", \"{scheme}://192.0.2.10:9443\"]\n",
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap();
    assert_eq!(
        config.targets[DEFAULT_TEST_TARGET].alternative_addresses,
        [
            format!("{scheme}://builder-a-vpn.example.com:9443"),
            format!("{scheme}://192.0.2.10:9443"),
        ]
    );
}

#[tokio::test]
async fn load_rejects_alternative_addresses_with_transport_downgrade() {
    let dir = tempfile::tempdir().unwrap();
    let alternative = if cfg!(feature = "broker-tls") {
        "http://builder-a.example.com:9443"
    } else {
        "https://builder-a.example.com:9443"
    };
    let err = load_config(
        &dir,
        format!(
            "{}alternative_addresses = [\"{alternative}\"]\n",
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap_err();
    assert!(
        err.to_string().contains("same transport"),
        "unexpected error: {err}"
    );
}

#[tokio::test]
async fn load_accepts_local_relay_target_and_keeps_backing_configured() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        format!(
            "local = \"{DEFAULT_TEST_TARGET}\"\n\n{}",
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap();

    assert!(matches!(
        config.local.as_ref(),
        Some(super::LocalConfig::Remote(target)) if target == DEFAULT_TEST_TARGET
    ));
    assert!(config.targets.contains_key(DEFAULT_TEST_TARGET));
}

#[tokio::test]
async fn load_rejects_missing_or_empty_local_relay_target() {
    let dir = tempfile::tempdir().unwrap();
    let missing = load_config(&dir, "local = \"missing\"\n")
        .await
        .unwrap_err();
    assert!(
        missing
            .to_string()
            .contains("local relay target `missing` is not configured")
    );

    let empty = load_config(&dir, "local = \"\"\n").await.unwrap_err();
    assert!(
        empty
            .to_string()
            .contains("local relay target must not be empty")
    );
}

#[tokio::test]
async fn load_defaults_remote_request_timeout_for_long_operations() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(&dir, valid_target_config(DEFAULT_TEST_TARGET))
        .await
        .unwrap();
    let timeouts = config.targets[DEFAULT_TEST_TARGET].timeouts;

    assert_eq!(timeouts.request_ms, 310_000);
    assert_eq!(timeouts.startup_probe_ms, 10_000);
}

#[tokio::test]
async fn load_accepts_remote_target_timeout_config() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        r#"[targets.builder-a]
base_url = "http://127.0.0.1:8181"
allow_insecure_http = true
expected_daemon_name = "builder-a"

[targets.builder-a.timeouts]
connect_ms = 1234
request_ms = 3456
startup_probe_ms = 4567
"#,
    )
    .await
    .unwrap();
    let timeouts = config.targets[DEFAULT_TEST_TARGET].timeouts;
    assert_eq!(timeouts.connect_ms, 1234);
    assert_eq!(timeouts.request_ms, 3456);
    assert_eq!(timeouts.startup_probe_ms, 4567);
    assert_eq!(
        timeouts.request_timeout(),
        std::time::Duration::from_millis(3456)
    );
}

#[tokio::test]
async fn load_accepts_liveness_config() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        format!(
            "{}\n[liveness]\ninterval_ms = 2000\ntimeout_ms = 3000\nmissed_pongs = 4\n",
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap();
    assert_eq!(config.liveness.interval_ms, 2000);
    assert_eq!(config.liveness.timeout_ms, 3000);
    assert_eq!(config.liveness.missed_pongs, 4);
}

#[tokio::test]
async fn load_rejects_invalid_liveness_config() {
    let dir = tempfile::tempdir().unwrap();
    for (key, value) in [
        ("interval_ms", "0"),
        ("timeout_ms", "0"),
        ("missed_pongs", "0"),
    ] {
        let err = load_config(
            &dir,
            format!(
                "{}\n[liveness]\n{key} = {value}\n",
                valid_target_config(DEFAULT_TEST_TARGET)
            ),
        )
        .await
        .unwrap_err();
        assert!(err.to_string().contains(key), "unexpected error: {err}");
    }
}

#[tokio::test]
async fn load_rejects_zero_remote_target_timeout() {
    let dir = tempfile::tempdir().unwrap();
    let err = load_config(
        &dir,
        r#"[targets.builder-a]
base_url = "http://127.0.0.1:8181"
allow_insecure_http = true
expected_daemon_name = "builder-a"

[targets.builder-a.timeouts]
request_ms = 0
"#,
    )
    .await
    .unwrap_err();
    assert!(
        err.to_string()
            .contains("target `builder-a` timeouts.request_ms must be greater than zero"),
        "unexpected error: {err}"
    );
}

#[cfg(not(feature = "broker-tls"))]
#[tokio::test]
async fn load_accepts_https_targets_even_when_broker_tls_feature_disabled() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        r#"[targets.builder-a]
base_url = "https://127.0.0.1:8443"
ca_pem = "/tmp/ca.pem"
client_cert_pem = "/tmp/broker.pem"
client_key_pem = "/tmp/broker.key"
expected_daemon_name = "{name}"
"#,
    )
    .await
    .unwrap();
    assert_eq!(
        config.targets[DEFAULT_TEST_TARGET].base_url,
        "https://127.0.0.1:8443"
    );
}

#[tokio::test]
async fn load_accepts_local_only_broker_config() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        format!(
            "[local]\ndefault_workdir = {}\nallow_login_shell = false\n",
            toml_string(dir.path())
        ),
    )
    .await
    .unwrap();
    assert!(config.targets.is_empty());
    let local = config.local.as_ref().and_then(super::LocalConfig::embedded);
    assert_eq!(
        local.map(|local| &local.default_workdir),
        Some(&dir.path().to_path_buf())
    );
    assert_eq!(local.map(|local| local.allow_login_shell), Some(false));
    assert!(!config.disable_structured_content);
    assert!(matches!(config.mcp, McpServerConfig::Stdio));
}

#[tokio::test]
async fn load_rejects_missing_local_default_workdir() {
    let dir = tempfile::tempdir().unwrap();
    let missing_workdir = dir.path().join("missing-local-workdir");
    let err = load_config(
        &dir,
        format!(
            "[local]\ndefault_workdir = {}\n",
            toml_string(&missing_workdir)
        ),
    )
    .await
    .unwrap_err();
    assert!(
        err.to_string().contains("local.default_workdir")
            && err.to_string().contains("does not exist"),
        "unexpected error: {err}"
    );
}

#[tokio::test]
async fn load_rejects_invalid_local_host_runtime_limits() {
    let dir = tempfile::tempdir().unwrap();
    let err = load_config(
        &dir,
        format!(
            r#"[local]
default_workdir = {}

[local.port_forward_limits]
connect_timeout_ms = 0
"#,
            toml_string(dir.path())
        ),
    )
    .await
    .unwrap_err();
    assert!(
        err.to_string()
            .contains("port_forward_limits.connect_timeout_ms must be greater than zero"),
        "unexpected error: {err}"
    );
}

#[cfg(windows)]
#[tokio::test]
async fn load_accepts_local_windows_posix_root() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        format!(
            "[local]\ndefault_workdir = {}\nwindows_posix_root = \"C:\\\\msys64\"\n",
            toml_string(dir.path())
        ),
    )
    .await
    .unwrap();
    assert_eq!(
        config
            .local
            .as_ref()
            .and_then(super::LocalConfig::embedded)
            .and_then(|local| local.windows_posix_root.as_ref()),
        Some(&PathBuf::from(r"C:\msys64"))
    );
}

#[cfg(windows)]
#[tokio::test]
async fn load_normalizes_local_default_workdir_through_windows_posix_root() {
    let dir = tempfile::tempdir().unwrap();
    let synthetic_root = dir.path().join("msys64");
    std::fs::create_dir_all(synthetic_root.join("tmp")).unwrap();
    let (drive, tail) = synthetic_root.to_str().unwrap().split_once(':').unwrap();
    let root_alias = format!("/cygdrive/{drive}{}", tail.replace('\\', "/"));
    let config = load_config(
        &dir,
        format!(
            "[local]\ndefault_workdir = \"/tmp\"\nwindows_posix_root = {}\n",
            toml_string(Path::new(&root_alias))
        ),
    )
    .await
    .unwrap();
    let local = config
        .local
        .as_ref()
        .and_then(super::LocalConfig::embedded)
        .unwrap();
    assert_eq!(local.windows_posix_root.as_ref(), Some(&synthetic_root));
    assert_eq!(local.default_workdir, synthetic_root.join("tmp"));
}

#[tokio::test]
async fn load_accepts_local_apply_patch_encoding_autodetect() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        format!(
            "[local]\ndefault_workdir = {}\nexperimental_apply_patch_target_encoding_autodetect = true\n",
            toml_string(dir.path())
        ),
    )
    .await
    .unwrap();
    assert_eq!(
        config
            .local
            .as_ref()
            .and_then(super::LocalConfig::embedded)
            .map(|local| local.experimental_apply_patch_target_encoding_autodetect),
        Some(true)
    );
}

#[tokio::test]
async fn load_accepts_disabling_structured_content() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        format!(
            "disable_structured_content = true\n\n{}",
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap();
    assert!(config.disable_structured_content);
}

#[tokio::test]
async fn direct_tls_server_name_verification_defaults_to_disabled() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(&dir, valid_target_config(DEFAULT_TEST_TARGET))
        .await
        .unwrap();
    assert!(!config.targets[DEFAULT_TEST_TARGET].verify_server_name);
}

#[tokio::test]
async fn load_prepends_mcp_tool_names_by_default_and_allows_legacy_names() {
    let dir = tempfile::tempdir().unwrap();
    let default_config = load_config(&dir, valid_target_config(DEFAULT_TEST_TARGET))
        .await
        .unwrap();
    assert!(default_config.prepend_tool_names);

    let legacy_config = load_config(
        &dir,
        format!(
            "prepend_tool_names = false\n\n{}",
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap();
    assert!(!legacy_config.prepend_tool_names);
}

#[tokio::test]
async fn load_defaults_hidden_file_tools_off() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(&dir, valid_target_config(DEFAULT_TEST_TARGET))
        .await
        .unwrap();

    assert!(!config.tools.file.read);
    assert!(!config.tools.file.write);
    assert!(!config.tools.file.edit);
    assert_eq!(config.tools.file.default_read_limit_lines, 2_000);
    assert_eq!(config.tools.file.max_read_limit_lines, 20_000);
    assert_eq!(config.tools.file.max_read_bytes, 4 * 1024 * 1024);
}

#[tokio::test]
async fn load_accepts_enabled_hidden_file_tools() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        format!(
            r#"[tools.file]
read = true
write = true
edit = true
default_read_limit_lines = 100
max_read_limit_lines = 500
max_read_bytes = 4096

{}"#,
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap();

    assert!(config.tools.file.read);
    assert!(config.tools.file.write);
    assert!(config.tools.file.edit);
    assert_eq!(config.tools.file.default_read_limit_lines, 100);
    assert_eq!(config.tools.file.max_read_limit_lines, 500);
    assert_eq!(config.tools.file.max_read_bytes, 4096);
}

#[tokio::test]
async fn load_rejects_invalid_hidden_file_tool_limits() {
    let dir = tempfile::tempdir().unwrap();
    let err = load_config(
        &dir,
        format!(
            r#"[tools.file]
default_read_limit_lines = 50
max_read_limit_lines = 10

{}"#,
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap_err();

    assert!(
        err.to_string()
            .contains("tools.file.default_read_limit_lines must be less than or equal"),
        "unexpected error: {err}"
    );
}

#[tokio::test]
async fn removed_reverse_lane_timeout_follows_unknown_setting_policy() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        r#"
[reverse]
listen = "127.0.0.1:9555"
transport = "http"
allow_insecure_http = true
lane_wait_timeout_ms = 0
[targets.reverse-builder]
base_url = "reverse://"
"#,
    )
    .await
    .unwrap();
    let reverse = config.reverse.as_ref().unwrap();
    assert_eq!(reverse.registration_timeout_ms, 5_000);
    assert_eq!(reverse.max_connections, 1_024);
    assert_eq!(
        config
            .reverse_routes(&config.reverse_listener_configs().unwrap())
            .unwrap()["reverse-builder"],
        "default"
    );
}

#[test]
fn reverse_routes_use_transport_defaults_and_explicit_listener_names() {
    let text = r#"
[reverse]
listen = "127.0.0.1:9555"
[reverse.tls]
cert_pem = "broker.pem"
key_pem = "broker.key"
ca_pem = "ca.pem"

[reverse_listeners.other_tls]
listen = "127.0.0.1:9556"
default_for_transport = true
[reverse_listeners.other_tls.tls]
cert_pem = "other.pem"
key_pem = "other.key"
ca_pem = "other-ca.pem"

[reverse_listeners.legacy]
listen = "127.0.0.1:9557"
transport = "http"
allow_insecure_http = true

[targets.automatic_tls]
base_url = "reverse://"
[targets.automatic_plain]
base_url = "reverse://"
allow_insecure_http = true
[targets.explicit]
base_url = "reverse://"
reverse_listener = "default"
"#;
    for (text, expected_tls) in [
        (text.to_owned(), "other_tls"),
        (
            text.replace("default_for_transport = true\n", ""),
            "default",
        ),
    ] {
        let config: BrokerConfig = toml::from_str(&text).unwrap();
        config.validate().unwrap();
        let configs = config.reverse_listener_configs().unwrap();
        let routes = config.reverse_routes(&configs).unwrap();
        assert_eq!(routes["automatic_tls"], expected_tls);
        assert_eq!(routes["automatic_plain"], "legacy");
        assert_eq!(routes["explicit"], "default");
    }
}

#[test]
fn reverse_routes_reject_ambiguous_missing_and_unapproved_listeners() {
    let listeners = r#"
[reverse_listeners.first]
listen = "127.0.0.1:9555"
transport = "http"
allow_insecure_http = true
[reverse_listeners.second]
listen = "127.0.0.1:9556"
transport = "http"
allow_insecure_http = true
"#;
    for (target, expected) in [
        (
            "allow_insecure_http = true",
            "has multiple reverse listeners",
        ),
        ("", "has no reverse listener for transport `tls`"),
        (
            r#"reverse_listener = "first""#,
            "requires allow_insecure_http = true",
        ),
        (
            r#"reverse_listener = "missing""#,
            "selects unknown reverse listener",
        ),
    ] {
        let config: BrokerConfig = toml::from_str(&format!(
            "{listeners}\n[targets.daemon]\nbase_url = \"reverse://\"\n{target}"
        ))
        .unwrap();
        let error = config.validate().unwrap_err();
        assert!(error.to_string().contains(expected), "{error}");
    }

    let config: BrokerConfig = toml::from_str(&listeners.replace(
        "allow_insecure_http = true",
        "allow_insecure_http = true\ndefault_for_transport = true",
    ))
    .unwrap();
    let error = config.validate().unwrap_err();
    assert!(
        error.to_string().contains("are both default_for_transport"),
        "{error}"
    );
}

#[test]
fn bundled_broker_example_preserves_mcp_defaults_and_admin_scope() {
    let example = include_str!("../../../../configs/broker.example.toml");
    let config: BrokerConfig = toml::from_str(example).unwrap();
    config.validate().unwrap();
    assert!(!config.disable_structured_content);
    assert!(config.prepend_tool_names);
    assert!(config.admin.is_none());
    assert!(matches!(config.mcp, McpServerConfig::Stdio));

    let with_admin = example.replace("#[admin]", "[admin]").replace(
        "#disable_structured_content = true",
        "disable_structured_content = true",
    );
    let config: BrokerConfig = toml::from_str(&with_admin).unwrap();
    config.validate().unwrap();
    assert!(config.admin.is_some());
    assert!(config.disable_structured_content);
}

#[tokio::test]
async fn load_rejects_http_target_without_explicit_insecure_opt_in() {
    let dir = tempfile::tempdir().unwrap();
    let config_path = dir.path().join("broker.toml");
    tokio::fs::write(
        &config_path,
        r#"[targets.builder-xp]
base_url = "http://127.0.0.1:8181"
expected_daemon_name = "builder-xp"
"#,
    )
    .await
    .unwrap();

    let err = BrokerConfig::load(&config_path).await.unwrap_err();
    assert!(
        err.to_string()
            .contains("http:// targets require allow_insecure_http = true"),
        "unexpected error: {err}"
    );
}

#[tokio::test]
async fn load_accepts_http_target_with_explicit_insecure_opt_in() {
    let dir = tempfile::tempdir().unwrap();
    let config_path = dir.path().join("broker.toml");
    tokio::fs::write(
        &config_path,
        r#"[targets.builder-xp]
base_url = "http://127.0.0.1:8181"
allow_insecure_http = true
expected_daemon_name = "builder-xp"
"#,
    )
    .await
    .unwrap();

    let config = BrokerConfig::load(&config_path).await.unwrap();
    assert!(config.targets[XP_TEST_TARGET].allow_insecure_http);
    assert_eq!(
        config.targets[XP_TEST_TARGET].base_url,
        "http://127.0.0.1:8181"
    );
    assert_eq!(
        config.targets[XP_TEST_TARGET]
            .expected_daemon_name
            .as_deref(),
        Some(XP_TEST_TARGET)
    );
}

#[tokio::test]
async fn load_accepts_server_name_setting_for_http_target() {
    let dir = tempfile::tempdir().unwrap();
    let config_path = dir.path().join("broker.toml");
    tokio::fs::write(
        &config_path,
        r#"[targets.builder-xp]
base_url = "http://127.0.0.1:8181"
allow_insecure_http = true
verify_server_name = false
expected_daemon_name = "builder-xp"
"#,
    )
    .await
    .unwrap();

    BrokerConfig::load(&config_path).await.unwrap();
}

#[tokio::test]
async fn load_rejects_server_cert_pin_for_http_target() {
    let dir = tempfile::tempdir().unwrap();
    let config_path = dir.path().join("broker.toml");
    tokio::fs::write(
        &config_path,
        r#"[targets.builder-xp]
base_url = "http://127.0.0.1:8181"
allow_insecure_http = true
pinned_server_cert_pem = "/tmp/pin.pem"
expected_daemon_name = "builder-xp"
"#,
    )
    .await
    .unwrap();

    let err = BrokerConfig::load(&config_path).await.unwrap_err();
    assert!(
        err.to_string()
            .contains("cannot set pinned_server_cert_pem"),
        "unexpected error: {err}"
    );
}

#[tokio::test]
async fn load_accepts_streamable_http_mcp_config() {
    let dir = tempfile::tempdir().unwrap();
    let config_path = dir.path().join("broker.toml");
    tokio::fs::write(
        &config_path,
        r#"
[mcp]
transport = "streamable_http"
listen = "127.0.0.1:8787"
path = "/rpc"
stateful = false
sse_keep_alive_ms = 0
sse_retry_ms = 1000
"#,
    )
    .await
    .unwrap();

    let config = BrokerConfig::load(&config_path).await.unwrap();
    match &config.mcp {
        McpServerConfig::StreamableHttp {
            listen,
            path,
            stateful,
            sse_keep_alive,
            sse_retry,
        } => {
            assert_eq!(*listen, "127.0.0.1:8787".parse().unwrap());
            assert_eq!(path, "/rpc");
            assert!(!stateful);
            assert_eq!(*sse_keep_alive, SseInterval::Disabled);
            assert_eq!(
                *sse_retry,
                SseInterval::Duration(std::time::Duration::from_millis(1000))
            );
        }
        other => panic!("unexpected MCP config: {other:?}"),
    }
}

#[test]
fn admin_password_can_be_omitted_or_empty_and_is_redacted_from_debug() {
    let config: BrokerConfig =
        serde_json::from_value(serde_json::json!({"admin": {"password": "admin-secret"}})).unwrap();
    assert!(!format!("{config:?}").contains("admin-secret"));

    let omitted: BrokerConfig = serde_json::from_value(serde_json::json!({"admin": {}})).unwrap();
    assert!(omitted.admin.as_ref().unwrap().password.is_none());
    assert!(omitted.into_validated().is_ok());

    let empty: BrokerConfig =
        serde_json::from_value(serde_json::json!({"admin": {"password": ""}})).unwrap();
    assert_eq!(empty.admin.as_ref().unwrap().password.as_deref(), Some(""));
    assert!(empty.into_validated().is_ok());
}

#[tokio::test]
async fn load_rejects_streamable_http_path_without_leading_slash() {
    let dir = tempfile::tempdir().unwrap();
    let config_path = dir.path().join("broker.toml");
    tokio::fs::write(
        &config_path,
        r#"
[mcp]
transport = "streamable_http"
listen = "127.0.0.1:8787"
path = "mcp"
"#,
    )
    .await
    .unwrap();

    let err = BrokerConfig::load(&config_path).await.unwrap_err();
    assert!(
        err.to_string()
            .contains("streamable_http MCP path must start with `/`"),
        "unexpected error: {err}"
    );
}

#[tokio::test]
async fn exec_output_accepts_a_duration_ttl() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        format!(
            "{}\n[exec_output]\ndir = {}\nttl = \"2h\"\n",
            valid_target_config(DEFAULT_TEST_TARGET),
            toml_string(dir.path())
        ),
    )
    .await
    .unwrap();
    let output = config.exec_output.resolve(&config.state_dir());
    assert_eq!(output.ttl, std::time::Duration::from_secs(7200));
    assert_eq!(output.dir, dir.path());
}

#[test]
fn transcript_root_defaults_only_when_dir_is_omitted() {
    let dir = tempfile::tempdir().unwrap();
    let state = dir.path().join("state");
    for output in [None, Some(serde_json::json!({"ttl": "2h"}))] {
        let mut value = serde_json::json!({"state_dir": state});
        if let Some(output) = output {
            value["exec_output"] = output;
        }
        let config: BrokerConfig = serde_json::from_value(value).unwrap();
        let config = config.into_validated().unwrap();
        assert_eq!(
            config.exec_output.resolve(&config.state_dir()).dir,
            state.join("transcripts")
        );
    }
    // An explicitly selected path equal to the old shared default is still
    // explicit. Comparing against TranscriptConfig::default() would lose it.
    let explicit = remote_exec_host::exec::transcript_store::TranscriptConfig::default().dir;
    let config: BrokerConfig = serde_json::from_value(serde_json::json!({
        "state_dir": state, "exec_output": {"dir": explicit}
    }))
    .unwrap();
    let config = config.into_validated().unwrap();
    assert_eq!(
        config.exec_output.resolve(&config.state_dir()).dir,
        explicit
    );
    let config: BrokerConfig = serde_json::from_value(serde_json::json!({
        "state_dir": state, "exec_output": {"dir": ""}
    }))
    .unwrap();
    assert!(
        config
            .into_validated()
            .unwrap_err()
            .to_string()
            .contains("exec_output.dir must not be empty")
    );
}

#[tokio::test]
async fn exec_output_accepts_independent_soft_thresholds() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        format!(
            "{}\n[exec_output]\ndir = {}\nper_session_bytes = 1024\nmax_entries = 64\ntotal_bytes = 1024\n",
            valid_target_config(DEFAULT_TEST_TARGET),
            toml_string(dir.path())
        ),
    )
    .await
    .unwrap();
    let output = config.exec_output.resolve(&config.state_dir());
    assert_eq!(output.per_session_bytes, 1024);
    assert_eq!(output.max_entries, 64);
    assert_eq!(output.total_bytes, 1024);
}

#[tokio::test]
async fn exec_output_rejects_an_invalid_ttl() {
    let dir = tempfile::tempdir().unwrap();
    let err = load_config(
        &dir,
        format!(
            "{}\n[exec_output]\ndir = {}\nttl = \"soon\"\n",
            valid_target_config(DEFAULT_TEST_TARGET),
            toml_string(dir.path())
        ),
    )
    .await
    .unwrap_err()
    .to_string();
    assert!(err.contains("invalid duration"), "{err}");
}

#[tokio::test]
async fn exec_output_can_be_disabled_without_a_filesystem_root() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        format!(
            "{}\n[exec_output]\nenabled = false\ndir = \"\"\n",
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap();
    let output = config.exec_output.resolve(&config.state_dir());
    assert!(!output.enabled);
    output.validate().unwrap();
}

#[tokio::test]
async fn duplicate_expected_daemon_ids_are_rejected() {
    let dir = tempfile::tempdir().unwrap();
    let err = load_config(
        &dir,
        r#"[targets.builder-a]
base_url = "http://127.0.0.1:8181"
allow_insecure_http = true
expected_daemon_id = "00000000-0000-4000-8000-0000000000a1"

[targets.builder-b]
base_url = "http://127.0.0.1:8182"
allow_insecure_http = true
expected_daemon_id = "00000000-0000-4000-8000-0000000000a1"
"#,
    )
    .await
    .unwrap_err();
    assert!(
        err.to_string()
            .contains("both expect daemon `00000000-0000-4000-8000-0000000000a1`"),
        "unexpected error: {err}"
    );
}

#[tokio::test]
async fn broker_and_expected_daemon_ids_must_be_canonical_uuids() {
    let dir = tempfile::tempdir().unwrap();
    let error = load_config(
        &dir,
        format!(
            "broker_id = \"00000000-0000-4000-8000-0000000000A1\"\n{}",
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap_err();
    assert!(
        error
            .to_string()
            .contains("broker_id must be a lowercase, hyphenated UUID")
    );

    let error = load_config(
        &dir,
        format!(
            "{}expected_daemon_id = \"daemon-a\"\n",
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap_err();
    assert!(
        error
            .to_string()
            .contains("expected_daemon_id must be a lowercase, hyphenated UUID")
    );
}

#[tokio::test]
async fn targets_accept_missing_daemon_identity_expectation() {
    let dir = tempfile::tempdir().unwrap();
    let config = load_config(
        &dir,
        r#"[targets.builder-a]
base_url = "http://127.0.0.1:8181"
allow_insecure_http = true
"#,
    )
    .await
    .unwrap();
    assert!(config.targets.contains_key("builder-a"));
}

#[tokio::test]
async fn generated_broker_id_is_written_once_and_reused() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("broker.toml");
    tokio::fs::write(&path, valid_target_config(DEFAULT_TEST_TARGET))
        .await
        .unwrap();
    let config = BrokerConfig::load(&path).await.unwrap();
    let first = config.broker_id.clone();
    assert!(!first.is_empty());
    assert!(config.state_dir().ends_with(&first));
    let reloaded = BrokerConfig::load(&path).await.unwrap();
    assert_eq!(reloaded.broker_id, first);
}

#[tokio::test]
async fn separate_configs_keep_distinct_identities_with_one_directory_lock() {
    let dir = tempfile::tempdir().unwrap();
    let first_path = dir.path().join("first.cfg");
    let second_path = dir.path().join("second.cfg");
    for path in [&first_path, &second_path] {
        std::fs::write(path, valid_target_config(DEFAULT_TEST_TARGET)).unwrap();
    }
    // This test uses one executor thread: waiting for the shared file lock
    // cannot stop the config that owns it from finishing its asynchronous read.
    let (first, second) = tokio::join!(
        BrokerConfig::load(&first_path),
        BrokerConfig::load(&second_path)
    );
    let (first, second) = (first.unwrap(), second.unwrap());
    assert_ne!(first.broker_id, second.broker_id);
    assert_eq!(
        BrokerConfig::load(&first_path).await.unwrap().broker_id,
        first.broker_id
    );
    assert_eq!(
        BrokerConfig::load(&second_path).await.unwrap().broker_id,
        second.broker_id
    );
    assert!(dir.path().join("identity.lck").is_file());
    assert_eq!(std::fs::read_dir(dir.path()).unwrap().count(), 3);
}

#[tokio::test]
async fn reserved_identity_lock_config_name_is_rejected_without_changing_the_file() {
    let dir = tempfile::tempdir().unwrap();
    let text = valid_target_config(DEFAULT_TEST_TARGET);
    for name in ["identity.lck", "IDENTITY.LCK"] {
        let path = dir.path().join(name);
        std::fs::write(&path, &text).unwrap();
        let error = BrokerConfig::load(&path).await.unwrap_err();
        assert!(error.to_string().contains("reserved"), "{error}");
        assert_eq!(std::fs::read_to_string(path).unwrap(), text);
    }
}

#[tokio::test]
async fn generated_broker_id_preserves_config_bytes_and_line_endings() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("broker.toml");
    let body = valid_target_config(DEFAULT_TEST_TARGET).replace('\n', "\r\n");
    for empty in [false, true] {
        let root = if empty {
            "\"broker_id\" = '' # keep\r\n"
        } else {
            ""
        };
        let text = format!(
            "# header\r\n{root}{body}[extra]\r\nbroker_id = 'nested'\ncontent = '''\r\nkeep\r\n'''"
        );
        std::fs::write(&path, &text).unwrap();
        let config = BrokerConfig::load(&path).await.unwrap();
        let expected = if empty {
            text.replacen("''", &format!("\"{}\"", config.broker_id), 1)
        } else {
            text.replacen(
                "# header\r\n",
                &format!("# header\r\nbroker_id = \"{}\"\r\n", config.broker_id),
                1,
            )
        };
        assert_eq!(std::fs::read_to_string(&path).unwrap(), expected);
        let reloaded = BrokerConfig::load(&path).await.unwrap();
        assert_eq!(reloaded.broker_id, config.broker_id);
        assert_eq!(std::fs::read_to_string(&path).unwrap(), expected);
    }
}

#[tokio::test]
async fn explicit_state_dir_wins_over_the_id_derived_default() {
    let dir = tempfile::tempdir().unwrap();
    let explicit = dir.path().join("custom-state");
    let config = load_config(
        &dir,
        format!(
            "state_dir = {}\n{}",
            toml_string(&explicit),
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    )
    .await
    .unwrap();
    assert_eq!(config.state_dir(), explicit);
}

#[cfg(unix)]
#[tokio::test]
async fn generated_id_preserves_header_comments_and_file_mode() {
    use std::os::unix::fs::PermissionsExt;

    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("broker.toml");
    let text = format!(
        "# leading comment\n{}",
        valid_target_config(DEFAULT_TEST_TARGET)
    );
    tokio::fs::write(&path, text).await.unwrap();
    std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600)).unwrap();

    let config = BrokerConfig::load(&path).await.unwrap();
    let written = tokio::fs::read_to_string(&path).await.unwrap();
    assert!(written.contains("# leading comment"), "{written}");
    assert!(
        written.contains(&format!("broker_id = \"{}\"", config.broker_id)),
        "{written}"
    );
    let mode = std::fs::metadata(&path).unwrap().permissions().mode() & 0o777;
    assert_eq!(mode, 0o600);
}

#[cfg(unix)]
#[tokio::test]
async fn generated_id_fails_on_a_read_only_config() {
    use std::os::unix::fs::PermissionsExt;

    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("broker.toml");
    tokio::fs::write(&path, valid_target_config(DEFAULT_TEST_TARGET))
        .await
        .unwrap();
    std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o400)).unwrap();
    let result = BrokerConfig::load(&path).await;
    std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600)).unwrap();
    assert!(result.is_err());
}

#[tokio::test]
async fn generated_id_handles_a_config_without_a_trailing_newline() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("broker.toml");
    let text = valid_target_config(DEFAULT_TEST_TARGET)
        .trim_end()
        .to_string();
    tokio::fs::write(&path, &text).await.unwrap();
    let first = BrokerConfig::load(&path).await.unwrap();
    let second = BrokerConfig::load(&path).await.unwrap();
    assert_eq!(first.broker_id, second.broker_id);
}

#[tokio::test]
async fn generated_id_only_updates_the_root_key() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("broker.toml");
    let text = format!(
        "{}\n[extra]\nbroker_id = \"nested-value\"\n",
        valid_target_config(DEFAULT_TEST_TARGET)
    );
    tokio::fs::write(&path, text).await.unwrap();
    let first = BrokerConfig::load(&path).await.unwrap();
    let written: toml::Value =
        toml::from_str(&tokio::fs::read_to_string(&path).await.unwrap()).unwrap();
    assert_eq!(
        written["broker_id"].as_str(),
        Some(first.broker_id.as_str())
    );
    assert_eq!(written["extra"]["broker_id"].as_str(), Some("nested-value"));
    let second = BrokerConfig::load(&path).await.unwrap();
    assert_eq!(first.broker_id, second.broker_id);
}

#[tokio::test]
async fn removed_health_settings_report_migration() {
    let dir = tempfile::tempdir().unwrap();
    for text in [
        "[health_refresh]\nhealthy_interval_ms = 1000\n".to_string(),
        format!(
            "{}\n[targets.{DEFAULT_TEST_TARGET}.timeouts]\ntransport_idle_ms = 0\n",
            valid_target_config(DEFAULT_TEST_TARGET)
        ),
    ] {
        let error = load_config(&dir, text).await.unwrap_err();
        assert!(
            error.to_string().contains("removed; use liveness"),
            "{error}"
        );
    }
}
