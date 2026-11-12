use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use anyhow::{Context, Result, bail};
use serde::Deserialize;

mod schemas;
mod wire;

const RUST_OUT: &str = "crates/remote-exec-proto/src/generated/contract.rs";
const CPP_OUT: &str = "crates/remote-exec-daemon-cpp/include/generated/contract.h";

#[derive(Debug, Deserialize)]
struct Contract {
    protocol: Protocol,
    ids: Ids,
    #[serde(default)]
    limits: BTreeMap<String, u64>,
    #[serde(default)]
    error_kind: Vec<ErrorKindSpec>,
    #[serde(default)]
    error: Vec<ErrorSpec>,
    #[serde(default)]
    route: Vec<RouteSpec>,
    #[serde(default)]
    frame: Vec<FrameSpec>,
    #[serde(default)]
    message: Vec<MessageSpec>,
}

#[derive(Debug, Deserialize)]
struct RouteSpec {
    name: String,
    path: String,
}

#[derive(Debug, Deserialize)]
struct Protocol {
    version: u32,
}

#[derive(Debug, Deserialize)]
struct Ids {
    target_id_bytes: usize,
    instance_id_bytes: usize,
    object_id_bytes: usize,
}

#[derive(Debug, Deserialize)]
struct ErrorKindSpec {
    name: String,
    status: u16,
}

#[derive(Debug, Deserialize)]
struct ErrorSpec {
    variant: String,
    wire: String,
    kind: String,
    #[serde(default)]
    retryable: bool,
}

#[derive(Debug, Deserialize)]
struct FrameSpec {
    name: String,
    id: u8,
}

#[derive(Debug, Deserialize)]
struct MessageSpec {
    name: String,
    id: u8,
}

