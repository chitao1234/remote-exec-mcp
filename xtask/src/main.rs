use std::collections::BTreeMap;
use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

use anyhow::{Context, Result, bail};
use serde::Deserialize;

mod schemas;
mod stores;
mod wire;

const RUST_OUT: &str = "crates/remote-exec-proto/src/generated/contract.rs";
const CPP_OUT: &str = "crates/remote-exec-daemon-cpp/include/generated/contract.h";
const ERRORS_FIXTURE: &str = "crates/remote-exec-proto/tests/fixtures/contract/errors.json";

#[derive(Debug, Deserialize)]
struct Contract {
    protocol: Protocol,
    #[serde(default)]
    limits: BTreeMap<String, u64>,
    extension_kind: BTreeMap<String, u8>,
    #[serde(default)]
    error_kind: Vec<ErrorKindSpec>,
    #[serde(default)]
    error: Vec<ErrorSpec>,
    warning_code: BTreeMap<String, String>,
    patch_failure_reason: BTreeMap<String, String>,
    exec_failure_phase: BTreeMap<String, String>,
    #[serde(default)]
    message: Vec<MessageSpec>,
    #[serde(default)]
    rpc: Vec<RpcSpec>,
}

impl Contract {
    fn diagnostic_values(&self) -> [(&str, &BTreeMap<String, String>); 3] {
        [
            ("WarningCode", &self.warning_code),
            ("PatchFailureReason", &self.patch_failure_reason),
            ("ExecFailurePhase", &self.exec_failure_phase),
        ]
    }
}

#[derive(Debug, Deserialize)]
struct Protocol {
    magic: String,
    major: u16,
    min_minor: u16,
    max_minor: u16,
}

#[derive(Debug, Deserialize)]
struct ErrorKindSpec {
    name: String,
}

#[derive(Debug, Deserialize)]
struct ErrorSpec {
    variant: String,
    wire: String,
    kind: String,
    #[serde(default)]
    retryable: bool,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(deny_unknown_fields)]
struct MessageSpec {
    name: String,
    id: u8,
    #[serde(default)]
    since_minor: u16,
    #[serde(default)]
    payload: Option<String>,
    #[serde(default)]
    encoding: MessageEncoding,
    #[serde(default)]
    max_envelope_bytes: Option<u64>,
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "snake_case")]
enum MessageEncoding {
    #[default]
    Tlv,
    Bootstrap,
    Raw,
}

#[derive(Debug, Clone, Deserialize)]
#[serde(deny_unknown_fields)]
struct RpcSpec {
    name: String,
    request: String,
    response: String,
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
    let cpp = format_cpp(&root, CPP_OUT, &render_cpp(&contract))?;

    // Validate message/type/schema associations before writing any tracked output.
    let ok_wire = wire::generate(&root, &contract, check)?;
    let ok_stores = stores::generate(&root, check)?;
    let ok_rust = emit(&root, RUST_OUT, &rust, check)?;
    let ok_cpp = emit(&root, CPP_OUT, &cpp, check)?;
    let ok_schemas = schemas::generate(&root, check)?;
    let ok_fixtures = emit_fixtures(&root, &contract, check)?;
    if !ok_rust || !ok_cpp || !ok_wire || !ok_stores || !ok_schemas || !ok_fixtures {
        bail!("generated contract is out of date; run `cargo run -p xtask -- gen`");
    }
    if check {
        println!("contract is up to date");
    }
    Ok(())
}

fn emit_fixtures(root: &Path, contract: &Contract, check: bool) -> Result<bool> {
    let errors = serde_json::json!({
        "kinds": contract.error_kind.iter().map(|kind| kind.name.clone()).collect::<Vec<_>>(),
        "errors": contract.error.iter().map(|error| serde_json::json!({
            "variant": error.variant,
            "wire": error.wire,
            "kind": error.kind,
            "retryable": error.retryable,
        })).collect::<Vec<_>>(),
    });
    let errors_text = serde_json::to_string_pretty(&errors)? + "\n";
    emit(root, ERRORS_FIXTURE, &errors_text, check)
}

