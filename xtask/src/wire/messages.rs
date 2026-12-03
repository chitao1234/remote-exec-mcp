//! Static message and RPC associations; business dispatch remains handwritten.

use std::collections::{BTreeMap, BTreeSet};
use std::path::Path;

use anyhow::{Context, Result, bail};

use super::{Model, OrderedItem, TypeRef, order, tlv};
use crate::{Contract, MessageEncoding, MessageSpec};

pub(super) fn validate(contract: &Contract, model: &Model, schema: &tlv::Schema) -> Result<()> {
    // Use the same supported shapes as the typed codec renderer, including
    // nested dependencies. A named type with a JSON child has no TLV codec.
    let mut encodable = BTreeSet::new();
    for item in order(model)? {
        let supported = |ty: &TypeRef| encodable_type(ty, &encodable);
        let (name, supported) = match item {
            OrderedItem::Struct(item) => (
                &item.name,
                item.fields.iter().all(|field| supported(&field.ty)),
            ),
            OrderedItem::Enum(item) => (
                &item.name,
                item.variants
                    .iter()
                    .all(|variant| variant.payload.as_ref().is_none_or(supported)),
            ),
        };
        if supported {
            encodable.insert(name.as_str());
        }
    }

    let mut messages = BTreeMap::new();
    for message in &contract.message {
        if messages.insert(message.name.as_str(), message).is_some() {
            bail!("duplicate message association {}", message.name);
        }
        match (message.name.as_str(), message.encoding) {
            ("RawData", MessageEncoding::Raw) if message.payload.is_none() => continue,
            ("RawData", _) => bail!("RawData must use raw encoding without a typed payload"),
            (_, MessageEncoding::Raw) => bail!("{}: only RawData is a raw message", message.name),
            ("Hello" | "Welcome", MessageEncoding::Bootstrap) => {
                if message.since_minor != 0 {
                    bail!(
                        "{}: bootstrap kind must be present at baseline",
                        message.name
                    );
                }
                if message.payload.as_deref()
                    != Some(format!("wire_contract::{}", message.name).as_str())
                {
                    bail!("{}: bootstrap payload must match its wrapper", message.name);
                }
            }
            ("Hello" | "Welcome", _) => {
                bail!("{} must use its prefaced bootstrap codec", message.name);
            }
            (_, MessageEncoding::Bootstrap) => {
                bail!(
                    "{}: only Hello and Welcome use bootstrap encoding",
                    message.name
                );
            }
            (_, MessageEncoding::Tlv) => {}
        }
        let payload = message
            .payload
            .as_deref()
            .with_context(|| format!("{}: missing message payload", message.name))?;
        let (module, name) = payload
            .split_once("::")
            .with_context(|| format!("{}: payload must be module::Type", message.name))?;
        if model.rust_modules.get(name).copied() != Some(module) {
            bail!("{}: unknown payload type {payload}", message.name);
        }
        if !encodable.contains(name) {
            bail!("{}: payload {payload} has no typed TLV codec", message.name);
        }
        let since = schema
            .introduction_minor(name)
            .with_context(|| format!("{}: payload has no ID-TLV schema", message.name))?;
        if message.since_minor < since {
            bail!("{}: message predates its payload {payload}", message.name);
        }
    }

    let mut operations = BTreeSet::new();
    let mut requests = BTreeSet::new();
    let mut responses = BTreeSet::new();
    for rpc in &contract.rpc {
        if !crate::valid_ident(&rpc.name) || !operations.insert(&rpc.name) {
            bail!("invalid or duplicate RPC operation {}", rpc.name);
        }
        let request = messages
            .get(rpc.request.as_str())
            .with_context(|| format!("{}: unknown RPC request {}", rpc.name, rpc.request))?;
        let response = messages
            .get(rpc.response.as_str())
            .with_context(|| format!("{}: unknown RPC response {}", rpc.name, rpc.response))?;
        if request.encoding != MessageEncoding::Tlv || response.encoding != MessageEncoding::Tlv {
            bail!("{}: RPC messages must use ordinary TLV bodies", rpc.name);
        }
        if rpc.request == rpc.response || !requests.insert(&rpc.request) {
            bail!("{}: duplicate or self-paired RPC message", rpc.name);
        }
        responses.insert(&rpc.response);
        if request.since_minor != response.since_minor {
            bail!(
                "{}: RPC request and response must be introduced together",
                rpc.name
            );
        }
    }
    if !requests.is_disjoint(&responses) {
        bail!("a message cannot be both an RPC request and an RPC response");
    }
    Ok(())
}

