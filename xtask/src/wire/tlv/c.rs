//! C wire-type and ID-TLV codec emitter.
//!
//! The output is a concrete C89-compatible representation of the Rust wire
//! model. It shares the same ordering, field IDs, presence rules, and minor
//! gates as the Rust and C++ emitters.

use std::collections::BTreeSet;
use std::path::Path;

use anyhow::{Result, bail};

use super::super::{EnumDef, FieldDef, Model, OrderedItem, StructDef, TypeRef, order, snake_case};
use super::{EnumSchema, Openness, Presence, Schema, StructSchema};
use crate::{Contract, MessageEncoding};

const CONTRACT_H: &str = "crates/remote-exec-daemon-c89/include/rex/generated/contract.h";
const CONTRACT_C: &str = "crates/remote-exec-daemon-c89/src/generated/contract.c";
const MESSAGES_H: &str = "crates/remote-exec-daemon-c89/include/rex/generated/messages.h";
const MESSAGES_C: &str = "crates/remote-exec-daemon-c89/src/generated/messages.c";
const TYPES_H: &str = "crates/remote-exec-daemon-c89/include/rex/generated/wire_types.h";
const TYPES_C: &str = "crates/remote-exec-daemon-c89/src/generated/wire_tlv.c";
const TEST_CASES_H: &str = "crates/remote-exec-daemon-c89/tests/generated/wire_test_cases.h";

fn shouty(name: &str) -> String {
    snake_case(name).to_uppercase()
}

fn c_ident(name: &str) -> String {
    const KEYWORDS: &[&str] = &[
        "auto", "break", "case", "char", "const", "continue", "default", "do", "double", "else",
        "enum", "extern", "float", "for", "goto", "if", "int", "long", "register", "return",
        "short", "signed", "sizeof", "static", "struct", "switch", "typedef", "union", "unsigned",
        "void", "volatile", "while",
    ];
    if KEYWORDS.contains(&name) {
        format!("f_{name}")
    } else {
        name.to_string()
    }
}

fn c_type(ty: &TypeRef) -> Result<String> {
    Ok(match ty {
        TypeRef::String => "rex_str".to_string(),
        TypeRef::Bool => "rex_bool".to_string(),
        TypeRef::U8 => "rex_u8".to_string(),
        TypeRef::U16 => "rex_u16".to_string(),
        TypeRef::U32 => "rex_u32".to_string(),
        TypeRef::U64 => "rex_u64".to_string(),
        TypeRef::I32 => "rex_i32".to_string(),
        TypeRef::I64 => "rex_i64".to_string(),
        TypeRef::F64 => "double".to_string(),
        TypeRef::Blob => "rex_blob".to_string(),
        TypeRef::Extensions => "rex_extensions".to_string(),
        TypeRef::Bytes(_) => bail!("byte arrays are only supported as struct fields"),
        TypeRef::Vec(inner) if matches!(**inner, TypeRef::U8) => "rex_blob".to_string(),
        TypeRef::Vec(_) => "rex_vec".to_string(),
        TypeRef::Named(name) => format!("rex_wire_{name}"),
        TypeRef::Json => bail!("JSON fields have no TLV codec"),
    })
}

fn element_type(ty: &TypeRef) -> Result<String> {
    match ty {
        TypeRef::Bytes(_) => bail!("byte arrays cannot be vector elements"),
        TypeRef::Vec(_) => bail!("nested vectors are not supported by the C emitter"),
        TypeRef::Json => bail!("JSON fields have no TLV codec"),
        other => c_type(other),
    }
}

fn blocked_type(ty: &TypeRef, blocked: &BTreeSet<String>) -> bool {
    match ty {
        TypeRef::Json => true,
        TypeRef::Named(name) => blocked.contains(name),
        TypeRef::Vec(inner) => blocked_type(inner, blocked),
        _ => false,
    }
}

fn item_name<'a>(item: &'a OrderedItem<'a>) -> &'a str {
    match item {
        OrderedItem::Struct(item) => &item.name,
        OrderedItem::Enum(item) => &item.name,
    }
}

fn blocked_names(items: &[OrderedItem<'_>]) -> BTreeSet<String> {
    let mut blocked = BTreeSet::new();
    for item in items {
        let bad = match item {
            OrderedItem::Struct(item) => item
                .fields
                .iter()
                .any(|field| blocked_type(&field.ty, &blocked)),
            OrderedItem::Enum(item) => item.variants.iter().any(|variant| {
                variant
                    .payload
                    .as_ref()
                    .is_some_and(|payload| blocked_type(payload, &blocked))
            }),
        };
        if bad {
            blocked.insert(item_name(item).to_string());
        }
    }
    blocked
}

fn sorted_fields<'a>(item: &'a StructDef, spec: &StructSchema) -> Vec<&'a FieldDef> {
    let mut fields: Vec<&FieldDef> = item.fields.iter().collect();
    fields.sort_by_key(|field| spec.fields[&field.name].id);
    fields
}

fn presence_rank(presence: Presence) -> u32 {
    match presence {
        Presence::Required => 0,
        Presence::Optional => 1,
        Presence::Defaulted => 2,
    }
}

fn payload_type_names(contract: &Contract) -> Vec<String> {
    let mut names = BTreeSet::new();
    for message in &contract.message {
        if let Some(payload) = message.payload.as_deref() {
            if let Some((_, name)) = payload.split_once("::") {
                names.insert(name.to_string());
            }
        }
    }
    names.into_iter().collect()
}

fn payload_enum_name(payload: Option<&str>) -> String {
    match payload.and_then(|value| value.split_once("::")) {
        Some((_, name)) => format!("REX_PAYLOAD_{}", shouty(name)),
        None => "REX_PAYLOAD_NONE".to_string(),
    }
}

fn encoding_name(encoding: MessageEncoding) -> &'static str {
    match encoding {
        MessageEncoding::Tlv => "REX_MESSAGE_ENCODING_TLV",
        MessageEncoding::Bootstrap => "REX_MESSAGE_ENCODING_BOOTSTRAP",
        MessageEncoding::Raw => "REX_MESSAGE_ENCODING_RAW",
    }
}

fn render_enum_values(out: &mut String, values: impl Iterator<Item = String>) {
    let mut values = values.peekable();
    while let Some(value) = values.next() {
        out.push_str("    ");
        out.push_str(&value);
        if values.peek().is_some() {
            out.push(',');
        }
        out.push('\n');
    }
}

fn render_contract(contract: &Contract) -> String {
    let mut out = String::new();
    out.push_str("/* @generated by `cargo xtask gen` from contract/contract.toml. */\n");
    out.push_str("#ifndef REX_GENERATED_CONTRACT_H\n#define REX_GENERATED_CONTRACT_H\n\n");
    out.push_str("#include \"rex/rex_types.h\"\n\n");
    out.push_str(&format!(
        "#define REX_PROTOCOL_MAGIC \"{}\"\n",
        contract.protocol.magic
    ));
    out.push_str(&format!(
        "#define REX_PROTOCOL_MAJOR {}U\n",
        contract.protocol.major
    ));
    out.push_str(&format!(
        "#define REX_PROTOCOL_MIN_MINOR {}U\n",
        contract.protocol.min_minor
    ));
    out.push_str(&format!(
        "#define REX_PROTOCOL_MAX_MINOR {}U\n",
        contract.protocol.max_minor
    ));
    out.push_str(&format!(
        "#define REX_PROTOCOL_PREFACE_BYTES {}U\n",
        contract.protocol.magic.len() + 2
    ));
    let max_message = contract
        .limits
        .get("max_envelope_bytes")
        .copied()
        .unwrap_or(8_388_608);
    out.push_str(&format!(
        "#define REX_MAX_MESSAGE_BYTES {}ULL\n",
        max_message
    ));
    for (name, value) in &contract.limits {
        out.push_str(&format!(
            "#define REX_LIMIT_{} {}ULL\n",
            shouty(name),
            value
        ));
    }
    out.push_str(&format!(
        "\n#define REX_ERROR_KIND_COUNT {}U\n\n",
        contract.error_kind.len()
    ));
    out.push_str("typedef enum {\n");
    render_enum_values(
        &mut out,
        contract
            .error_kind
            .iter()
            .enumerate()
            .map(|(index, kind)| format!("REX_ERROR_KIND_{} = {}", shouty(&kind.name), index)),
    );
    out.push_str("} rex_error_kind;\n\n");
    out.push_str("typedef struct {\n");
    out.push_str("    const char *wire;\n");
    out.push_str("    rex_error_kind kind;\n");
    out.push_str("    rex_bool retryable;\n");
    out.push_str("} rex_error_spec;\n\n");
    out.push_str("const char *rex_error_kind_name(rex_error_kind kind);\n");
    out.push_str("const rex_error_spec *rex_error_spec_by_wire(const char *wire);\n");
    out.push_str("\n#endif\n");
    out
}