fn main() -> Result<()> {
    let mut check = false;
    let args: Vec<String> = std::env::args().skip(1).collect();
    match args.as_slice() {
        [] => {}
        [command] if command == "gen" => {}
        [command, flag] if command == "gen" && flag == "--check" => check = true,
        _ => {
            eprintln!("usage: cargo run -p xtask -- gen [--check]");
            std::process::exit(2);
        }
    }

    let root = PathBuf::from(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .context("xtask has no workspace parent")?
        .to_path_buf();
    let contract: Contract = toml::from_str(
        &fs::read_to_string(root.join("contract/contract.toml"))
            .context("read contract/contract.toml")?,
    )
    .context("parse contract/contract.toml")?;
    validate(&contract)?;

    let rust = format_with(
        &root,
        "contract.rs",
        "rustfmt",
        &["--edition", "2024"],
        &render_rust(&contract),
    )?;
    let cpp = format_with(
        &root,
        "contract.h",
        "clang-format",
        &["-i", "-style=file"],
        &render_cpp(&contract),
    )?;

    let ok_rust = emit(&root, RUST_OUT, &rust, check)?;
    let ok_cpp = emit(&root, CPP_OUT, &cpp, check)?;
    let ok_wire = wire::generate(&root, check)?;
    let ok_schemas = schemas::generate(&root, check)?;
    if !ok_rust || !ok_cpp || !ok_wire || !ok_schemas {
        bail!("generated contract is out of date; run `cargo run -p xtask -- gen`");
    }
    if check {
        println!("contract is up to date");
    }
    Ok(())
}

fn validate(contract: &Contract) -> Result<()> {
    if contract.error_kind.is_empty() {
        bail!("contract has no error kinds");
    }
    let mut kinds = BTreeMap::new();
    for kind in &contract.error_kind {
        if !valid_ident(&kind.name) {
            bail!("invalid error kind name `{}`", kind.name);
        }
        if !(100..=599).contains(&kind.status) {
            bail!(
                "error kind `{}` has invalid status {}",
                kind.name,
                kind.status
            );
        }
        if kinds.insert(kind.name.as_str(), kind.status).is_some() {
            bail!("duplicate error kind `{}`", kind.name);
        }
    }

    let mut variants = BTreeMap::new();
    let mut wires = BTreeMap::new();
    for error in &contract.error {
        if !valid_ident(&error.variant) {
            bail!("invalid error variant `{}`", error.variant);
        }
        if !valid_wire(&error.wire) {
            bail!("invalid error wire value `{}`", error.wire);
        }
        if !kinds.contains_key(error.kind.as_str()) {
            bail!(
                "error `{}` references unknown kind `{}`",
                error.variant,
                error.kind
            );
        }
        if variants.insert(error.variant.as_str(), ()).is_some() {
            bail!("duplicate error variant `{}`", error.variant);
        }
        if wires.insert(error.wire.as_str(), ()).is_some() {
            bail!("duplicate error wire value `{}`", error.wire);
        }
    }

    let mut route_names = BTreeMap::new();
    let mut route_paths = BTreeMap::new();
    for route in &contract.route {
        if !valid_ident(&route.name) {
            bail!("invalid route name `{}`", route.name);
        }
        if !route.path.starts_with('/') || route.path.len() < 2 {
            bail!("invalid route path `{}`", route.path);
        }
        if route_names.insert(route.name.as_str(), ()).is_some() {
            bail!("duplicate route name `{}`", route.name);
        }
        if route_paths.insert(route.path.as_str(), ()).is_some() {
            bail!("duplicate route path `{}`", route.path);
        }
    }

    let mut frame_ids = BTreeMap::new();
    let mut frame_names = BTreeMap::new();
    for frame in &contract.frame {
        if !valid_ident(&frame.name) {
            bail!("invalid frame name `{}`", frame.name);
        }
        if frame.id == 0 {
            bail!("frame `{}` has id 0", frame.name);
        }
        if frame_ids.insert(frame.id, ()).is_some() {
            bail!("duplicate frame id {}", frame.id);
        }
        if frame_names.insert(frame.name.as_str(), ()).is_some() {
            bail!("duplicate frame name `{}`", frame.name);
        }
    }

    for (name, value) in &contract.limits {
        if !valid_wire(name) {
            bail!("invalid limit name `{name}`");
        }
        if *value == 0 {
            bail!("limit `{name}` is zero");
        }
    }

    let mut message_ids = BTreeMap::new();
    let mut message_names = BTreeMap::new();
    for message in &contract.message {
        if !valid_ident(&message.name) {
            bail!("invalid message name `{}`", message.name);
        }
        if message.id == 0 {
            bail!("message `{}` has id 0", message.name);
        }
        if message_ids.insert(message.id, ()).is_some() {
            bail!("duplicate message id {}", message.id);
        }
        if message_names.insert(message.name.as_str(), ()).is_some() {
            bail!("duplicate message name `{}`", message.name);
        }
    }
    Ok(())
}

fn render_rust(contract: &Contract) -> String {
    let mut out = String::new();
    out.push_str(
        "// @generated by `cargo xtask gen` from contract/contract.toml. Do not edit.\n\n",
    );
    out.push_str("#![allow(dead_code)]\n\n");
    out.push_str(&format!(
        "pub const PROTOCOL_VERSION: u32 = {};\n\n",
        contract.protocol.version
    ));
    out.push_str(&format!(
        "pub const TARGET_ID_BYTES: usize = {};\n",
        contract.ids.target_id_bytes
    ));
    out.push_str(&format!(
        "pub const INSTANCE_ID_BYTES: usize = {};\n",
        contract.ids.instance_id_bytes
    ));
    out.push_str(&format!(
        "pub const OBJECT_ID_BYTES: usize = {};\n\n",
        contract.ids.object_id_bytes
    ));

    out.push_str("pub mod limits {\n");
    for (name, value) in &contract.limits {
        out.push_str(&format!(
            "    pub const {}: u64 = {value};\n",
            upper_snake(name)
        ));
    }
    out.push_str("}\n\n");

    out.push_str("#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]\n");
    out.push_str("pub enum MessageKind {\n");
    for message in &contract.message {
        out.push_str(&format!("    {},\n", message.name));
    }
    out.push_str("}\n\n");
    out.push_str("impl MessageKind {\n");
    out.push_str("    pub fn id(self) -> u8 {\n        match self {\n");
    for message in &contract.message {
        out.push_str(&format!(
            "            Self::{} => {},\n",
            message.name, message.id
        ));
    }
    out.push_str("        }\n    }\n\n");
    out.push_str("    pub fn name(self) -> &'static str {\n        match self {\n");
    for message in &contract.message {
        out.push_str(&format!(
            "            Self::{} => \"{}\",\n",
            message.name, message.name
        ));
    }
    out.push_str("        }\n    }\n\n");
    out.push_str("    pub fn from_id(id: u8) -> Option<Self> {\n        match id {\n");
    for message in &contract.message {
        out.push_str(&format!(
            "            {} => Some(Self::{}),\n",
            message.id, message.name
        ));
    }
    out.push_str("            _ => None,\n        }\n    }\n}\n\n");

    out.push_str("#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, serde::Serialize, serde::Deserialize)]\n");
    out.push_str("#[serde(rename_all = \"snake_case\")]\n");
    out.push_str("pub enum ErrorKind {\n");
    for kind in &contract.error_kind {
        out.push_str(&format!("    {},\n", pascal(&kind.name)));
    }
    out.push_str("}\n\n");

    out.push_str("impl ErrorKind {\n");
    out.push_str("    pub fn as_str(self) -> &'static str {\n        match self {\n");
    for kind in &contract.error_kind {
        out.push_str(&format!(
            "            Self::{} => \"{}\",\n",
            pascal(&kind.name),
            kind.name
        ));
    }
    out.push_str("        }\n    }\n\n");
    out.push_str("    pub fn status(self) -> u16 {\n        match self {\n");
    for kind in &contract.error_kind {
        out.push_str(&format!(
            "            Self::{} => {},\n",
            pascal(&kind.name),
            kind.status
        ));
    }
    out.push_str("        }\n    }\n}\n\n");

    out.push_str("#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n");
    out.push_str("pub struct ErrorSpec {\n");
    out.push_str("    pub variant: &'static str,\n");
    out.push_str("    pub wire: &'static str,\n");
    out.push_str("    pub kind: ErrorKind,\n");
    out.push_str("    pub retryable: bool,\n");
    out.push_str("}\n\n");
    out.push_str("pub const ERROR_SPECS: &[ErrorSpec] = &[\n");
    for error in &contract.error {
        out.push_str(&format!(
            "    ErrorSpec {{ variant: \"{}\", wire: \"{}\", kind: ErrorKind::{}, retryable: {} }},\n",
            error.variant,
            error.wire,
            pascal(&error.kind),
            error.retryable
        ));
    }
    out.push_str("];\n\n");
    out.push_str("pub fn error_spec(wire: &str) -> Option<&'static ErrorSpec> {\n");
    out.push_str("    ERROR_SPECS.iter().find(|spec| spec.wire == wire)\n}\n\n");

    out.push_str("#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n");
    out.push_str("pub struct FrameSpec {\n");
    out.push_str("    pub name: &'static str,\n");
    out.push_str("    pub id: u8,\n");
    out.push_str("}\n\n");
    out.push_str("pub const FRAME_SPECS: &[FrameSpec] = &[\n");
    for frame in &contract.frame {
        out.push_str(&format!(
            "    FrameSpec {{ name: \"{}\", id: {} }},\n",
            frame.name, frame.id
        ));
    }
    out.push_str("];\n\n");
    out.push_str("pub fn frame_spec(id: u8) -> Option<&'static FrameSpec> {\n");
    out.push_str("    FRAME_SPECS.iter().find(|spec| spec.id == id)\n}\n");
    out
}

fn render_cpp(contract: &Contract) -> String {
    let mut out = String::new();
    out.push_str(
        "// @generated by `cargo xtask gen` from contract/contract.toml. Do not edit.\n\n",
    );
    out.push_str("#pragma once\n\n");
    out.push_str(
        "#include <cstddef>\n#include <cstdint>\n#include <cstring>\n#include <string>\n\n",
    );
    out.push_str("namespace remote_exec {\nnamespace contract {\n\n");
    out.push_str(&format!(
        "constexpr std::uint32_t kProtocolVersion = {};\n",
        contract.protocol.version
    ));
    out.push_str(&format!(
        "constexpr std::size_t kTargetIdBytes = {};\n",
        contract.ids.target_id_bytes
    ));
    out.push_str(&format!(
        "constexpr std::size_t kInstanceIdBytes = {};\n",
        contract.ids.instance_id_bytes
    ));
    out.push_str(&format!(
        "constexpr std::size_t kObjectIdBytes = {};\n\n",
        contract.ids.object_id_bytes
    ));

    out.push_str("namespace limits {\n");
    for (name, value) in &contract.limits {
        out.push_str(&format!(
            "constexpr std::uint64_t k{} = {}ULL;\n",
            pascal(name),
            value
        ));
    }
    out.push_str("}  // namespace limits\n\n");

    out.push_str("enum class MessageKind {\n");
    for message in &contract.message {
        out.push_str(&format!("    {},\n", message.name));
    }
    out.push_str("};\n\n");
    out.push_str("inline std::uint8_t message_kind_id(MessageKind kind) {\n");
    out.push_str("    switch (kind) {\n");
    for message in &contract.message {
        out.push_str(&format!(
            "        case MessageKind::{}:\n            return {};\n",
            message.name, message.id
        ));
    }
    out.push_str("    }\n    return 0;\n}\n\n");
    out.push_str("inline const char* message_kind_name(MessageKind kind) {\n");
    out.push_str("    switch (kind) {\n");
    for message in &contract.message {
        out.push_str(&format!(
            "        case MessageKind::{}:\n            return \"{}\";\n",
            message.name, message.name
        ));
    }
    out.push_str("    }\n    return \"\";\n}\n\n");
    out.push_str(
        "inline bool message_kind_from_id(std::uint8_t id, MessageKind* out) {\n    switch (id) {\n",
    );
    for message in &contract.message {
        out.push_str(&format!(
            "        case {}:\n            *out = MessageKind::{};\n            return true;\n",
            message.id, message.name
        ));
    }
    out.push_str("    }\n    return false;\n}\n\n");

    out.push_str("enum class ErrorKind {\n");
    for kind in &contract.error_kind {
        out.push_str(&format!("    {},\n", pascal(&kind.name)));
    }
    out.push_str("};\n\n");

    out.push_str("inline const char* error_kind_name(ErrorKind kind) {\n");
    out.push_str("    switch (kind) {\n");
    for kind in &contract.error_kind {
        out.push_str(&format!(
            "        case ErrorKind::{}:\n            return \"{}\";\n",
            pascal(&kind.name),
            kind.name
        ));
    }
    out.push_str("    }\n    return \"internal\";\n}\n\n");

    out.push_str("inline std::uint16_t error_kind_status(ErrorKind kind) {\n");
    out.push_str("    switch (kind) {\n");
    for kind in &contract.error_kind {
        out.push_str(&format!(
            "        case ErrorKind::{}:\n            return {};\n",
            pascal(&kind.name),
            kind.status
        ));
    }
    out.push_str("    }\n    return 500;\n}\n\n");

    out.push_str("struct ErrorSpec {\n");
    out.push_str("    const char* variant;\n");
    out.push_str("    const char* wire;\n");
    out.push_str("    ErrorKind kind;\n");
    out.push_str("    bool retryable;\n");
    out.push_str("};\n\n");
    out.push_str("constexpr ErrorSpec kErrorSpecs[] = {\n");
    for error in &contract.error {
        out.push_str(&format!(
            "    {{\"{}\", \"{}\", ErrorKind::{}, {}}},\n",
            error.variant,
            error.wire,
            pascal(&error.kind),
            error.retryable
        ));
    }
    out.push_str("};\n");
    out.push_str(
        "constexpr std::size_t kErrorSpecCount = sizeof(kErrorSpecs) / sizeof(kErrorSpecs[0]);\n\n",
    );
    out.push_str(
        "inline const ErrorSpec* error_spec_by_variant(const char* variant) {\n    for (std::size_t i = 0; i < kErrorSpecCount; ++i) {\n        if (std::strcmp(kErrorSpecs[i].variant, variant) == 0) {\n            return &kErrorSpecs[i];\n        }\n    }\n    return nullptr;\n}\n\n",
    );
    out.push_str(
        "inline const ErrorSpec* error_spec_by_wire(const char* wire) {\n    for (std::size_t i = 0; i < kErrorSpecCount; ++i) {\n        if (std::strcmp(kErrorSpecs[i].wire, wire) == 0) {\n            return &kErrorSpecs[i];\n        }\n    }\n    return nullptr;\n}\n\n",
    );

    out.push_str("enum class RouteId {\n    Unknown,\n");
    for route in &contract.route {
        out.push_str(&format!("    {},\n", pascal(&route.name)));
    }
    out.push_str("};\n\n");
    out.push_str("struct RouteSpec {\n    RouteId id;\n    const char* path;\n};\n\n");
    out.push_str("constexpr RouteSpec kRouteSpecs[] = {\n");
    for route in &contract.route {
        out.push_str(&format!(
            "    {{RouteId::{}, \"{}\"}},\n",
            pascal(&route.name),
            route.path
        ));
    }
    out.push_str("};\n");
    out.push_str(
        "constexpr std::size_t kRouteSpecCount = sizeof(kRouteSpecs) / sizeof(kRouteSpecs[0]);\n\n",
    );
    out.push_str(
        "inline RouteId route_id_for_path(const std::string& path) {\n    for (std::size_t i = 0; i < kRouteSpecCount; ++i) {\n        if (path == kRouteSpecs[i].path) {\n            return kRouteSpecs[i].id;\n        }\n    }\n    return RouteId::Unknown;\n}\n\n",
    );
    out.push_str(
        "inline const char* route_path(RouteId id) {\n    for (std::size_t i = 0; i < kRouteSpecCount; ++i) {\n        if (kRouteSpecs[i].id == id) {\n            return kRouteSpecs[i].path;\n        }\n    }\n    return \"\";\n}\n\n",
    );
    out.push_str("struct FrameSpec {\n");
    out.push_str("    const char* name;\n");
    out.push_str("    std::uint8_t id;\n");
    out.push_str("};\n\n");
    out.push_str("constexpr FrameSpec kFrameSpecs[] = {\n");
    for frame in &contract.frame {
        out.push_str(&format!("    {{\"{}\", {}}},\n", frame.name, frame.id));
    }
    out.push_str("};\n");
    out.push_str(
        "constexpr std::size_t kFrameSpecCount = sizeof(kFrameSpecs) / sizeof(kFrameSpecs[0]);\n\n",
    );

    out.push_str("}  // namespace contract\n}  // namespace remote_exec\n");
    out
}

pub(crate) fn format_with(
    root: &Path,
    file_name: &str,
    program: &str,
    args: &[&str],
    raw: &str,
) -> Result<String> {
    let dir = root.join("target/xtask-gen");
    fs::create_dir_all(&dir).context("create target/xtask-gen")?;
    let path = dir.join(file_name);
    fs::write(&path, raw).with_context(|| format!("write {}", path.display()))?;
    let status = Command::new(program)
        .args(args)
        .arg(&path)
        .status()
        .with_context(|| format!("run {program}"))?;
    if !status.success() {
        bail!("{program} failed on {}", path.display());
    }
    let formatted = fs::read_to_string(&path)?;
    let _ = fs::remove_file(&path);
    Ok(formatted)
}

pub(crate) fn emit(root: &Path, relative: &str, content: &str, check: bool) -> Result<bool> {
    let path = root.join(relative);
    if check {
        let existing = fs::read_to_string(&path).unwrap_or_default();
        if existing == content {
            return Ok(true);
        }
        eprintln!("generated file is out of date: {relative}");
        print_first_diff(&existing, content);
        return Ok(false);
    }
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent)?;
    }
    fs::write(&path, content).with_context(|| format!("write {}", path.display()))?;
    println!("wrote {relative}");
    Ok(true)
}