fn encodable_type(ty: &TypeRef, names: &BTreeSet<&str>) -> bool {
    match ty {
        TypeRef::Json => false,
        TypeRef::Named(name) => names.contains(name.as_str()),
        TypeRef::Vec(inner) => encodable_type(inner, names),
        _ => true,
    }
}

pub(super) fn generate(
    root: &Path,
    contract: &Contract,
    schema: &tlv::Schema,
    check: bool,
) -> Result<bool> {
    let welcome_minor_field = schema
        .field_id("Welcome", "protocol_minor")
        .context("Welcome is missing its baseline protocol_minor field")?;
    let rust = crate::format_with(
        root,
        "messages.rs",
        "rustfmt",
        &["--edition", "2024"],
        &render_rust(contract, welcome_minor_field),
    )?;
    let cpp = crate::format_with(
        root,
        "messages.h",
        "clang-format",
        &["-i", "-style=file"],
        &render_cpp(contract, welcome_minor_field),
    )?;
    let rust_ok = crate::emit(
        root,
        "crates/remote-exec-proto/src/generated/messages.rs",
        &rust,
        check,
    )?;
    let cpp_ok = crate::emit(
        root,
        "crates/remote-exec-daemon-cpp/include/generated/messages.h",
        &cpp,
        check,
    )?;
    let rust_fixture = crate::format_with(
        root,
        "wire_fixture.rs",
        "rustfmt",
        &["--edition", "2024"],
        &render_rust_fixture(contract),
    )?;
    let cpp_fixture = crate::format_with(
        root,
        "wire_fixture.h",
        "clang-format",
        &["-i", "-style=file"],
        &render_cpp_fixture(contract),
    )?;
    let rust_fixture_ok = crate::emit(
        root,
        "crates/remote-exec-test-support/src/generated/wire_fixture.rs",
        &rust_fixture,
        check,
    )?;
    let cpp_fixture_ok = crate::emit(
        root,
        "crates/remote-exec-daemon-cpp/tests/generated/wire_fixture.h",
        &cpp_fixture,
        check,
    )?;
    let roundtrip_ok = generate_roundtrip(root, contract, check)?;
    Ok(rust_ok && cpp_ok && rust_fixture_ok && cpp_fixture_ok && roundtrip_ok)
}

fn generate_roundtrip(root: &Path, contract: &Contract, check: bool) -> Result<bool> {
    const FIXTURES: &str = "crates/remote-exec-proto/tests/fixtures/message_roundtrip.json";
    let samples: BTreeMap<String, Vec<serde_json::Value>> =
        serde_json::from_str(&std::fs::read_to_string(root.join(FIXTURES))?)
            .context("reading message round-trip samples")?;
    let mut output = String::from(
        "// @generated by `cargo xtask gen` from contract/contract.toml. Do not edit.\n\n",
    );
    let mut remaining = samples.keys().map(String::as_str).collect::<BTreeSet<_>>();
    for message in &contract.message {
        let name = &message.name;
        if message.encoding != MessageEncoding::Raw {
            anyhow::ensure!(
                remaining.remove(name.as_str()) && !samples[name].is_empty(),
                "message {name} needs at least one sample in {FIXTURES}"
            );
        }
        use std::fmt::Write;
        writeln!(
            output,
            "#[test]\n#[allow(non_snake_case)]\nfn message_{name}() {{"
        )
        .unwrap();
        match message.encoding {
            MessageEncoding::Raw => output.push_str("    raw_roundtrip();\n"),
            MessageEncoding::Bootstrap => {
                let codec = name.to_ascii_lowercase();
                writeln!(output, "    bootstrap_roundtrip(\"{name}\", handshake::encode_{codec}, handshake::decode_{codec});").unwrap();
            }
            MessageEncoding::Tlv => {
                writeln!(output, "    tlv_roundtrip::<message::{name}>(\"{name}\");").unwrap();
                writeln!(
                    output,
                    "    tlv_duplicate_field_rejections::<message::{name}>(\"{name}\");"
                )
                .unwrap();
            }
        }
        output.push_str("}\n\n");
    }
    anyhow::ensure!(
        remaining.is_empty(),
        "unknown message samples in {FIXTURES}: {remaining:?}"
    );
    let output = crate::format_with(
        root,
        "message_roundtrip.rs",
        "rustfmt",
        &["--edition", "2024"],
        &output,
    )?;
    crate::emit(
        root,
        "crates/remote-exec-proto/tests/fixtures/generated_message_roundtrip.rs",
        &output,
        check,
    )
}