fn validate(contract: &Contract) -> Result<()> {
    if contract.protocol.magic.len() != 8
        || !contract.protocol.magic.is_ascii()
        || contract.protocol.major == 0
        || contract.protocol.min_minor > contract.protocol.max_minor
    {
        bail!("protocol magic/version range is invalid");
    }
    if contract.error_kind.is_empty() {
        bail!("contract has no error kinds");
    }
    let mut kinds = BTreeMap::new();
    for kind in &contract.error_kind {
        if !valid_ident(&kind.name) {
            bail!("invalid error kind name `{}`", kind.name);
        }
        if kinds.insert(kind.name.as_str(), ()).is_some() {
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

    for (name, values) in contract.diagnostic_values() {
        if values.is_empty() {
            bail!("{name} has no values");
        }
        let mut wires = std::collections::BTreeSet::new();
        for (variant, wire) in values {
            if !valid_ident(variant) || !valid_wire(wire) {
                bail!("invalid {name} entry `{variant}` = `{wire}`");
            }
            if !wires.insert(wire) {
                bail!("duplicate {name} wire value `{wire}`");
            }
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

    let mut extension_ids = std::collections::BTreeSet::new();
    for (name, id) in &contract.extension_kind {
        if !valid_ident(name) || !extension_ids.insert(id) {
            bail!("invalid or duplicate extension kind {name}");
        }
    }

    let mut message_ids = BTreeMap::new();
    let mut message_names = BTreeMap::new();
    for message in &contract.message {
        if !valid_ident(&message.name) {
            bail!("invalid message name `{}`", message.name);
        }
        if let Some(limit) = message.max_envelope_bytes {
            if limit == 0 {
                bail!("invalid envelope limit for {}", message.name);
            }
        }
        if message.id == 0 {
            bail!("message `{}` has id 0", message.name);
        }
        if message.since_minor > contract.protocol.max_minor {
            bail!(
                "message `{}` exceeds the supported protocol minor",
                message.name
            );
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

fn max_message_bytes(contract: &Contract) -> u64 {
    contract
        .message
        .iter()
        .filter_map(|message| message.max_envelope_bytes)
        .chain(contract.limits.get("max_envelope_bytes").copied())
        .max()
        .unwrap_or(1)
}

fn render_rust(contract: &Contract) -> String {
    let mut out = String::new();
    out.push_str(
        "// @generated by `cargo xtask gen` from contract/contract.toml. Do not edit.\n\n",
    );
    out.push_str(&format!(
        "pub const PROTOCOL_MAGIC: &[u8; 8] = b\"{}\";\npub const PROTOCOL_MAJOR: u16 = {};\npub const MIN_PROTOCOL_MINOR: u16 = {};\npub const MAX_PROTOCOL_MINOR: u16 = {};\n\n",
        contract.protocol.magic,
        contract.protocol.major,
        contract.protocol.min_minor,
        contract.protocol.max_minor
    ));
    out.push_str("pub const PROTOCOL_PREFACE_LEN: usize = PROTOCOL_MAGIC.len() + std::mem::size_of::<u16>();\n\n");
    out.push_str("pub mod extension_kind {\n");
    for (name, id) in &contract.extension_kind {
        out.push_str(&format!("pub const {}: u8 = {id};\n", upper_snake(name)));
    }
    out.push_str("}\n\n");
    out.push_str("pub mod limits {\n");
    for (name, value) in &contract.limits {
        out.push_str(&format!(
            "    pub const {}: u64 = {value};\n",
            upper_snake(name)
        ));
    }
    out.push_str(&format!(
        "    pub const MAX_MESSAGE_BYTES: u64 = {};\n",
        max_message_bytes(contract)
    ));
    out.push_str("}\n\n");

    out.push_str("#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]\n");
    out.push_str("pub enum MessageKind {\n");
    for message in &contract.message {
        out.push_str(&format!("    {},\n", message.name));
    }
    out.push_str("}\n\n");
    out.push_str("impl MessageKind {\n");
    if contract
        .message
        .iter()
        .any(|message| message.max_envelope_bytes.is_some())
    {
        out.push_str("    pub fn max_envelope_bytes(self) -> u64 {\n        match self {\n");
        for message in &contract.message {
            if let Some(limit) = message.max_envelope_bytes {
                out.push_str(&format!(
                    "            Self::{} => {},\n",
                    message.name, limit
                ));
            }
        }
        out.push_str("            _ => limits::MAX_ENVELOPE_BYTES,\n        }\n    }\n\n");
    } else {
        out.push_str(
            "    pub fn max_envelope_bytes(self) -> u64 { limits::MAX_ENVELOPE_BYTES }\n\n",
        );
    }
    out.push_str("    pub fn id(self) -> u8 {\n        match self {\n");
    for message in &contract.message {
        out.push_str(&format!(
            "            Self::{} => {},\n",
            message.name, message.id
        ));
    }
    out.push_str("        }\n    }\n\n");
    out.push_str("    pub fn since_minor(self) -> u16 {\n        match self {\n");
    for message in &contract.message {
        out.push_str(&format!(
            "            Self::{} => {},\n",
            message.name, message.since_minor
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
    out.push_str(
        "    pub fn from_wire_value(value: &str) -> Option<Self> {\n        match value {\n",
    );
    for kind in &contract.error_kind {
        out.push_str(&format!(
            "            \"{}\" => Some(Self::{}),\n",
            kind.name,
            pascal(&kind.name)
        ));
    }
    out.push_str("            _ => None,\n        }\n    }\n\n");
    out.push_str("}\n\n");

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
    out.push_str("    RpcErrorCode::from_wire_value(wire).map(RpcErrorCode::spec)\n}\n\n");

    out.push_str("#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n");
    out.push_str("pub enum RpcErrorCode {\n");
    for error in &contract.error {
        out.push_str(&format!("    {},\n", error.variant));
    }
    out.push_str("}\n\nimpl RpcErrorCode {\n");
    out.push_str("    pub const ALL: &[Self] = &[\n");
    for error in &contract.error {
        out.push_str(&format!("        Self::{},\n", error.variant));
    }
    out.push_str("    ];\n\n");
    out.push_str("    pub fn spec(self) -> &'static ErrorSpec {\n        match self {\n");
    for (index, error) in contract.error.iter().enumerate() {
        out.push_str(&format!(
            "            Self::{} => &ERROR_SPECS[{index}],\n",
            error.variant
        ));
    }
    out.push_str("        }\n    }\n\n");
    out.push_str(
        "    pub fn wire_value(self) -> &'static str {\n        self.spec().wire\n    }\n\n",
    );
    out.push_str("    pub fn kind(self) -> ErrorKind {\n        self.spec().kind\n    }\n\n");
    out.push_str("    pub fn retryable(self) -> bool {\n        self.spec().retryable\n    }\n\n");
    out.push_str(
        "    pub fn from_wire_value(value: &str) -> Option<Self> {\n        match value {\n",
    );
    for error in &contract.error {
        out.push_str(&format!(
            "            \"{}\" => Some(Self::{}),\n",
            error.wire, error.variant
        ));
    }
    out.push_str("            _ => None,\n        }\n    }\n}\n");

    for (name, values) in contract.diagnostic_values() {
        out.push_str("\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\n");
        out.push_str(&format!("pub enum {name} {{\n"));
        for variant in values.keys() {
            out.push_str(&format!("    {variant},\n"));
        }
        out.push_str(&format!("}}\n\nimpl {name} {{\n"));
        out.push_str("    pub const fn wire_value(self) -> &'static str {\n        match self {\n");
        for (variant, wire) in values {
            out.push_str(&format!("            Self::{variant} => \"{wire}\",\n"));
        }
        out.push_str("        }\n    }\n\n");
        out.push_str(
            "    pub fn from_wire_value(value: &str) -> Option<Self> {\n        match value {\n",
        );
        for (variant, wire) in values {
            out.push_str(&format!(
                "            \"{wire}\" => Some(Self::{variant}),\n"
            ));
        }
        out.push_str("            _ => None,\n        }\n    }\n}\n");
    }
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
        "constexpr char kProtocolMagic[] = \"{}\";\nconstexpr std::uint16_t kProtocolMajor = {};\nconstexpr std::uint16_t kMinProtocolMinor = {};\nconstexpr std::uint16_t kMaxProtocolMinor = {};\n",
        contract.protocol.magic,
        contract.protocol.major,
        contract.protocol.min_minor,
        contract.protocol.max_minor
    ));

    out.push_str("constexpr std::size_t kProtocolPrefaceBytes = sizeof(kProtocolMagic) - 1U + sizeof(kProtocolMajor);\n\n");
    out.push_str("enum class ExtensionKind : std::uint8_t {\n");
    for (name, id) in &contract.extension_kind {
        out.push_str(&format!("{name} = {id},\n"));
    }
    out.push_str("};\n\n");
    out.push_str("namespace limits {\n");
    for (name, value) in &contract.limits {
        out.push_str(&format!(
            "constexpr std::uint64_t k{} = {}ULL;\n",
            pascal(name),
            value
        ));
    }
    out.push_str("}  // namespace limits\n\n");
    out.push_str(&format!(
        "constexpr std::uint64_t kMaxMessageBytes = {}ULL;\n\n",
        max_message_bytes(contract)
    ));

    out.push_str(&format!(
        "enum class MessageKind : {} {{\n",
        wire::cpp_enum_underlying_type(contract.message.len())
    ));
    for message in &contract.message {
        out.push_str(&format!("    {},\n", message.name));
    }
    out.push_str("};\n\n");
    out.push_str("inline std::uint64_t message_max_envelope_bytes(MessageKind kind) {\n    switch (kind) {\n");
    for message in &contract.message {
        if let Some(limit) = message.max_envelope_bytes {
            out.push_str(&format!(
                "        case MessageKind::{}: return {}ULL;\n",
                message.name, limit
            ));
        }
    }
    out.push_str("        default: break;\n    }\n    return limits::kMaxEnvelopeBytes;\n}\n\n");
    out.push_str("inline std::uint8_t message_kind_id(MessageKind kind) {\n");
    out.push_str("    switch (kind) {\n");
    for message in &contract.message {
        out.push_str(&format!(
            "        case MessageKind::{}:\n            return {};\n",
            message.name, message.id
        ));
    }
    out.push_str("    }\n    return 0;\n}\n\n");
    out.push_str(
        "inline std::uint16_t message_kind_since_minor(MessageKind kind) {\n    switch (kind) {\n",
    );
    for message in &contract.message {
        out.push_str(&format!(
            "        case MessageKind::{}: return {};\n",
            message.name, message.since_minor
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

    out.push_str(&format!(
        "enum class ErrorKind : {} {{\n",
        wire::cpp_enum_underlying_type(contract.error_kind.len())
    ));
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
    out.push_str("inline bool error_kind_from_name(const char* name, ErrorKind* out) {\n    if (name == nullptr || out == nullptr)\n        return false;\n");
    for kind in &contract.error_kind {
        out.push_str(&format!(
            "    if (std::strcmp(name, \"{}\") == 0) {{\n        *out = ErrorKind::{};\n        return true;\n    }}\n",
            kind.name,
            pascal(&kind.name)
        ));
    }
    out.push_str("    return false;\n}\n\n");

    out.push_str(&format!(
        "enum class RpcErrorCode : {} {{\n",
        wire::cpp_enum_underlying_type(contract.error.len())
    ));
    for error in &contract.error {
        out.push_str(&format!("    {},\n", error.variant));
    }
    out.push_str("};\n\n");

    out.push_str("struct ErrorSpec {\n");
    out.push_str("    RpcErrorCode code;\n");
    out.push_str("    const char* variant;\n");
    out.push_str("    const char* wire;\n");
    out.push_str("    ErrorKind kind;\n");
    out.push_str("    bool retryable;\n");
    out.push_str("};\n\n");
    out.push_str("constexpr ErrorSpec kErrorSpecs[] = {\n");
    for error in &contract.error {
        out.push_str(&format!(
            "    {{RpcErrorCode::{}, \"{}\", \"{}\", ErrorKind::{}, {}}},\n",
            error.variant,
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
    out.push_str("inline const ErrorSpec* error_spec(RpcErrorCode code) {\n    switch (code) {\n");
    for (index, error) in contract.error.iter().enumerate() {
        out.push_str(&format!(
            "        case RpcErrorCode::{}:\n            return &kErrorSpecs[{}];\n",
            error.variant, index
        ));
    }
    out.push_str("    }\n    return nullptr;\n}\n\n");
    out.push_str("inline const char* error_code_name(RpcErrorCode code) {\n    const auto spec = error_spec(code);\n    return spec ? spec->wire : \"internal_error\";\n}\n\n");
    out.push_str(
        "inline const ErrorSpec* error_spec_by_wire(const char* wire) {\n    for (std::size_t i = 0; i < kErrorSpecCount; ++i) {\n        if (std::strcmp(kErrorSpecs[i].wire, wire) == 0) {\n            return &kErrorSpecs[i];\n        }\n    }\n    return nullptr;\n}\n\n",
    );

    for (name, values) in contract.diagnostic_values() {
        out.push_str(&format!(
            "enum class {name} : {} {{\n",
            wire::cpp_enum_underlying_type(values.len())
        ));
        for variant in values.keys() {
            out.push_str(&format!("    {variant},\n"));
        }
        out.push_str(&format!(
            "}};\n\ninline const char* wire_value({name} value) {{\n    switch (value) {{\n"
        ));
        for (variant, wire) in values {
            out.push_str(&format!(
                "        case {name}::{variant}: return \"{wire}\";\n"
            ));
        }
        out.push_str("    }\n    return \"\";\n}\n\n");
    }
    out.push_str("}  // namespace contract\n}  // namespace remote_exec\n");
    out
}

pub(crate) fn format_clang(root: &Path, output_relative: &str, raw: &str) -> Result<String> {
    let assumed = root.join(output_relative);
    let assumed_arg = format!("--assume-filename={}", assumed.display());
    let mut child = Command::new("clang-format")
        .arg(assumed_arg.as_str())
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .with_context(|| format!("run clang-format for {}", assumed.display()))?;
    child
        .stdin
        .take()
        .context("clang-format stdin unavailable")?
        .write_all(raw.as_bytes())
        .with_context(|| format!("write clang-format input for {}", assumed.display()))?;
    let output = child
        .wait_with_output()
        .with_context(|| format!("wait for clang-format on {}", assumed.display()))?;
    if !output.status.success() {
        bail!(
            "clang-format failed on {}: {}",
            assumed.display(),
            String::from_utf8_lossy(&output.stderr).trim()
        );
    }
    String::from_utf8(output.stdout)
        .with_context(|| format!("clang-format output is not UTF-8 for {}", assumed.display()))
}

pub(crate) fn format_cpp(root: &Path, output_relative: &str, raw: &str) -> Result<String> {
    format_clang(root, output_relative, raw)
}

pub(crate) fn format_c(root: &Path, output_relative: &str, raw: &str) -> Result<String> {
    format_clang(root, output_relative, raw)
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn extension_kind_ids_are_unique_and_shared() {
        let mut contract: Contract =
            toml::from_str(include_str!("../../contract/contract.toml")).unwrap();
        assert!(render_rust(&contract).contains("pub const UINT: u8 = 2"));
        assert!(render_cpp(&contract).contains("UInt = 2"));
        assert!(render_cpp(&contract).contains("enum class MessageKind : std::uint8_t"));
        assert!(render_cpp(&contract).contains("enum class ErrorKind : std::uint8_t"));
        assert!(render_cpp(&contract).contains("enum class RpcErrorCode : std::uint8_t"));
        assert!(render_cpp(&contract).contains("error_code_name(RpcErrorCode code)"));
        contract.extension_kind.insert("Other".into(), 2);
        assert!(validate(&contract).is_err());
    }

    #[test]
    fn message_minor_is_validated_and_generated_for_both_peers() {
        let mut contract: Contract =
            toml::from_str(include_str!("../../contract/contract.toml")).unwrap();
        contract.message[0].since_minor = contract.protocol.max_minor + 1;
        assert!(validate(&contract).is_err());
        contract.protocol.max_minor += 1;
        validate(&contract).unwrap();
        assert!(render_rust(&contract).contains("pub fn since_minor(self) -> u16"));
        assert!(render_cpp(&contract).contains("message_kind_since_minor(MessageKind kind)"));
    }

    #[test]
    fn diagnostic_catalogue_rejects_duplicate_wire_values() {
        let mut contract: Contract =
            toml::from_str(include_str!("../../contract/contract.toml")).unwrap();
        contract.warning_code.insert(
            "DuplicateSkippedSymlink".into(),
            "transfer_skipped_symlink".into(),
        );
        let error = validate(&contract).unwrap_err();
        assert_eq!(
            error.to_string(),
            "duplicate WarningCode wire value `transfer_skipped_symlink`"
        );
    }
}