fn print_first_diff(existing: &str, wanted: &str) {
    for (index, (left, right)) in existing.lines().zip(wanted.lines()).enumerate() {
        if left != right {
            eprintln!("first difference at line {}:", index + 1);
            eprintln!("  on disk: {left}");
            eprintln!("  wanted:  {right}");
            return;
        }
    }
    eprintln!(
        "line count differs: on disk {}, wanted {}",
        existing.lines().count(),
        wanted.lines().count()
    );
}

fn valid_ident(value: &str) -> bool {
    let mut chars = value.chars();
    match chars.next() {
        Some(first) if first.is_ascii_alphabetic() || first == '_' => {}
        _ => return false,
    }
    chars.all(|ch| ch.is_ascii_alphanumeric() || ch == '_')
}

fn valid_wire(value: &str) -> bool {
    !value.is_empty()
        && value
            .chars()
            .all(|ch| ch.is_ascii_lowercase() || ch.is_ascii_digit() || ch == '_')
}

fn pascal(value: &str) -> String {
    value
        .split('_')
        .filter(|part| !part.is_empty())
        .map(|part| {
            let mut chars = part.chars();
            match chars.next() {
                Some(first) => first.to_ascii_uppercase().to_string() + chars.as_str(),
                None => String::new(),
            }
        })
        .collect()
}

fn upper_snake(value: &str) -> String {
    value.to_ascii_uppercase()
}