fn render_rust_fixture(contract: &Contract) -> String {
    let mut out = String::from(
        "// @generated by `cargo xtask gen` from contract/contract.toml. Do not edit.\n\n\
         // Test-only typed bodies. Bootstrap wire prefaces belong to the handwritten adapter.\n\
         use remote_exec_proto::generated::{contract::MessageKind, messages::{Message, message}};\n\
         use super::{encode_value, decode_value};\n\n",
    );
    for (name, input, output, helper) in [
        (
            "encode_typed_body_json",
            "fixture: serde_json::Value",
            "Vec<u8>",
            "encode_value",
        ),
        (
            "decode_typed_body_json",
            "body: &[u8]",
            "serde_json::Value",
            "decode_value",
        ),
    ] {
        let argument = if helper == "encode_value" {
            "fixture"
        } else {
            "body"
        };
        out.push_str(&format!(
            "pub fn {name}(kind: MessageKind, {input}, minor: u16) -> anyhow::Result<{output}> {{ match kind {{\n"
        ));
        for message in &contract.message {
            if message.encoding == MessageEncoding::Raw {
                out.push_str(&format!(
                    "MessageKind::{} => anyhow::bail!(\"raw data uses bytes directly\"),\n",
                    message.name
                ));
            } else {
                out.push_str(&format!(
                    "MessageKind::{} => {helper}::<<message::{} as Message>::Payload>({argument}, minor),\n",
                    message.name, message.name
                ));
            }
        }
        out.push_str("} }\n");
    }
    out
}

fn render_cpp_fixture(contract: &Contract) -> String {
    let mut out = String::from(
        "// @generated by `cargo xtask gen` from contract/contract.toml. Do not edit.\n\n\
         #pragma once\n#include \"generated/messages.h\"\n#include \"generated/wire_codecs.h\"\n\n\
         // Test-only typed bodies. Bootstrap wire prefaces belong to the handwritten adapter.\n\
         namespace test_wire_fixture {\n\
         using remote_exec::contract::MessageKind;\n\
         template <typename T> std::vector<std::uint8_t> encode_value(const Json&, std::uint16_t);\n\
         template <typename T> Json json_value(const std::vector<std::uint8_t>&, std::uint16_t);\n",
    );
    for (name, input, output, helper, argument) in [
        (
            "encode_typed_body_json",
            "const Json& fixture",
            "std::vector<std::uint8_t>",
            "encode_value",
            "fixture",
        ),
        (
            "decode_typed_body_json",
            "const std::vector<std::uint8_t>& body",
            "Json",
            "json_value",
            "body",
        ),
    ] {
        out.push_str(&format!(
            "inline {output} {name}(MessageKind kind, {input}, std::uint16_t minor) {{ switch (kind) {{\n"
        ));
        for message in &contract.message {
            if message.encoding == MessageEncoding::Raw {
                out.push_str(&format!(
                    "case MessageKind::{}: throw std::logic_error(\"raw data uses bytes directly\");\n",
                    message.name
                ));
            } else {
                out.push_str(&format!(
                    "case MessageKind::{}: return {helper}<remote_exec::contract::MessageTraits<MessageKind::{}>::Payload>({argument}, minor);\n",
                    message.name, message.name
                ));
            }
        }
        // No default: -Wswitch diagnoses a new enum variant until regeneration.
        out.push_str("} throw std::logic_error(\"test fixture has unknown message kind\"); }\n");
    }
    out.push_str("} // namespace test_wire_fixture\n");
    out
}

fn rust_payload(message: &MessageSpec) -> String {
    match &message.payload {
        Some(payload) => format!("crate::{payload}"),
        None => "crate::id_tlv::value::Binary".to_owned(),
    }
}