fn render_contract_c(contract: &Contract) -> String {
    let mut out = String::new();
    out.push_str("/* @generated by `cargo xtask gen` from contract/contract.toml. */\n");
    out.push_str("#include \"rex/generated/contract.h\"\n\n");
    out.push_str("#include <string.h>\n\n");
    out.push_str("static const char *const kErrorKindNames[] = {\n");
    for kind in &contract.error_kind {
        out.push_str(&format!("    \"{}\",\n", kind.name));
    }
    out.push_str("};\n\n");
    out.push_str(
        "const char *rex_error_kind_name(rex_error_kind kind)\n{\n    rex_u32 index = (rex_u32)kind;\n    if (index < REX_ERROR_KIND_COUNT)\n        return kErrorKindNames[index];\n    return \"\";\n}\n\n",
    );
    out.push_str(&format!(
        "#define REX_ERROR_SPEC_COUNT {}U\n\n",
        contract.error.len()
    ));
    out.push_str("static const rex_error_spec kErrorSpecs[] = {\n");
    for error in &contract.error {
        out.push_str(&format!(
            "    {{ \"{}\", REX_ERROR_KIND_{}, {} }},\n",
            error.wire,
            shouty(&error.kind),
            if error.retryable {
                "REX_TRUE"
            } else {
                "REX_FALSE"
            }
        ));
    }
    out.push_str("};\n\n");
    out.push_str("const rex_error_spec *rex_error_spec_by_wire(const char *wire)\n{\n");
    out.push_str("    rex_u32 index;\n");
    out.push_str("    if (wire == NULL)\n");
    out.push_str("        return NULL;\n");
    out.push_str("    for (index = 0U; index < REX_ERROR_SPEC_COUNT; ++index) {\n");
    out.push_str("        if (strcmp(kErrorSpecs[index].wire, wire) == 0)\n");
    out.push_str("            return &kErrorSpecs[index];\n");
    out.push_str("    }\n    return NULL;\n}\n");
    out
}

fn render_messages_h(contract: &Contract) -> String {
    let mut out = String::new();
    out.push_str("/* @generated by `cargo xtask gen` from contract/contract.toml. */\n");
    out.push_str("#ifndef REX_GENERATED_MESSAGES_H\n#define REX_GENERATED_MESSAGES_H\n\n");
    out.push_str("#include \"rex/rex_types.h\"\n");
    out.push_str("#include \"rex/generated/contract.h\"\n\n");
    out.push_str("typedef enum {\n");
    render_enum_values(
        &mut out,
        contract
            .message
            .iter()
            .map(|message| format!("REX_MSG_{} = {}", shouty(&message.name), message.id)),
    );
    out.push_str("} rex_message_kind;\n\n");
    out.push_str("typedef enum {\n");
    let payload_names = payload_type_names(contract);
    render_enum_values(
        &mut out,
        std::iter::once("REX_PAYLOAD_NONE = 0".to_string()).chain(
            payload_names
                .iter()
                .enumerate()
                .map(|(index, name)| format!("REX_PAYLOAD_{} = {}", shouty(name), index + 1)),
        ),
    );
    out.push_str("} rex_message_payload;\n\n");
    out.push_str("typedef enum {\n");
    out.push_str("    REX_MESSAGE_ENCODING_TLV = 0,\n");
    out.push_str("    REX_MESSAGE_ENCODING_BOOTSTRAP,\n");
    out.push_str("    REX_MESSAGE_ENCODING_RAW\n");
    out.push_str("} rex_message_encoding;\n\n");
    out.push_str("rex_bool rex_message_kind_from_id(rex_u8 id, rex_message_kind *out);\n");
    out.push_str("const char *rex_message_kind_name(rex_message_kind kind);\n");
    out.push_str("rex_u16 rex_message_since_minor(rex_message_kind kind);\n");
    out.push_str("rex_u64 rex_message_max_envelope_bytes(rex_message_kind kind);\n");
    out.push_str("rex_message_payload rex_message_payload_for(rex_message_kind kind);\n");
    out.push_str("rex_message_encoding rex_message_encoding_for(rex_message_kind kind);\n");
    out.push_str("\n#endif\n");
    out
}

fn render_messages_c(contract: &Contract) -> String {
    let mut out = String::new();
    out.push_str("/* @generated by `cargo xtask gen` from contract/contract.toml. */\n");
    out.push_str("#include \"rex/generated/messages.h\"\n\n");
    out.push_str("typedef struct {\n");
    out.push_str("    rex_message_kind kind;\n");
    out.push_str("    rex_u8 id;\n");
    out.push_str("    const char *name;\n");
    out.push_str("    rex_u16 since_minor;\n");
    out.push_str("    rex_u64 max_envelope_bytes;\n");
    out.push_str("    rex_message_payload payload;\n");
    out.push_str("    rex_message_encoding encoding;\n");
    out.push_str("} rex_message_info;\n\n");
    out.push_str("static const rex_message_info kMessages[] = {\n");
    let default_max = contract
        .limits
        .get("max_envelope_bytes")
        .copied()
        .unwrap_or(8_388_608);
    for message in &contract.message {
        out.push_str(&format!(
            "    {{ REX_MSG_{}, {}U, \"{}\", {}U, {}ULL, {}, {} }},\n",
            shouty(&message.name),
            message.id,
            message.name,
            message.since_minor,
            message.max_envelope_bytes.unwrap_or(default_max),
            payload_enum_name(message.payload.as_deref()),
            encoding_name(message.encoding)
        ));
    }
    out.push_str("};\n\n");
    out.push_str(&format!(
        "#define REX_MESSAGE_COUNT {}U\n\n",
        contract.message.len()
    ));
    out.push_str("rex_bool rex_message_kind_from_id(rex_u8 id, rex_message_kind *out)\n{\n");
    out.push_str("    rex_u32 index;\n");
    out.push_str("    for (index = 0U; index < REX_MESSAGE_COUNT; ++index) {\n");
    out.push_str("        if (kMessages[index].id == id) {\n");
    out.push_str("            *out = kMessages[index].kind;\n");
    out.push_str("            return REX_TRUE;\n");
    out.push_str("        }\n");
    out.push_str("    }\n    return REX_FALSE;\n}\n\n");
    out.push_str("const char *rex_message_kind_name(rex_message_kind kind)\n{\n");
    out.push_str("    rex_u32 index;\n");
    out.push_str("    for (index = 0U; index < REX_MESSAGE_COUNT; ++index) {\n");
    out.push_str("        if (kMessages[index].kind == kind)\n");
    out.push_str("            return kMessages[index].name;\n");
    out.push_str("    }\n    return \"\";\n}\n\n");
    out.push_str("rex_u16 rex_message_since_minor(rex_message_kind kind)\n{\n");
    out.push_str("    rex_u32 index;\n");
    out.push_str("    for (index = 0U; index < REX_MESSAGE_COUNT; ++index) {\n");
    out.push_str("        if (kMessages[index].kind == kind)\n");
    out.push_str("            return kMessages[index].since_minor;\n");
    out.push_str("    }\n    return 0U;\n}\n\n");
    out.push_str("rex_u64 rex_message_max_envelope_bytes(rex_message_kind kind)\n{\n");
    out.push_str("    rex_u32 index;\n");
    out.push_str("    for (index = 0U; index < REX_MESSAGE_COUNT; ++index) {\n");
    out.push_str("        if (kMessages[index].kind == kind)\n");
    out.push_str("            return kMessages[index].max_envelope_bytes;\n");
    out.push_str("    }\n    return REX_MAX_MESSAGE_BYTES;\n}\n\n");
    out.push_str("rex_message_payload rex_message_payload_for(rex_message_kind kind)\n{\n");
    out.push_str("    rex_u32 index;\n");
    out.push_str("    for (index = 0U; index < REX_MESSAGE_COUNT; ++index) {\n");
    out.push_str("        if (kMessages[index].kind == kind)\n");
    out.push_str("            return kMessages[index].payload;\n");
    out.push_str("    }\n    return REX_PAYLOAD_NONE;\n}\n\n");
    out.push_str("rex_message_encoding rex_message_encoding_for(rex_message_kind kind)\n{\n");
    out.push_str("    rex_u32 index;\n");
    out.push_str("    for (index = 0U; index < REX_MESSAGE_COUNT; ++index) {\n");
    out.push_str("        if (kMessages[index].kind == kind)\n");
    out.push_str("            return kMessages[index].encoding;\n");
    out.push_str("    }\n    return REX_MESSAGE_ENCODING_TLV;\n}\n");
    out
}

