use std::path::Path;

use anyhow::{Context, Result};
use schemars::JsonSchema;
use schemars::generate::SchemaSettings;

pub fn generate(root: &Path, check: bool) -> Result<bool> {
    let mut ok = true;
    ok &= emit::<remote_exec_proto::public::ListTargetsInput>(root, "list_targets", check)?;
    ok &= emit::<remote_exec_proto::public::ExecCommandInput>(root, "exec_command", check)?;
    ok &= emit::<remote_exec_proto::public::WriteStdinInput>(root, "write_stdin", check)?;
    ok &= emit::<remote_exec_proto::public::ApplyPatchInput>(root, "apply_patch", check)?;
    ok &= emit::<remote_exec_proto::public::ViewImageInput>(root, "view_image", check)?;
    ok &= emit::<remote_exec_proto::public::TransferFilesInput>(root, "transfer_files", check)?;
    ok &= emit::<remote_exec_proto::public::ForwardPortsInput>(root, "forward_ports", check)?;
    ok &= emit::<remote_exec_proto::public::ReadInput>(root, "read", check)?;
    ok &= emit::<remote_exec_proto::public::WriteInput>(root, "write", check)?;
    ok &= emit::<remote_exec_proto::public::EditInput>(root, "edit", check)?;
    Ok(ok)
}

fn emit<T: JsonSchema>(root: &Path, name: &str, check: bool) -> Result<bool> {
    let mut settings = SchemaSettings::draft2020_12();
    settings.inline_subschemas = true;
    let generator = settings.into_generator();
    let schema = generator.into_root_schema_for::<T>();
    let mut text = serde_json::to_string_pretty(&schema).context("serialize tool schema")?;
    text.push('\n');
    crate::emit(
        root,
        &format!("crates/remote-exec-proto/schemas/{name}.json"),
        &text,
        check,
    )
}