fn render_rust(contract: &Contract, welcome_minor_field: u32) -> String {
    let mut out = String::from(
        "// @generated by `cargo xtask gen` from contract/contract.toml. Do not edit.\n\n\
         use super::contract::MessageKind;\n\
         use crate::id_tlv::value::Value;\n\n\
         /// A wire kind and its typed payload. Multiple kinds may share a payload.\n\
         pub trait Message { type Payload: Value; const KIND: MessageKind; }\n\n\
         /// An ordinary TLV message. Hello/Welcome require their bootstrap wrappers.\n\
         ///\n\
         /// ```compile_fail\n\
         /// use remote_exec_proto::generated::messages::{message, TlvMessage};\n\
         /// fn ordinary<M: TlvMessage>() {}\n\
         /// ordinary::<message::Hello>();\n\
         /// ```\n\
         /// ```compile_fail\n\
         /// use remote_exec_proto::generated::messages::{message, TlvMessage};\n\
         /// fn ordinary<M: TlvMessage>() {}\n\
         /// ordinary::<message::RawData>();\n\
         /// ```\n\
         pub trait TlvMessage: Message {}\n\n\
         /// Statically pairs the request/response descriptors for an ordinary RPC.\n\
         pub trait Rpc {\n\
             type RequestMessage: TlvMessage;\n\
             type ResponseMessage: TlvMessage;\n\
             const OPERATION: RpcOperation;\n\
         }\n\
         pub type RpcRequest<R> = <<R as Rpc>::RequestMessage as Message>::Payload;\n\
         pub type RpcResponse<R> = <<R as Rpc>::ResponseMessage as Message>::Payload;\n\n\
         pub mod message {\nuse super::{Message, MessageKind, TlvMessage};\n",
    );
    out.push_str(&format!(
        "pub const WELCOME_PROTOCOL_MINOR_FIELD_ID: u32 = {welcome_minor_field};\n"
    ));
    for message in &contract.message {
        out.push_str(&format!(
            "#[derive(Debug, Clone, Copy)]\npub struct {};\nimpl Message for {} {{ type Payload = {}; const KIND: MessageKind = MessageKind::{}; }}\n",
            message.name,
            message.name,
            rust_payload(message),
            message.name,
        ));
        if message.encoding == MessageEncoding::Tlv {
            out.push_str(&format!("impl TlvMessage for {} {{}}\n", message.name));
        }
    }
    out.push_str("}\n\n#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum RpcOperation {\n");
    for rpc in &contract.rpc {
        out.push_str(&format!("{},\n", rpc.name));
    }
    out.push_str(
        "}\nimpl RpcOperation {\npub const fn request_kind(self) -> MessageKind { match self {\n",
    );
    for rpc in &contract.rpc {
        out.push_str(&format!(
            "Self::{} => MessageKind::{},\n",
            rpc.name, rpc.request
        ));
    }
    out.push_str("} }\npub const fn response_kind(self) -> MessageKind { match self {\n");
    for rpc in &contract.rpc {
        out.push_str(&format!(
            "Self::{} => MessageKind::{},\n",
            rpc.name, rpc.response
        ));
    }
    out.push_str(
        "} }\npub const fn from_request_kind(kind: MessageKind) -> Option<Self> { match kind {\n",
    );
    for rpc in &contract.rpc {
        out.push_str(&format!(
            "MessageKind::{} => Some(Self::{}),\n",
            rpc.request, rpc.name
        ));
    }
    out.push_str("_ => None,\n} }\n}\n\npub mod rpc {\nuse super::{message, Rpc, RpcOperation};\n");
    for rpc in &contract.rpc {
        out.push_str(&format!(
            "#[derive(Debug, Clone, Copy)]\npub struct {};\nimpl Rpc for {} {{ type RequestMessage = message::{}; type ResponseMessage = message::{}; const OPERATION: RpcOperation = RpcOperation::{}; }}\n",
            rpc.name, rpc.name, rpc.request, rpc.response, rpc.name,
        ));
    }
    out.push_str("}\n");
    out
}