fn render_types_h(
    items: &[OrderedItem<'_>],
    schema: &Schema,
    blocked: &BTreeSet<String>,
) -> Result<String> {
    let mut out = String::new();
    out.push_str("/* @generated by `cargo xtask gen` from the wire_contract module. */\n");
    out.push_str("#ifndef REX_GENERATED_WIRE_TYPES_H\n#define REX_GENERATED_WIRE_TYPES_H\n\n");
    out.push_str("#include \"rex/rex_wire.h\"\n\n");
    for item in items {
        let name = item_name(item);
        if blocked.contains(name) {
            continue;
        }
        match item {
            OrderedItem::Struct(item) => {
                let spec = &schema.structs[name];
                out.push_str(&format!("/* {} */\n", name));
                for field in &item.fields {
                    let slot = &spec.fields[&field.name];
                    let base = format!("{}_{}", shouty(name), shouty(&field.name));
                    out.push_str(&format!("#define REX_ID_{} {}U\n", base, slot.id));
                    out.push_str(&format!(
                        "#define REX_PRESENCE_{} {}U\n",
                        base,
                        presence_rank(slot.presence)
                    ));
                    out.push_str(&format!(
                        "#define REX_SINCE_{} {}U\n",
                        base, slot.since_minor
                    ));
                }
                out.push_str(&format!("typedef struct rex_wire_{} {{\n", name));
                if item.newtype {
                    let field = &item.fields[0];
                    match &field.ty {
                        TypeRef::Bytes(size) => {
                            out.push_str(&format!("    rex_u8 value[{}];\n", size));
                        }
                        other => {
                            out.push_str(&format!("    {} value;\n", c_type(other)?));
                        }
                    }
                } else if item.fields.is_empty() {
                    out.push_str("    rex_u8 unused;\n");
                } else {
                    for field in &item.fields {
                        if field.optional {
                            out.push_str(&format!("    rex_bool has_{};\n", c_ident(&field.name)));
                        }
                        out.push_str(&format!("    {}\n", field_decl(field)?));
                    }
                }
                out.push_str(&format!("}} rex_wire_{};\n", name));
                emit_prototypes(&mut out, name);
                out.push('\n');
            }
            OrderedItem::Enum(item) => {
                let spec = &schema.enums[name];
                out.push_str(&format!("/* {} */\n", name));
                if item.tagging.is_some() {
                    for variant in &item.variants {
                        out.push_str(&format!(
                            "#define REX_WIRE_{}_KIND_{} {}U\n",
                            shouty(name),
                            shouty(&variant.rust),
                            spec.variants[&variant.rust].id
                        ));
                    }
                    out.push_str(&format!("typedef struct rex_wire_{} {{\n", name));
                    out.push_str("    rex_u32 kind;\n");
                    out.push_str("    union {\n");
                    let mut has_payload = false;
                    for variant in &item.variants {
                        if let Some(payload) = &variant.payload {
                            has_payload = true;
                            out.push_str(&format!(
                                "        {} as_{};\n",
                                c_type(payload)?,
                                snake_case(&variant.rust)
                            ));
                        }
                    }
                    if !has_payload {
                        out.push_str("        rex_u8 unused;\n");
                    }
                    out.push_str("    } value;\n");
                    out.push_str(&format!("}} rex_wire_{};\n", name));
                } else {
                    out.push_str(&format!("typedef rex_u32 rex_wire_{};\n", name));
                    for variant in &item.variants {
                        out.push_str(&format!(
                            "#define REX_WIRE_{}_{} {}U\n",
                            shouty(name),
                            shouty(&variant.rust),
                            spec.variants[&variant.rust].id
                        ));
                    }
                }
                emit_prototypes(&mut out, name);
                out.push('\n');
            }
        }
    }
    out.push_str("#endif\n");
    Ok(out)
}

fn field_decl(field: &FieldDef) -> Result<String> {
    match &field.ty {
        TypeRef::Bytes(size) => Ok(format!("rex_u8 {}[{}];", c_ident(&field.name), size)),
        other => Ok(format!("{} {};", c_type(other)?, c_ident(&field.name))),
    }
}

fn emit_prototypes(out: &mut String, name: &str) {
    out.push_str(&format!(
        "rex_result rex_wire_{name}_decode(rex_view bytes, rex_wire_{name} *out, rex_arena *arena, rex_u16 minor, rex_error *err);\n"
    ));
    out.push_str(&format!(
        "rex_size rex_wire_{name}_size(const rex_wire_{name} *value, rex_u16 minor);\n"
    ));
    out.push_str(&format!(
        "rex_result rex_wire_{name}_write(rex_buf *out, const rex_wire_{name} *value, rex_u16 minor, rex_error *err);\n"
    ));
}

fn size_expr(ty: &TypeRef, expr: &str, minor: &str) -> Result<String> {
    Ok(match ty {
        TypeRef::U8 | TypeRef::U16 | TypeRef::U32 | TypeRef::U64 => {
            format!("rex_uvarint_size((rex_u64)({}))", expr)
        }
        TypeRef::I32 | TypeRef::I64 => {
            format!("rex_uvarint_size(rex_zigzag_encode((rex_i64)({})))", expr)
        }
        TypeRef::Bool => "1U".to_string(),
        TypeRef::F64 => "8U".to_string(),
        TypeRef::String | TypeRef::Blob => format!("({}).len", expr),
        TypeRef::Extensions => format!("rex_wire_extensions_size(&({}))", expr),
        TypeRef::Bytes(size) => format!("{}U", size),
        TypeRef::Named(name) => {
            format!("rex_wire_{name}_size(&({}), {minor})", expr)
        }
        TypeRef::Vec(inner) if matches!(**inner, TypeRef::U8) => format!("({}).len", expr),
        TypeRef::Vec(_) => bail!("vector size requires statement generation"),
        TypeRef::Json => bail!("JSON fields have no TLV codec"),
    })
}

fn size_value(
    out: &mut String,
    ty: &TypeRef,
    expr: &str,
    minor: &str,
    target: &str,
    indent: &str,
) -> Result<()> {
    if let TypeRef::Vec(inner) = ty {
        if matches!(**inner, TypeRef::U8) {
            out.push_str(&format!(
                "{indent}{target} += rex_uvarint_size((rex_u64)({expr}).len);\n"
            ));
            return Ok(());
        }
        let element = element_type(inner)?;
        out.push_str(&format!(
            "{indent}{target} += rex_uvarint_size((rex_u64)({expr}).count);\n"
        ));
        out.push_str(&format!("{indent}{{\n"));
        out.push_str(&format!("{indent}    rex_size i;\n"));
        out.push_str(&format!("{indent}    rex_size n;\n"));
        out.push_str(&format!(
            "{indent}    for (i = 0U; i < ({expr}).count; ++i) {{\n"
        ));
        out.push_str(&format!(
            "{indent}        {element} *e = &(({element} *)({expr}).items)[i];\n"
        ));
        out.push_str(&format!("{indent}        n = 0U;\n"));
        size_value(out, inner, "(*e)", minor, "n", &format!("{indent}        "))?;
        out.push_str(&format!(
            "{indent}        {target} += rex_uvarint_size(n) + n;\n"
        ));
        out.push_str(&format!("{indent}    }}\n"));
        out.push_str(&format!("{indent}}}\n"));
        return Ok(());
    }
    out.push_str(&format!(
        "{indent}{target} += {};\n",
        size_expr(ty, expr, minor)?
    ));
    Ok(())
}

fn write_expr(out: &mut String, ty: &TypeRef, expr: &str, minor: &str, indent: &str) -> Result<()> {
    let statement = match ty {
        TypeRef::U8 | TypeRef::U16 | TypeRef::U32 | TypeRef::U64 => {
            format!("rex_uvarint_write(out, (rex_u64)({}), err)", expr)
        }
        TypeRef::I32 | TypeRef::I64 => format!(
            "rex_uvarint_write(out, rex_zigzag_encode((rex_i64)({})), err)",
            expr
        ),
        TypeRef::Bool => format!("rex_buf_append_u8(out, ({}) ? 1U : 0U, err)", expr),
        TypeRef::F64 => format!("rex_wire_f64_write(out, {}, err)", expr),
        TypeRef::String | TypeRef::Blob => {
            format!("rex_buf_append(out, ({}).data, ({}).len, err)", expr, expr)
        }
        TypeRef::Extensions => format!("rex_wire_extensions_write(out, &({}), err)", expr),
        TypeRef::Bytes(size) => format!("rex_buf_append(out, ({}), {}U, err)", expr, size),
        TypeRef::Named(name) => format!("rex_wire_{name}_write(out, &({expr}), {minor}, err)"),
        TypeRef::Vec(inner) if matches!(**inner, TypeRef::U8) => {
            format!("rex_buf_append(out, ({}).data, ({}).len, err)", expr, expr)
        }
        TypeRef::Vec(_) => bail!("vector write requires statement generation"),
        TypeRef::Json => bail!("JSON fields have no TLV codec"),
    };
    out.push_str(&format!(
        "{indent}result = {statement};\n{indent}if (result != REX_OK) return result;\n"
    ));
    Ok(())
}

fn write_value(
    out: &mut String,
    ty: &TypeRef,
    expr: &str,
    minor: &str,
    indent: &str,
) -> Result<()> {
    if let TypeRef::Vec(inner) = ty {
        if matches!(**inner, TypeRef::U8) {
            return write_expr(out, ty, expr, minor, indent);
        }
        let element = element_type(inner)?;
        out.push_str(&format!(
            "{indent}result = rex_uvarint_write(out, (rex_u64)({expr}).count, err);\n"
        ));
        out.push_str(&format!("{indent}if (result != REX_OK) return result;\n"));
        out.push_str(&format!("{indent}{{\n"));
        out.push_str(&format!("{indent}    rex_size i;\n"));
        out.push_str(&format!("{indent}    rex_size n;\n"));
        out.push_str(&format!(
            "{indent}    for (i = 0U; i < ({expr}).count; ++i) {{\n"
        ));
        out.push_str(&format!(
            "{indent}        {element} *e = &(({element} *)({expr}).items)[i];\n"
        ));
        out.push_str(&format!("{indent}        n = 0U;\n"));
        size_value(out, inner, "(*e)", minor, "n", &format!("{indent}        "))?;
        out.push_str(&format!(
            "{indent}        result = rex_uvarint_write(out, (rex_u64)n, err);\n"
        ));
        out.push_str(&format!(
            "{indent}        if (result != REX_OK) return result;\n"
        ));
        write_value(out, inner, "(*e)", minor, &format!("{indent}        "))?;
        out.push_str(&format!("{indent}    }}\n"));
        out.push_str(&format!("{indent}}}\n"));
        return Ok(());
    }
    write_expr(out, ty, expr, minor, indent)
}

fn decode_expr(ty: &TypeRef, view: &str, target: &str, minor: &str) -> Result<String> {
    Ok(match ty {
        TypeRef::U8 => format!("rex_wire_u8_decode({view}, &({target}), err)"),
        TypeRef::U16 => format!("rex_wire_u16_decode({view}, &({target}), err)"),
        TypeRef::U32 => format!("rex_wire_u32_decode({view}, &({target}), err)"),
        TypeRef::U64 => format!("rex_wire_u64_decode({view}, &({target}), err)"),
        TypeRef::I32 => format!("rex_wire_i32_decode({view}, &({target}), err)"),
        TypeRef::I64 => format!("rex_wire_i64_decode({view}, &({target}), err)"),
        TypeRef::Bool => format!("rex_wire_bool_decode({view}, &({target}), err)"),
        TypeRef::F64 => format!("rex_wire_f64_decode({view}, &({target}), err)"),
        TypeRef::String => format!("rex_wire_string_decode({view}, &({target}), arena, err)"),
        TypeRef::Blob => format!("rex_wire_blob_decode({view}, &({target}), arena, err)"),
        TypeRef::Extensions => {
            format!("rex_wire_extensions_decode({view}, &({target}), arena, err)")
        }
        TypeRef::Bytes(size) => {
            format!("rex_wire_bytes_decode({view}, ({target}), {}U, err)", size)
        }
        TypeRef::Named(name) => {
            format!("rex_wire_{name}_decode({view}, &({target}), arena, {minor}, err)")
        }
        TypeRef::Vec(inner) if matches!(**inner, TypeRef::U8) => {
            format!("rex_wire_blob_decode({view}, &({target}), arena, err)")
        }
        TypeRef::Vec(_) => bail!("vector decode requires statement generation"),
        TypeRef::Json => bail!("JSON fields have no TLV codec"),
    })
}

fn decode_value(
    out: &mut String,
    ty: &TypeRef,
    view: &str,
    target: &str,
    minor: &str,
    indent: &str,
) -> Result<()> {
    if let TypeRef::Vec(inner) = ty {
        if matches!(**inner, TypeRef::U8) {
            let expression = decode_expr(ty, view, target, minor)?;
            out.push_str(&format!(
                "{indent}result = {expression};\n{indent}if (result != REX_OK) return result;\n"
            ));
            return Ok(());
        }
        let element = element_type(inner)?;
        out.push_str(&format!("{indent}{{\n"));
        out.push_str(&format!("{indent}    rex_size count = 0U;\n"));
        out.push_str(&format!("{indent}    rex_size offset = 0U;\n"));
        out.push_str(&format!("{indent}    rex_size elem_len = 0U;\n"));
        out.push_str(&format!("{indent}    rex_view elem;\n"));
        out.push_str(&format!("{indent}    rex_size i;\n"));
        out.push_str(&format!(
            "{indent}    result = rex_wire_vec_begin({view}, &count, &offset, err);\n"
        ));
        out.push_str(&format!(
            "{indent}    if (result != REX_OK) return result;\n"
        ));
        out.push_str(&format!("{indent}    if (count != 0U) {{\n"));
        out.push_str(&format!(
            "{indent}        if (count > REX_SIZE_MAX / sizeof({element})) {{\n"
        ));
        out.push_str(&format!(
            "{indent}            rex_error_set(err, REX_ERR_NOMEM, \"array allocation is too large\");\n"
        ));
        out.push_str(&format!("{indent}            return REX_ERR_NOMEM;\n"));
        out.push_str(&format!("{indent}        }}\n"));
        out.push_str(&format!(
            "{indent}        ({target}).items = rex_arena_alloc(arena, count * sizeof({element}), 8U, err);\n"
        ));
        out.push_str(&format!(
            "{indent}        if (({target}).items == NULL) return REX_ERR_NOMEM;\n"
        ));
        out.push_str(&format!("{indent}    }}\n"));
        out.push_str(&format!("{indent}    ({target}).count = count;\n"));
        out.push_str(&format!("{indent}    for (i = 0U; i < count; ++i) {{\n"));
        out.push_str(&format!(
            "{indent}        result = rex_wire_vec_next({view}, &offset, &elem_len, &elem, err);\n"
        ));
        out.push_str(&format!(
            "{indent}        if (result != REX_OK) return result;\n"
        ));
        decode_value(
            out,
            inner,
            "elem",
            &format!("(({element} *)({target}).items)[i]"),
            minor,
            &format!("{indent}        "),
        )?;
        out.push_str(&format!("{indent}    }}\n"));
        out.push_str(&format!(
            "{indent}    if (offset != {view}.len) {{\n{indent}        rex_error_set(err, REX_ERR_INVALID, \"trailing array bytes\");\n{indent}        return REX_ERR_INVALID;\n{indent}    }}\n"
        ));
        out.push_str(&format!("{indent}}}\n"));
        return Ok(());
    }
    let expression = decode_expr(ty, view, target, minor)?;
    out.push_str(&format!(
        "{indent}result = {expression};\n{indent}if (result != REX_OK) return result;\n"
    ));
    Ok(())
}

fn default_condition(ty: &TypeRef, expr: &str) -> Option<String> {
    match ty {
        TypeRef::String | TypeRef::Blob => Some(format!("({}).len != 0U", expr)),
        TypeRef::Vec(inner) if matches!(**inner, TypeRef::U8) => {
            Some(format!("({}).len != 0U", expr))
        }
        TypeRef::Vec(_) => Some(format!("({}).count != 0U", expr)),
        TypeRef::Bool => Some(format!("({}) != 0", expr)),
        TypeRef::U8 | TypeRef::U16 | TypeRef::U32 | TypeRef::U64 | TypeRef::I32 | TypeRef::I64 => {
            Some(format!("({}) != 0", expr))
        }
        TypeRef::F64 => Some(format!("({}) != 0.0", expr)),
        _ => None,
    }
}

fn open_condition(open: Openness) -> bool {
    matches!(open, Openness::Open)
}

fn render_struct_decode(out: &mut String, item: &StructDef, spec: &StructSchema) -> Result<()> {
    let name = &item.name;
    let fields = sorted_fields(item, spec);
    out.push_str(&format!(
        "rex_result rex_wire_{name}_decode(rex_view bytes, rex_wire_{name} *out, rex_arena *arena, rex_u16 minor, rex_error *err)\n{{\n"
    ));
    if item.newtype {
        out.push_str("    rex_result result;\n    (void)arena;\n    (void)minor;\n");
        let field = &item.fields[0];
        decode_value(out, &field.ty, "bytes", "out->value", "minor", "    ")?;
        out.push_str("    return REX_OK;\n}\n\n");
        return Ok(());
    }
    if item.fields.is_empty() {
        out.push_str("    (void)bytes;\n    (void)arena;\n    (void)minor;\n    (void)err;\n");
        out.push_str("    memset(out, 0, sizeof(*out));\n    return REX_OK;\n}\n\n");
        return Ok(());
    }
    out.push_str("    rex_result result;\n");
    out.push_str("    rex_tlv_reader reader;\n");
    out.push_str("    rex_tlv_field field;\n");
    out.push_str("    rex_tlv_result next;\n");
    out.push_str(&format!("    rex_u8 seen[{}];\n", fields.len()));
    out.push_str("    (void)arena;\n    (void)minor;\n");
    out.push_str("    memset(out, 0, sizeof(*out));\n");
    out.push_str("    memset(seen, 0, sizeof(seen));\n");
    out.push_str("    rex_tlv_reader_init(&reader, bytes);\n");
    out.push_str("    for (;;) {\n");
    out.push_str("        next = rex_tlv_next(&reader, &field, err);\n");
    out.push_str("        if (next == REX_TLV_END)\n            break;\n");
    out.push_str("        if (next != REX_TLV_FIELD)\n            return REX_ERR_INVALID;\n");
    out.push_str("        switch (field.id) {\n");
    for (index, field) in fields.iter().enumerate() {
        let slot = &spec.fields[&field.name];
        out.push_str(&format!("        case {}U: {{\n", slot.id));
        if slot.since_minor != 0 {
            out.push_str(&format!(
                "            if (minor < {}U) break;\n",
                slot.since_minor
            ));
        }
        out.push_str(&format!(
            "            if (seen[{index}]) {{\n                rex_error_set(err, REX_ERR_INVALID, \"duplicate field\");\n                return REX_ERR_INVALID;\n            }}\n"
        ));
        out.push_str(&format!("            seen[{index}] = 1U;\n"));
        out.push_str("            {\n                rex_view view;\n");
        out.push_str("                view.data = field.payload;\n");
        out.push_str("                view.len = field.len;\n");
        if field.optional {
            out.push_str(&format!(
                "                out->has_{} = REX_TRUE;\n",
                c_ident(&field.name)
            ));
        }
        decode_value(
            out,
            &field.ty,
            "view",
            &format!("out->{}", c_ident(&field.name)),
            "minor",
            "                ",
        )?;
        out.push_str("            }\n            break;\n        }\n");
    }
    out.push_str("        default:\n            break;\n        }\n    }\n");
    for (index, field) in fields.iter().enumerate() {
        let slot = &spec.fields[&field.name];
        if slot.presence == Presence::Required {
            out.push_str(&format!(
                "    if (!seen[{index}]) {{\n        rex_error_set(err, REX_ERR_INVALID, \"missing required field\");\n        return REX_ERR_INVALID;\n    }}\n"
            ));
        }
    }
    out.push_str("    return REX_OK;\n}\n\n");
    Ok(())
}

fn render_struct_size(out: &mut String, item: &StructDef, spec: &StructSchema) -> Result<()> {
    let name = &item.name;
    out.push_str(&format!(
        "rex_size rex_wire_{name}_size(const rex_wire_{name} *value, rex_u16 minor)\n{{\n"
    ));
    if item.newtype {
        let field = &item.fields[0];
        out.push_str(&format!(
            "    (void)value;\n    (void)minor;\n    return {};\n}}\n\n",
            size_expr(&field.ty, "value->value", "minor")?
        ));
        return Ok(());
    }
    if item.fields.is_empty() && spec.legacy_u64.is_empty() {
        out.push_str("    (void)value;\n    (void)minor;\n    return 0U;\n}\n\n");
        return Ok(());
    }
    out.push_str("    rex_size total = 0U;\n");
    out.push_str("    (void)value;\n    (void)minor;\n");
    for field in sorted_fields(item, spec) {
        let slot = &spec.fields[&field.name];
        let mut indent = "    ";
        if slot.since_minor != 0 {
            out.push_str(&format!("    if (minor >= {}U) {{\n", slot.since_minor));
            indent = "        ";
        }
        let field_expr = format!("value->{}", c_ident(&field.name));
        let condition = if field.optional {
            Some(format!("value->has_{}", c_ident(&field.name)))
        } else if slot.presence == Presence::Defaulted {
            default_condition(&field.ty, &field_expr)
        } else {
            None
        };
        let has_condition = condition.is_some();
        let inner_indent;
        if let Some(ref condition) = condition {
            out.push_str(&format!("{indent}if ({condition}) {{\n"));
            inner_indent = format!("{indent}    ");
        } else {
            inner_indent = indent.to_string();
        }
        out.push_str(&format!(
            "{inner_indent}{{\n{inner_indent}    rex_size payload = 0U;\n"
        ));
        size_value(
            out,
            &field.ty,
            &field_expr,
            "minor",
            "payload",
            &format!("{inner_indent}    "),
        )?;
        out.push_str(&format!(
            "{inner_indent}    total += rex_wire_field_size({}U, payload);\n{inner_indent}}}\n",
            slot.id
        ));
        if has_condition {
            out.push_str(&format!("{indent}}}\n"));
        }
        if slot.since_minor != 0 {
            out.push_str("    }\n");
        }
    }
    for field in &spec.legacy_u64 {
        out.push_str(&format!(
            "    total += rex_wire_field_size({}U, rex_uvarint_size((rex_u64){}ULL));\n",
            field.id, field.value
        ));
    }
    out.push_str("    return total;\n}\n\n");
    Ok(())
}

fn render_struct_write(out: &mut String, item: &StructDef, spec: &StructSchema) -> Result<()> {
    let name = &item.name;
    out.push_str(&format!(
        "rex_result rex_wire_{name}_write(rex_buf *out, const rex_wire_{name} *value, rex_u16 minor, rex_error *err)\n{{\n"
    ));
    if item.newtype || !item.fields.is_empty() || !spec.legacy_u64.is_empty() {
        out.push_str("    rex_result result;\n");
    }
    out.push_str("    (void)value;\n    (void)minor;\n    (void)out;\n    (void)err;\n");
    if item.newtype {
        let field = &item.fields[0];
        write_value(out, &field.ty, "value->value", "minor", "    ")?;
        out.push_str("    return REX_OK;\n}\n\n");
        return Ok(());
    }
    if item.fields.is_empty() && spec.legacy_u64.is_empty() {
        out.push_str("    return REX_OK;\n}\n\n");
        return Ok(());
    }
    for field in sorted_fields(item, spec) {
        let slot = &spec.fields[&field.name];
        let mut indent = "    ";
        if slot.since_minor != 0 {
            out.push_str(&format!("    if (minor >= {}U) {{\n", slot.since_minor));
            indent = "        ";
        }
        let field_expr = format!("value->{}", c_ident(&field.name));
        let condition = if field.optional {
            Some(format!("value->has_{}", c_ident(&field.name)))
        } else if slot.presence == Presence::Defaulted {
            default_condition(&field.ty, &field_expr)
        } else {
            None
        };
        let has_condition = condition.is_some();
        let inner_indent;
        if let Some(ref condition) = condition {
            out.push_str(&format!("{indent}if ({condition}) {{\n"));
            inner_indent = format!("{indent}    ");
        } else {
            inner_indent = indent.to_string();
        }
        out.push_str(&format!(
            "{inner_indent}{{\n{inner_indent}    rex_size payload = 0U;\n"
        ));
        size_value(
            out,
            &field.ty,
            &field_expr,
            "minor",
            "payload",
            &format!("{inner_indent}    "),
        )?;
        out.push_str(&format!(
            "{inner_indent}    result = rex_wire_field_header(out, {}U, payload, err);\n",
            slot.id
        ));
        out.push_str(&format!(
            "{inner_indent}    if (result != REX_OK) return result;\n"
        ));
        write_value(
            out,
            &field.ty,
            &field_expr,
            "minor",
            &format!("{inner_indent}    "),
        )?;
        out.push_str(&format!("{inner_indent}}}\n"));
        if has_condition {
            out.push_str(&format!("{indent}}}\n"));
        }
        if slot.since_minor != 0 {
            out.push_str("    }\n");
        }
    }
    for field in &spec.legacy_u64 {
        out.push_str("    {\n        rex_size payload = 0U;\n");
        out.push_str(&format!(
            "        payload += rex_uvarint_size((rex_u64){}ULL);\n",
            field.value
        ));
        out.push_str(&format!(
            "        result = rex_wire_field_header(out, {}U, payload, err);\n",
            field.id
        ));
        out.push_str("        if (result != REX_OK) return result;\n");
        out.push_str(&format!(
            "        result = rex_uvarint_write(out, (rex_u64){}ULL, err);\n",
            field.value
        ));
        out.push_str("        if (result != REX_OK) return result;\n    }\n");
    }
    out.push_str("    return REX_OK;\n}\n\n");
    Ok(())
}

fn render_enum_decode(out: &mut String, item: &EnumDef, spec: &EnumSchema) -> Result<()> {
    let name = &item.name;
    out.push_str(&format!(
        "rex_result rex_wire_{name}_decode(rex_view bytes, rex_wire_{name} *out, rex_arena *arena, rex_u16 minor, rex_error *err)\n{{\n"
    ));
    let has_payload = item
        .variants
        .iter()
        .any(|variant| variant.payload.is_some());
    if item.tagging.is_none() || has_payload {
        out.push_str("    rex_result result;\n");
    }
    if item.tagging.is_some() {
        out.push_str(
            "    rex_tlv_reader reader;\n    rex_tlv_field field;\n    rex_tlv_result next;\n",
        );
    } else {
        out.push_str("    rex_u64 raw;\n");
    }
    out.push_str("    (void)arena;\n    (void)minor;\n");
    if spec.since_minor != 0 {
        out.push_str(&format!(
            "    if (minor < {}U) {{\n        rex_error_set(err, REX_ERR_INVALID, \"enum is not available at this minor\");\n        return REX_ERR_INVALID;\n    }}\n",
            spec.since_minor
        ));
    }
    if item.tagging.is_some() {
        out.push_str("    rex_tlv_reader_init(&reader, bytes);\n");
        out.push_str("    next = rex_tlv_next(&reader, &field, err);\n");
        out.push_str("    if (next != REX_TLV_FIELD)\n        return REX_ERR_INVALID;\n");
        out.push_str("    switch (field.id) {\n");
        for variant in &item.variants {
            let slot = &spec.variants[&variant.rust];
            out.push_str(&format!("    case {}U: {{\n", slot.id));
            if slot.since_minor > spec.since_minor {
                out.push_str(&format!(
                    "        if (minor < {}U) {{\n            rex_error_set(err, REX_ERR_INVALID, \"enum variant is not available at this minor\");\n            return REX_ERR_INVALID;\n        }}\n",
                    slot.since_minor
                ));
            }
            if let Some(payload) = &variant.payload {
                out.push_str("        rex_view view;\n");
                out.push_str("        view.data = field.payload;\n");
                out.push_str("        view.len = field.len;\n");
                decode_value(
                    out,
                    payload,
                    "view",
                    &format!("out->value.as_{}", snake_case(&variant.rust)),
                    "minor",
                    "        ",
                )?;
            } else {
                out.push_str("        if (field.len != 0U) {\n            rex_error_set(err, REX_ERR_INVALID, \"invalid unit enum payload\");\n            return REX_ERR_INVALID;\n        }\n");
            }
            out.push_str(&format!("        out->kind = {}U;\n", slot.id));
            out.push_str("        break;\n    }\n");
        }
        out.push_str("    default:\n        rex_error_set(err, REX_ERR_INVALID, \"unknown enum variant\");\n        return REX_ERR_INVALID;\n    }\n");
        out.push_str("    next = rex_tlv_next(&reader, &field, err);\n");
        out.push_str("    if (next != REX_TLV_END) {\n        rex_error_set(err, REX_ERR_INVALID, \"trailing enum bytes\");\n        return REX_ERR_INVALID;\n    }\n");
        out.push_str("    return REX_OK;\n}\n\n");
        return Ok(());
    }
    out.push_str("    result = rex_uvarint_decode(bytes, &raw, err);\n");
    out.push_str("    if (result != REX_OK) return result;\n");
    out.push_str("    switch (raw) {\n");
    for variant in &item.variants {
        let slot = &spec.variants[&variant.rust];
        if slot.since_minor > spec.since_minor {
            out.push_str(&format!(
                "    case {}U:\n        if (minor < {}U) {{\n            rex_error_set(err, REX_ERR_INVALID, \"enum variant is not available at this minor\");\n            return REX_ERR_INVALID;\n        }}\n        *out = {}U;\n        return REX_OK;\n",
                slot.id, slot.since_minor, slot.id
            ));
        } else {
            out.push_str(&format!(
                "    case {}U:\n        *out = {}U;\n        return REX_OK;\n",
                slot.id, slot.id
            ));
        }
    }
    if open_condition(spec.openness) {
        out.push_str("    default:\n        *out = (rex_u32)raw;\n        return REX_OK;\n");
    } else {
        out.push_str("    default:\n        rex_error_set(err, REX_ERR_INVALID, \"unknown enum value\");\n        return REX_ERR_INVALID;\n");
    }
    out.push_str("    }\n}\n\n");
    Ok(())
}

fn render_enum_size(out: &mut String, item: &EnumDef, spec: &EnumSchema) -> Result<()> {
    let name = &item.name;
    out.push_str(&format!(
        "rex_size rex_wire_{name}_size(const rex_wire_{name} *value, rex_u16 minor)\n{{\n"
    ));
    out.push_str("    (void)minor;\n");
    if spec.since_minor != 0 {
        out.push_str(&format!(
            "    if (minor < {}U) return 0U;\n",
            spec.since_minor
        ));
    }
    if item.tagging.is_some() {
        out.push_str("    switch (value->kind) {\n");
        for variant in &item.variants {
            let slot = &spec.variants[&variant.rust];
            out.push_str(&format!("    case {}U:\n", slot.id));
            if let Some(payload) = &variant.payload {
                let expr = format!("value->value.as_{}", snake_case(&variant.rust));
                out.push_str(&format!(
                    "        return rex_wire_field_size({}U, {});\n",
                    slot.id,
                    size_expr(payload, &expr, "minor")?
                ));
            } else {
                out.push_str(&format!("        return rex_uvarint_size({}U);\n", slot.id));
            }
        }
        out.push_str("    default:\n        return 0U;\n    }\n}\n\n");
        return Ok(());
    }
    out.push_str("    (void)minor;\n");
    out.push_str("    return rex_uvarint_size((rex_u64)(*value));\n}\n\n");
    Ok(())
}

fn render_enum_write(out: &mut String, item: &EnumDef, spec: &EnumSchema) -> Result<()> {
    let name = &item.name;
    out.push_str(&format!(
        "rex_result rex_wire_{name}_write(rex_buf *out, const rex_wire_{name} *value, rex_u16 minor, rex_error *err)\n{{\n"
    ));
    if item.tagging.is_some() {
        out.push_str("    rex_result result;\n");
    }
    out.push_str("    (void)minor;\n");
    if spec.since_minor != 0 {
        out.push_str(&format!(
            "    if (minor < {}U) {{\n        rex_error_set(err, REX_ERR_INVALID, \"enum is not available at this minor\");\n        return REX_ERR_INVALID;\n    }}\n",
            spec.since_minor
        ));
    }
    if item.tagging.is_some() {
        out.push_str("    switch (value->kind) {\n");
        for variant in &item.variants {
            let slot = &spec.variants[&variant.rust];
            out.push_str(&format!("    case {}U: {{\n", slot.id));
            if let Some(payload) = &variant.payload {
                let expr = format!("value->value.as_{}", snake_case(&variant.rust));
                out.push_str("        rex_size payload = 0U;\n");
                size_value(out, payload, &expr, "minor", "payload", "        ")?;
                out.push_str(&format!(
                    "        result = rex_wire_field_header(out, {}U, payload, err);\n",
                    slot.id
                ));
                out.push_str("        if (result != REX_OK) return result;\n");
                write_value(out, payload, &expr, "minor", "        ")?;
            } else {
                out.push_str(&format!(
                    "        result = rex_uvarint_write(out, (rex_u64){}U, err);\n",
                    slot.id
                ));
                out.push_str("        if (result != REX_OK) return result;\n");
            }
            out.push_str("        return REX_OK;\n    }\n");
        }
        out.push_str("    default:\n        rex_error_set(err, REX_ERR_INVALID, \"invalid enum kind\");\n        return REX_ERR_INVALID;\n    }\n}\n\n");
        return Ok(());
    }
    out.push_str("    return rex_uvarint_write(out, (rex_u64)(*value), err);\n}\n\n");
    Ok(())
}

fn render_types_c(
    items: &[OrderedItem<'_>],
    schema: &Schema,
    blocked: &BTreeSet<String>,
) -> Result<String> {
    let mut out = String::new();
    out.push_str("/* @generated by `cargo xtask gen` from the wire_contract module. */\n");
    out.push_str("#include \"rex/generated/wire_types.h\"\n\n");
    out.push_str("#include <string.h>\n\n");
    for item in items {
        let name = item_name(item);
        if blocked.contains(name) {
            continue;
        }
        match item {
            OrderedItem::Struct(item) => {
                render_struct_decode(&mut out, item, &schema.structs[name])?;
                render_struct_size(&mut out, item, &schema.structs[name])?;
                render_struct_write(&mut out, item, &schema.structs[name])?;
            }
            OrderedItem::Enum(item) => {
                render_enum_decode(&mut out, item, &schema.enums[name])?;
                render_enum_size(&mut out, item, &schema.enums[name])?;
                render_enum_write(&mut out, item, &schema.enums[name])?;
            }
        }
    }
    Ok(out)
}

fn render_test_cases_h(
    items: &[OrderedItem<'_>],
    schema: &Schema,
    blocked: &BTreeSet<String>,
) -> Result<String> {
    let mut records = Vec::new();
    let mut required_count = 0usize;

    for item in items {
        let name = item_name(item);
        if blocked.contains(name) {
            continue;
        }
        let (is_record, ignores_unknown) = match item {
            OrderedItem::Struct(item) => (!item.newtype, true),
            OrderedItem::Enum(item) => (item.tagging.is_some(), false),
        };
        if !is_record {
            continue;
        }
        let (field_ids, required) = match item {
            OrderedItem::Struct(item) => {
                let fields = sorted_fields(item, &schema.structs[name]);
                let field_ids = fields
                    .iter()
                    .map(|field| format!("REX_ID_{}_{}", shouty(name), shouty(&field.name)))
                    .collect::<Vec<_>>();
                let required = fields
                    .into_iter()
                    .filter(|field| {
                        schema.structs[name].fields[&field.name].presence == Presence::Required
                    })
                    .map(|field| format!("REX_ID_{}_{}", shouty(name), shouty(&field.name)))
                    .collect::<Vec<_>>();
                (field_ids, required)
            }
            OrderedItem::Enum(_) => {
                let mut variants = schema.enums[name].variants.iter().collect::<Vec<_>>();
                variants.sort_by_key(|(_, variant)| variant.id);
                (
                    variants
                        .iter()
                        .map(|(rust, _)| format!("REX_WIRE_{}_KIND_{}", shouty(name), shouty(rust)))
                        .collect(),
                    Vec::new(),
                )
            }
        };
        required_count += required.len();
        records.push((name, field_ids, required, ignores_unknown));
    }

    let mut out = String::new();
    out.push_str("/* @generated by `cargo xtask gen` from wire_contract and id_tlv.toml. */\n");
    out.push_str(
        "#ifndef REX_GENERATED_WIRE_TEST_CASES_H\n#define REX_GENERATED_WIRE_TEST_CASES_H\n\n",
    );
    out.push_str("#include \"rex/generated/wire_types.h\"\n\n");
    for (name, field_ids, required, _) in &records {
        if !field_ids.is_empty() {
            let ids = field_ids.join(", ");
            out.push_str(&format!(
                "static const rex_u32 kFields{name}[] = {{{ids}}};\n"
            ));
        }
        if required.is_empty() {
            continue;
        }
        let ids = required.join(", ");
        out.push_str(&format!(
            "static const rex_u32 kRequired{name}[] = {{{ids}}};\n"
        ));
    }
    out.push('\n');
    out.push_str("#define REX_GENERATED_WIRE_TEST_CASES(X) \\\n");
    for (index, (name, field_ids, required, ignores_unknown)) in records.iter().enumerate() {
        let field_id_list = if field_ids.is_empty() {
            "NULL".to_string()
        } else {
            format!("kFields{name}")
        };
        let field_id_count = if field_ids.is_empty() {
            "0U".to_string()
        } else {
            format!("sizeof(kFields{name}) / sizeof(kFields{name}[0])")
        };
        let required_ids = if required.is_empty() {
            "NULL".to_string()
        } else {
            format!("kRequired{name}")
        };
        let required_len = if required.is_empty() {
            "0U".to_string()
        } else {
            format!("sizeof(kRequired{name}) / sizeof(kRequired{name}[0])")
        };
        let continuation = if index + 1 < records.len() {
            " \\\n"
        } else {
            "\n"
        };
        let ignores_unknown = if *ignores_unknown {
            "REX_TRUE"
        } else {
            "REX_FALSE"
        };
        out.push_str(&format!(
            "    X({name}, {field_id_list}, {field_id_count}, {required_ids}, {required_len}, {ignores_unknown}){continuation}"
        ));
    }
    out.push_str(&format!(
        "\n#define REX_GENERATED_TLV_RECORD_COUNT {}U\n",
        records.len()
    ));
    out.push_str(&format!(
        "#define REX_GENERATED_REQUIRED_FIELD_COUNT {required_count}U\n\n"
    ));

    let mut codec_cases = Vec::new();
    for item in items {
        let name = item_name(item);
        if blocked.contains(name) {
            continue;
        }
        match item {
            OrderedItem::Struct(item) => {
                let mut setup = Vec::new();
                let mut seen = BTreeSet::new();
                let first_minor = if item.newtype {
                    schema.introduction_minor(name).unwrap_or(0)
                } else {
                    initialize_struct_fields(item, "value", items, schema, &mut seen, &mut setup)?
                        .max(schema.introduction_minor(name).unwrap_or(0))
                };
                codec_cases.push((name.to_string(), setup, first_minor));
            }
            OrderedItem::Enum(item) if item.tagging.is_some() => {
                let mut variants = item.variants.iter().collect::<Vec<_>>();
                variants.sort_by_key(|variant| schema.enums[name].variants[&variant.rust].id);
                for variant in variants {
                    let mut setup = vec![format!(
                        "value.kind = REX_WIRE_{}_KIND_{};",
                        shouty(name),
                        shouty(&variant.rust)
                    )];
                    let mut seen = BTreeSet::new();
                    let nested_minor = if let Some(payload) = &variant.payload {
                        initialize_type(
                            payload,
                            &format!("value.value.as_{}", snake_case(&variant.rust)),
                            items,
                            schema,
                            &mut seen,
                            &mut setup,
                        )?
                    } else {
                        0
                    };
                    let first_minor = schema.enums[name].since_minor.max(
                        schema.enums[name].variants[&variant.rust]
                            .since_minor
                            .max(nested_minor),
                    );
                    codec_cases.push((name.to_string(), setup, first_minor));
                }
            }
            OrderedItem::Enum(item) => {
                let variant = item
                    .variants
                    .iter()
                    .min_by_key(|variant| schema.enums[name].variants[&variant.rust].id)
                    .ok_or_else(|| anyhow::anyhow!("{} has no codec test variant", item.name))?;
                let first_minor = schema.enums[name]
                    .since_minor
                    .max(schema.enums[name].variants[&variant.rust].since_minor);
                codec_cases.push((
                    name.to_string(),
                    vec![format!(
                        "value = REX_WIRE_{}_{};",
                        shouty(name),
                        shouty(&variant.rust)
                    )],
                    first_minor,
                ));
            }
        }
    }
    out.push_str(&format!(
        "#define REX_GENERATED_WIRE_CODEC_TEST_CASE_COUNT {}U\n",
        codec_cases.len()
    ));
    out.push_str("#define REX_GENERATED_WIRE_CODEC_TEST_CASES(X) \\\n");
    for (index, (name, setup, first_minor)) in codec_cases.iter().enumerate() {
        let setup = if setup.is_empty() {
            "(void)0".to_string()
        } else {
            setup.join(" ")
        };
        let continuation = if index + 1 < codec_cases.len() {
            " \\\n"
        } else {
            "\n"
        };
        out.push_str(&format!(
            "    X({name}, {setup}, {first_minor}U){continuation}"
        ));
    }
    out.push_str("\n#endif\n");
    Ok(out)
}

fn initialize_struct_fields(
    item: &StructDef,
    path: &str,
    items: &[OrderedItem<'_>],
    schema: &Schema,
    seen: &mut BTreeSet<String>,
    setup: &mut Vec<String>,
) -> Result<u16> {
    let mut first_minor = schema.introduction_minor(&item.name).unwrap_or(0);
    if !seen.insert(item.name.clone()) {
        return Ok(first_minor);
    }
    for field in &item.fields {
        if field.optional {
            continue;
        }
        first_minor = first_minor.max(initialize_type(
            &field.ty,
            &format!("{path}.{}", c_ident(&field.name)),
            items,
            schema,
            seen,
            setup,
        )?);
    }
    seen.remove(&item.name);
    Ok(first_minor)
}

fn initialize_type(
    ty: &TypeRef,
    path: &str,
    items: &[OrderedItem<'_>],
    schema: &Schema,
    seen: &mut BTreeSet<String>,
    setup: &mut Vec<String>,
) -> Result<u16> {
    let TypeRef::Named(name) = ty else {
        return Ok(0);
    };
    match items.iter().find(|item| item_name(item) == name) {
        Some(OrderedItem::Struct(item)) if !item.newtype => {
            initialize_struct_fields(item, path, items, schema, seen, setup)
        }
        Some(OrderedItem::Enum(item)) if item.tagging.is_some() => {
            let variant = item
                .variants
                .iter()
                .min_by_key(|variant| {
                    (
                        schema.enums[name].variants[&variant.rust].since_minor,
                        schema.enums[name].variants[&variant.rust].id,
                    )
                })
                .ok_or_else(|| anyhow::anyhow!("{} has no codec test variant", item.name))?;
            let variant_schema = &schema.enums[name].variants[&variant.rust];
            setup.push(format!(
                "{path}.kind = REX_WIRE_{}_KIND_{};",
                shouty(name),
                shouty(&variant.rust)
            ));
            let nested_minor = if let Some(payload) = &variant.payload {
                initialize_type(
                    payload,
                    &format!("{path}.value.as_{}", snake_case(&variant.rust)),
                    items,
                    schema,
                    seen,
                    setup,
                )?
            } else {
                0
            };
            Ok(schema.enums[name]
                .since_minor
                .max(variant_schema.since_minor)
                .max(nested_minor))
        }
        Some(OrderedItem::Enum(item)) => {
            let variant = item
                .variants
                .iter()
                .min_by_key(|variant| schema.enums[name].variants[&variant.rust].id)
                .ok_or_else(|| anyhow::anyhow!("{} has no codec test variant", item.name))?;
            setup.push(format!(
                "{path} = REX_WIRE_{}_{};",
                shouty(name),
                shouty(&variant.rust)
            ));
            Ok(schema.enums[name]
                .since_minor
                .max(schema.enums[name].variants[&variant.rust].since_minor))
        }
        _ => Ok(0),
    }
}

pub(super) fn generate(
    root: &Path,
    contract: &Contract,
    model: &Model,
    schema: &Schema,
    check: bool,
) -> Result<bool> {
    let items = order(model)?;
    let blocked = blocked_names(&items);
    let contract_h = crate::format_c(root, CONTRACT_H, &render_contract(contract))?;
    let contract_c = crate::format_c(root, CONTRACT_C, &render_contract_c(contract))?;
    let messages_h = crate::format_c(root, MESSAGES_H, &render_messages_h(contract))?;
    let messages_c = crate::format_c(root, MESSAGES_C, &render_messages_c(contract))?;
    let types_h = crate::format_c(root, TYPES_H, &render_types_h(&items, schema, &blocked)?)?;
    let types_c = crate::format_c(root, TYPES_C, &render_types_c(&items, schema, &blocked)?)?;
    let test_cases_h = crate::format_c(
        root,
        TEST_CASES_H,
        &render_test_cases_h(&items, schema, &blocked)?,
    )?;
    let mut ok = true;
    ok &= crate::emit(root, CONTRACT_H, &contract_h, check)?;
    ok &= crate::emit(root, CONTRACT_C, &contract_c, check)?;
    ok &= crate::emit(root, MESSAGES_H, &messages_h, check)?;
    ok &= crate::emit(root, MESSAGES_C, &messages_c, check)?;
    ok &= crate::emit(root, TYPES_H, &types_h, check)?;
    ok &= crate::emit(root, TYPES_C, &types_c, check)?;
    ok &= crate::emit(root, TEST_CASES_H, &test_cases_h, check)?;
    Ok(ok)
}

#[cfg(test)]
mod tests {
    use super::{
        Contract, blocked_names, item_name, render_contract, render_enum_values, render_messages_h,
        render_test_cases_h,
    };
    use crate::wire::{OrderedItem, TypeRef};
    use std::collections::BTreeSet;
    use std::fs;
    use std::path::Path;

    #[test]
    fn c89_enum_lists_have_no_trailing_commas() {
        let root = Path::new(env!("CARGO_MANIFEST_DIR"))
            .parent()
            .expect("xtask workspace root");
        let contract_text =
            fs::read_to_string(root.join("contract/contract.toml")).expect("read contract");
        let contract: Contract = toml::from_str(&contract_text).expect("parse contract");
        let headers = [render_contract(&contract), render_messages_h(&contract)];

        for header in headers {
            assert!(
                !header.contains(",\n}"),
                "generated C enum has a trailing comma:\n{header}"
            );
        }
    }

    #[test]
    fn enum_renderer_handles_empty_and_single_item_lists() {
        let mut empty = String::new();
        render_enum_values(&mut empty, Vec::<String>::new().into_iter());
        assert!(empty.is_empty());

        let mut single = String::new();
        render_enum_values(&mut single, vec!["ONLY = 0".to_string()].into_iter());
        assert_eq!(single, "    ONLY = 0\n");
    }

    #[test]
    fn generated_c_test_inventory_tracks_wire_schema() {
        let root = Path::new(env!("CARGO_MANIFEST_DIR"))
            .parent()
            .expect("xtask workspace root");
        let model = crate::wire::collect(root).expect("collect wire model");
        crate::wire::validate(&model).expect("validate wire model");
        let schema = crate::wire::tlv::load(root, &model).expect("load ID-TLV schema");
        let items = crate::wire::order(&model).expect("order wire types");
        let generated = render_test_cases_h(&items, &schema, &blocked_names(&items))
            .expect("render C wire test inventory");
        let blocked = blocked_names(&items);
        let expected_record_count = items
            .iter()
            .filter(|item| {
                let name = item_name(item);
                !blocked.contains(name)
                    && match item {
                        OrderedItem::Struct(item) => !item.newtype,
                        OrderedItem::Enum(item) => item.tagging.is_some(),
                    }
            })
            .count();
        let required_count = model
            .structs
            .iter()
            .filter(|item| !item.newtype)
            .flat_map(|item| {
                item.fields.iter().filter(|field| {
                    schema.structs[&item.name].fields[&field.name].presence
                        == super::super::Presence::Required
                })
            })
            .count();
        let codec_case_count = items
            .iter()
            .filter(|item| !blocked.contains(item_name(item)))
            .map(|item| match item {
                OrderedItem::Struct(_) => 1,
                OrderedItem::Enum(item) if item.tagging.is_some() => item.variants.len(),
                OrderedItem::Enum(_) => 1,
            })
            .sum::<usize>();

        assert!(generated.contains(&format!(
            "#define REX_GENERATED_TLV_RECORD_COUNT {expected_record_count}U"
        )));
        assert!(generated.contains(&format!(
            "#define REX_GENERATED_REQUIRED_FIELD_COUNT {required_count}U"
        )));
        assert!(generated.contains(&format!(
            "#define REX_GENERATED_WIRE_CODEC_TEST_CASE_COUNT {codec_case_count}U"
        )));
        for item in &model.structs {
            if item.newtype || blocked.contains(item.name.as_str()) {
                continue;
            }
            for field in &item.fields {
                let slot = &schema.structs[&item.name].fields[&field.name];
                assert!(generated.contains(&format!(
                    "REX_ID_{}_{}",
                    super::shouty(&item.name),
                    super::shouty(&field.name)
                )));
                if slot.presence == super::super::Presence::Required {
                    assert!(generated.contains(&format!("kRequired{}[]", item.name)));
                }
            }
        }
        assert!(generated.contains("X(ProcessExit,"));
        assert!(generated.contains("X(Activate,"));
        assert!(generated.contains("REX_FALSE)"));
    }

    fn visit_wire_type(
        ty: &TypeRef,
        items: &[OrderedItem<'_>],
        blocked: &BTreeSet<String>,
        reachable: &mut BTreeSet<String>,
    ) {
        match ty {
            TypeRef::Named(name) => visit_wire_name(name, items, blocked, reachable),
            TypeRef::Vec(inner) => visit_wire_type(inner, items, blocked, reachable),
            _ => {}
        }
    }

    fn visit_wire_name(
        name: &str,
        items: &[OrderedItem<'_>],
        blocked: &BTreeSet<String>,
        reachable: &mut BTreeSet<String>,
    ) {
        if blocked.contains(name) || !reachable.insert(name.to_string()) {
            return;
        }
        let Some(item) = items.iter().find(|item| item_name(item) == name) else {
            return;
        };
        match item {
            OrderedItem::Struct(item) => {
                for field in &item.fields {
                    visit_wire_type(&field.ty, items, blocked, reachable);
                }
            }
            OrderedItem::Enum(item) => {
                for variant in &item.variants {
                    if let Some(payload) = &variant.payload {
                        visit_wire_type(payload, items, blocked, reachable);
                    }
                }
            }
        }
    }

    #[test]
    fn generated_c_wire_types_are_all_reachable() {
        let root = Path::new(env!("CARGO_MANIFEST_DIR"))
            .parent()
            .expect("xtask workspace root");
        let model = crate::wire::collect(root).expect("collect wire model");
        let items = crate::wire::order(&model).expect("order wire types");
        let blocked = blocked_names(&items);
        let contract_text =
            fs::read_to_string(root.join("contract/contract.toml")).expect("read contract");
        let contract: Contract = toml::from_str(&contract_text).expect("parse contract");
        let mut reachable = BTreeSet::new();

        for message in &contract.message {
            if let Some(payload) = &message.payload {
                if let Some((_, name)) = payload.split_once("::") {
                    visit_wire_name(name, &items, &blocked, &mut reachable);
                }
            }
        }
        // Reverse registration records are bootstrap handshake payloads, not entries in the
        // regular message table.
        visit_wire_name("ReverseRegistration", &items, &blocked, &mut reachable);
        visit_wire_name("ReverseRegistrationAck", &items, &blocked, &mut reachable);

        let generated: BTreeSet<String> = items
            .iter()
            .map(item_name)
            .filter(|name| !blocked.contains(*name))
            .map(str::to_string)
            .collect();
        assert_eq!(reachable, generated, "orphaned or missing C89 wire codecs");
    }
}