fn render_cpp(contract: &Contract, welcome_minor_field: u32) -> String {
    let mut out = String::from(
        "// @generated by `cargo xtask gen` from contract/contract.toml. Do not edit.\n\n\
         #pragma once\n#include \"generated/contract.h\"\n#include \"generated/wire_types.h\"\n\n\
         namespace remote_exec { namespace contract {\n\
         template <MessageKind Kind> struct MessageTraits;\n",
    );
    out.push_str(&format!(
        "constexpr std::uint32_t kWelcomeProtocolMinorFieldId = {welcome_minor_field};\n"
    ));
    for message in &contract.message {
        let payload = match &message.payload {
            Some(payload) => format!("wire::{}", payload.split_once("::").unwrap().1),
            None => "std::vector<std::uint8_t>".to_owned(),
        };
        out.push_str(&format!(
            "template <> struct MessageTraits<MessageKind::{}> {{ using Payload = {}; static constexpr MessageKind kKind = MessageKind::{}; static constexpr bool kTlv = {}; }};\n",
            message.name, payload, message.name, message.encoding == MessageEncoding::Tlv,
        ));
    }
    out.push_str(&format!(
        "\nenum class RpcOperation : {} {{\n",
        super::cpp_enum_underlying_type(contract.rpc.len())
    ));
    for rpc in &contract.rpc {
        out.push_str(&format!("{},\n", rpc.name));
    }
    out.push_str("};\ntemplate <RpcOperation Operation> struct RpcTraits;\n");
    for rpc in &contract.rpc {
        out.push_str(&format!(
            "template <> struct RpcTraits<RpcOperation::{}> {{\n\
             using RequestMessage = MessageTraits<MessageKind::{}>;\n\
             using ResponseMessage = MessageTraits<MessageKind::{}>;\n\
             using Request = RequestMessage::Payload;\n\
             using Response = ResponseMessage::Payload;\n\
             static constexpr MessageKind kRequestKind = RequestMessage::kKind;\n\
             static constexpr MessageKind kResponseKind = ResponseMessage::kKind;\n\
             }};\n",
            rpc.name, rpc.request, rpc.response,
        ));
    }
    out.push_str("\ninline bool rpc_operation_from_request_kind(MessageKind kind, RpcOperation* out) { switch (kind) {\n");
    for rpc in &contract.rpc {
        out.push_str(&format!(
            "case MessageKind::{}: *out = RpcOperation::{}; return true;\n",
            rpc.request, rpc.name,
        ));
    }
    out.push_str("default: return false;\n} }\ninline MessageKind rpc_request_kind(RpcOperation operation) { switch (operation) {\n");
    for rpc in &contract.rpc {
        out.push_str(&format!(
            "case RpcOperation::{}: return MessageKind::{};\n",
            rpc.name, rpc.request
        ));
    }
    out.push_str("} return MessageKind::Error; }\ninline MessageKind rpc_response_kind(RpcOperation operation) { switch (operation) {\n");
    for rpc in &contract.rpc {
        out.push_str(&format!(
            "case RpcOperation::{}: return MessageKind::{};\n",
            rpc.name, rpc.response
        ));
    }
    out.push_str("} return MessageKind::Error; }\n} } // namespace remote_exec::contract\n");
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn setup() -> (Contract, Model, tlv::Schema) {
        let root = Path::new(env!("CARGO_MANIFEST_DIR")).parent().unwrap();
        let contract = toml::from_str(include_str!("../../../contract/contract.toml")).unwrap();
        let model = super::super::collect(root).unwrap();
        let schema = tlv::load(root, &model).unwrap();
        (contract, model, schema)
    }

    #[test]
    fn payload_associations_resolve_and_may_share_a_type() {
        let (contract, model, schema) = setup();
        validate(&contract, &model, &schema).unwrap();
        let cpp = render_cpp(
            &contract,
            schema.field_id("Welcome", "protocol_minor").unwrap(),
        );
        assert!(cpp.contains("enum class RpcOperation : std::uint8_t"));
        let payload = |name| {
            contract
                .message
                .iter()
                .find(|message| message.name == name)
                .unwrap()
                .payload
                .as_deref()
        };
        assert_eq!(payload("ExecOpened"), payload("ExecWriteResponse"));
        assert_eq!(contract.rpc.len(), 3);
        assert!(!contract.rpc.iter().any(|rpc| matches!(
            rpc.name.as_str(),
            "ExecOpen" | "ExecRelease" | "ExecWrite" | "FileRead" | "FileWrite" | "ImageRead"
        )));
    }

    #[test]
    fn distinct_requests_may_share_one_response_kind() {
        let (mut contract, model, schema) = setup();
        let mut request = contract
            .message
            .iter()
            .find(|message| message.name == "FileEditRequest")
            .unwrap()
            .clone();
        request.name = "FileEditAgainRequest".into();
        request.id = 200;
        contract.message.push(request);
        contract.rpc.push(crate::RpcSpec {
            name: "FileEditAgain".into(),
            request: "FileEditAgainRequest".into(),
            response: "FileEditResponse".into(),
        });
        validate(&contract, &model, &schema).unwrap();
    }

    #[test]
    fn fixture_dispatch_covers_new_kinds_and_uses_descriptor_payloads() {
        let (mut contract, model, schema) = setup();
        let mut message = contract
            .message
            .iter()
            .find(|message| message.name == "ExecOpened")
            .unwrap()
            .clone();
        message.name = "FutureOpened".into();
        message.id = 200;
        contract.message.push(message);
        validate(&contract, &model, &schema).unwrap();
        let rust = render_rust_fixture(&contract);
        let cpp = render_cpp_fixture(&contract);
        for message in &contract.message {
            assert_eq!(
                rust.matches(&format!("MessageKind::{} =>", message.name))
                    .count(),
                2
            );
            assert_eq!(
                cpp.matches(&format!("case MessageKind::{}:", message.name))
                    .count(),
                2
            );
        }
        assert!(rust.contains("<message::FutureOpened as Message>::Payload>"));
        assert!(cpp.contains("MessageTraits<MessageKind::FutureOpened>::Payload>"));
        assert!(!rust.contains("<message::RawData as Message>::Payload>"));
        assert!(!cpp.contains("MessageTraits<MessageKind::RawData>::Payload>"));
    }

    #[test]
    fn rejects_missing_unknown_wrong_module_and_noncodec_payloads() {
        let (mut contract, mut model, schema) = setup();
        let index = contract
            .message
            .iter()
            .position(|message| message.name == "FileReadRequest")
            .unwrap();
        let original = contract.message[index].clone();
        for bad in [
            None,
            Some("rpc::Missing".into()),
            Some("wire_contract::FileReadRequest".into()),
        ] {
            contract.message[index].payload = bad;
            assert!(validate(&contract, &model, &schema).is_err());
        }
        contract.message[index] = original;
        model
            .structs
            .iter_mut()
            .find(|item| item.name == "FileReadRequest")
            .unwrap()
            .fields[0]
            .ty = TypeRef::Json;
        assert!(validate(&contract, &model, &schema).is_err());
    }

    #[test]
    fn rejects_wrong_encoding_and_payload_minor() {
        let (mut contract, model, schema) = setup();
        let file = contract
            .message
            .iter()
            .position(|message| message.name == "FileReadRequest")
            .unwrap();
        let hello = contract
            .message
            .iter()
            .position(|message| message.name == "Hello")
            .unwrap();
        contract.message[file].encoding = MessageEncoding::Raw;
        assert!(validate(&contract, &model, &schema).is_err());
        contract.message[file].encoding = MessageEncoding::Tlv;
        contract.message[hello].encoding = MessageEncoding::Tlv;
        assert!(validate(&contract, &model, &schema).is_err());
        contract.message[hello].encoding = MessageEncoding::Bootstrap;
        let mut text = std::fs::read_to_string(
            Path::new(env!("CARGO_MANIFEST_DIR"))
                .parent()
                .unwrap()
                .join("contract/id_tlv.toml"),
        )
        .unwrap();
        text = text.replace(
            "[struct.FileReadRequest]",
            "[struct.FileReadRequest]\nsince_minor = 1",
        );
        let schema: tlv::Schema = toml::from_str(&text).unwrap();
        assert!(validate(&contract, &model, &schema).is_err());
    }

    #[test]
    fn rejects_unknown_duplicate_and_nonrpc_message_pairs() {
        let (mut contract, model, schema) = setup();
        let original = contract.rpc[0].clone();
        for (request, response) in [
            ("Missing", "ExecWriteResponse"),
            ("ExecWriteStart", "Missing"),
            ("Hello", "ExecWriteResponse"),
            ("RawData", "ExecWriteResponse"),
            ("ExecWriteStart", "ExecWriteStart"),
            ("FileEditRequest", "ExecWriteResponse"),
        ] {
            contract.rpc[0].request = request.into();
            contract.rpc[0].response = response.into();
            assert!(validate(&contract, &model, &schema).is_err());
        }
        contract.rpc[0] = original.clone();
        contract.rpc.push(original);
        assert!(validate(&contract, &model, &schema).is_err());
    }
}
