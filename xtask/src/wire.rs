use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::path::{Path, PathBuf};

use anyhow::{Context, Result, bail};
use syn::{
    Attribute, Expr, Fields, GenericArgument, Item, Lit, Meta, PathArguments, Type, Visibility,
};

mod messages;
mod tlv;

const SOURCE_DIR: &str = "crates/remote-exec-proto/src/wire_contract";
const ADDITIONAL_SOURCE_FILES: &[&str] = &[
    "crates/remote-exec-proto/src/reverse.rs",
    "crates/remote-exec-proto/src/rpc/target.rs",
    "crates/remote-exec-proto/src/rpc/file.rs",
    "crates/remote-exec-proto/src/rpc/image.rs",
    "crates/remote-exec-proto/src/rpc/patch.rs",
];
const TYPES_OUT: &str = "crates/remote-exec-daemon-cpp/include/generated/wire_types.h";
const CODECS_H_OUT: &str = "crates/remote-exec-daemon-cpp/include/generated/wire_codecs.h";
const CODECS_CPP_OUT: &str = "crates/remote-exec-daemon-cpp/src/generated/wire_codecs.cpp";

#[derive(Debug, Default)]
struct Model {
    structs: Vec<StructDef>,
    enums: Vec<EnumDef>,
    rust_modules: BTreeMap<String, &'static str>,
}

#[derive(Debug, Clone)]
struct StructDef {
    name: String,
    docs: Vec<String>,
    fields: Vec<FieldDef>,
    newtype: bool,
}

#[derive(Debug, Clone)]
struct FieldDef {
    name: String,
    wire: String,
    ty: TypeRef,
    optional: bool,
    flatten: bool,
    empty_default: bool,
    zero_default: bool,
    docs: Vec<String>,
}

#[derive(Debug, Clone)]
struct EnumDef {
    name: String,
    docs: Vec<String>,
    variants: Vec<VariantDef>,
    tagging: Option<(String, String)>,
}

#[derive(Debug, Clone)]
struct VariantDef {
    rust: String,
    wire: String,
    docs: Vec<String>,
    payload: Option<TypeRef>,
}

// Generated C++ enums store local ordinals. Protocol IDs are encoded separately
// by their explicit codec mappings, so choose the narrowest safe local type.
pub(super) fn cpp_enum_underlying_type(variant_count: usize) -> &'static str {
    let max_discriminant = variant_count.saturating_sub(1);
    if max_discriminant <= u8::MAX as usize {
        "std::uint8_t"
    } else if max_discriminant <= u16::MAX as usize {
        "std::uint16_t"
    } else if max_discriminant <= u32::MAX as usize {
        "std::uint32_t"
    } else {
        "std::uint64_t"
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
enum TypeRef {
    String,
    Bool,
    U8,
    U16,
    U32,
    U64,
    I32,
    I64,
    F64,
    Json,
    Blob,
    Extensions,
    Bytes(usize),
    Vec(Box<TypeRef>),
    Named(String),
}

pub fn generate(root: &Path, contract: &crate::Contract, check: bool) -> Result<bool> {
    let model = collect(root)?;
    validate(&model)?;
    let tlv_schema = tlv::load(root, &model)?;
    messages::validate(contract, &model, &tlv_schema)?;
    let ordered = order(&model)?;

    let types = render_types(&ordered);
    let codecs_h = render_codecs_h(&ordered);
    let codecs_cpp = render_codecs_cpp(&ordered);

    let types = crate::format_with(
        root,
        "wire_types.h",
        "clang-format",
        &["-i", "-style=file"],
        &types,
    )?;
    let codecs_h = crate::format_with(
        root,
        "wire_codecs.h",
        "clang-format",
        &["-i", "-style=file"],
        &codecs_h,
    )?;
    let codecs_cpp = crate::format_with(
        root,
        "wire_codecs.cpp",
        "clang-format",
        &["-i", "-style=file"],
        &codecs_cpp,
    )?;

    let mut ok = true;
    ok &= crate::emit(root, TYPES_OUT, &types, check)?;
    ok &= crate::emit(root, CODECS_H_OUT, &codecs_h, check)?;
    ok &= crate::emit(root, CODECS_CPP_OUT, &codecs_cpp, check)?;
    ok &= tlv::generate(root, &model, &tlv_schema, check)?;
    ok &= tlv::generate_minor_fixture(root, check)?;
    ok &= messages::generate(root, contract, &tlv_schema, check)?;
    Ok(ok)
}

fn collect(root: &Path) -> Result<Model> {
    let dir = root.join(SOURCE_DIR);
    let mut files = Vec::new();
    collect_rs(&dir, &mut files)?;
    for rel in ADDITIONAL_SOURCE_FILES {
        files.push(root.join(rel));
    }
    files.sort();

    let mut model = Model::default();
    for file in files {
        let source =
            fs::read_to_string(&file).with_context(|| format!("read {}", file.display()))?;
        let module = if file.starts_with(&dir) {
            "wire_contract"
        } else if file.ends_with("reverse.rs") {
            "reverse"
        } else {
            "rpc"
        };
        collect_source(&mut model, &source, module)
            .with_context(|| format!("parse {}", file.display()))?;
    }
    if model.structs.is_empty() && model.enums.is_empty() {
        bail!("no wire types found in {}", dir.display());
    }
    Ok(model)
}

fn collect_source(model: &mut Model, source: &str, module: &'static str) -> Result<()> {
    for item in syn::parse_file(source)?.items {
        match item {
            Item::Struct(item) if is_public(&item.vis) => {
                model.rust_modules.insert(item.ident.to_string(), module);
                model.structs.push(parse_struct(&item)?);
            }
            Item::Enum(item) if is_public(&item.vis) => {
                model.rust_modules.insert(item.ident.to_string(), module);
                model.enums.push(parse_enum(&item)?);
            }
            _ => {}
        }
    }
    Ok(())
}

fn collect_rs(dir: &Path, files: &mut Vec<PathBuf>) -> Result<()> {
    for entry in fs::read_dir(dir).with_context(|| format!("read {}", dir.display()))? {
        let entry = entry?;
        let path = entry.path();
        if path.is_dir() {
            collect_rs(&path, files)?;
        } else if path.extension().is_some_and(|ext| ext == "rs") {
            files.push(path);
        }
    }
    Ok(())
}

fn parse_struct(item: &syn::ItemStruct) -> Result<StructDef> {
    let name = item.ident.to_string();
    let type_docs = docs(&item.attrs);
    let attrs = serde_attrs(&item.attrs)?;
    if attrs.contains_key("tag") || attrs.contains_key("untagged") {
        bail!("{name}: tagged/untagged structs are not supported");
    }
    if attrs.contains_key("rename") {
        bail!("{name}: struct-level serde(rename) is not supported");
    }
    let rename_all = attrs.get("rename_all").cloned().flatten();

    match &item.fields {
        Fields::Named(named) => {
            if attrs.contains_key("transparent") {
                bail!("{name}: transparent requires a newtype struct");
            }
            let mut fields = Vec::new();
            let mut wire_names = BTreeSet::new();
            for field in &named.named {
                let field_name = field
                    .ident
                    .as_ref()
                    .context("named field without ident")?
                    .to_string();
                let field_attrs = serde_attrs(&field.attrs)?;
                let flatten = field_attrs.contains_key("flatten");
                reject_field_attrs(&name, &field_name, &field_attrs, flatten)?;
                let wire = field_attrs
                    .get("rename")
                    .cloned()
                    .flatten()
                    .unwrap_or_else(|| {
                        rename_all
                            .as_deref()
                            .map(|rule| apply_rename(&field_name, rule))
                            .unwrap_or_else(|| field_name.clone())
                    });
                if !wire_names.insert(wire.clone()) {
                    bail!("{name}: duplicate field name `{wire}`");
                }
                let (optional, ty) = match split_option(&field.ty) {
                    Some(inner) => (true, parse_type(inner)?),
                    None => (false, parse_type(&field.ty)?),
                };
                if flatten && (optional || !matches!(ty, TypeRef::Named(_))) {
                    bail!("{name}.{field_name}: flatten requires a named struct field");
                }
                let skip = field_attrs
                    .get("skip_serializing_if")
                    .and_then(|value| value.as_deref());
                let has_default = field_attrs.contains_key("default");
                let empty_default = has_default && !optional && matches!(ty, TypeRef::Vec(_));
                let zero_default = has_default && !optional && !empty_default;
                match (optional, skip) {
                    (true, Some("Option::is_none")) => {}
                    (true, _) => bail!(
                        "{name}.{field_name}: optional fields need #[serde(skip_serializing_if = \"Option::is_none\")]"
                    ),
                    (false, Some("Vec::is_empty")) if empty_default => {}
                    (false, Some(_)) => bail!(
                        "{name}.{field_name}: skip_serializing_if is only supported on Option fields or defaulted Vec fields"
                    ),
                    (false, None) => {}
                }
                if zero_default
                    && !matches!(
                        ty,
                        TypeRef::String
                            | TypeRef::Bool
                            | TypeRef::U8
                            | TypeRef::U16
                            | TypeRef::U32
                            | TypeRef::U64
                            | TypeRef::I32
                            | TypeRef::I64
                            | TypeRef::F64
                            | TypeRef::Json
                            | TypeRef::Extensions
                    )
                {
                    bail!(
                        "{name}.{field_name}: serde(default) is only supported on Option, Vec, and scalar fields"
                    );
                }
                if contains_option(&ty) {
                    bail!("{name}.{field_name}: nested Option is not supported");
                }
                fields.push(FieldDef {
                    name: field_name,
                    wire,
                    ty,
                    optional,
                    flatten,
                    empty_default,
                    zero_default,
                    docs: docs(&field.attrs),
                });
            }
            Ok(StructDef {
                name,
                docs: type_docs,
                fields,
                newtype: false,
            })
        }
        Fields::Unnamed(unnamed) => {
            if unnamed.unnamed.len() != 1 {
                bail!("{name}: only single-field newtypes are supported");
            }
            let field = unnamed.unnamed.first().context("missing newtype field")?;
            let ty = parse_type(&field.ty)?;
            if contains_option(&ty) {
                bail!("{name}: optional newtype is not supported");
            }
            Ok(StructDef {
                name,
                docs: type_docs,
                fields: vec![FieldDef {
                    name: "value".to_string(),
                    wire: "value".to_string(),
                    ty,
                    optional: false,
                    flatten: false,
                    empty_default: false,
                    zero_default: false,
                    docs: Vec::new(),
                }],
                newtype: true,
            })
        }
        Fields::Unit => bail!("{name}: unit structs are not supported; use an empty named struct"),
    }
}

fn parse_enum(item: &syn::ItemEnum) -> Result<EnumDef> {
    let name = item.ident.to_string();
    let type_docs = docs(&item.attrs);
    let attrs = serde_attrs(&item.attrs)?;
    let tagging = match (attrs.get("tag"), attrs.get("content")) {
        (Some(Some(tag)), Some(Some(content))) => Some((tag.clone(), content.clone())),
        (None, None) => None,
        _ => bail!("{name}: data enums require adjacent tag and content"),
    };
    if attrs.contains_key("untagged") || attrs.contains_key("transparent") {
        bail!("{name}: untagged/transparent enums are not supported");
    }
    let rename_all = attrs.get("rename_all").cloned().flatten();
    let mut variants = Vec::new();
    let mut wire_names = BTreeSet::new();
    for variant in &item.variants {
        let payload = match (&variant.fields, &tagging) {
            (Fields::Unit, None) => None,
            (Fields::Unnamed(fields), Some(_)) if fields.unnamed.len() == 1 => {
                let payload = parse_type(&fields.unnamed[0].ty)?;
                if matches!(payload, TypeRef::Vec(_)) {
                    bail!("{name}: wrap vector enum payloads in a named struct");
                }
                Some(payload)
            }
            _ => bail!("{name}: use unit variants or adjacent tagged single-field variants"),
        };
        let rust = variant.ident.to_string();
        let variant_attrs = serde_attrs(&variant.attrs)?;
        let wire = variant_attrs
            .get("rename")
            .cloned()
            .flatten()
            .unwrap_or_else(|| {
                rename_all
                    .as_deref()
                    .map(|rule| apply_rename(&rust, rule))
                    .unwrap_or_else(|| rust.clone())
            });
        if !wire_names.insert(wire.clone()) {
            bail!("{name}: duplicate variant wire value `{wire}`");
        }
        variants.push(VariantDef {
            rust,
            wire,
            docs: docs(&variant.attrs),
            payload,
        });
    }
    Ok(EnumDef {
        name,
        docs: type_docs,
        variants,
        tagging,
    })
}

fn validate(model: &Model) -> Result<()> {
    let mut names = BTreeSet::new();
    for item in &model.structs {
        if !names.insert(item.name.clone()) {
            bail!("duplicate type `{}`", item.name);
        }
        if item.newtype && item.fields.len() != 1 {
            bail!("{}: newtype must have one field", item.name);
        }
    }
    for item in &model.enums {
        if !names.insert(item.name.clone()) {
            bail!("duplicate type `{}`", item.name);
        }
        if item.variants.is_empty() {
            bail!("{}: enum has no variants", item.name);
        }
    }
    let struct_names: BTreeSet<&str> = model
        .structs
        .iter()
        .map(|item| item.name.as_str())
        .collect();
    for item in &model.enums {
        for variant in &item.variants {
            if let Some(payload) = &variant.payload {
                validate_type(payload, &names)?;
            }
        }
    }
    for item in &model.structs {
        for field in &item.fields {
            validate_type(&field.ty, &names)?;
            if field.flatten {
                if let TypeRef::Named(name) = &field.ty {
                    if !struct_names.contains(name.as_str()) {
                        bail!(
                            "{}.{}: flatten requires a struct type",
                            item.name,
                            field.name
                        );
                    }
                }
            }
        }
    }
    Ok(())
}

fn validate_type(ty: &TypeRef, names: &BTreeSet<String>) -> Result<()> {
    match ty {
        TypeRef::Named(name) => {
            if !names.contains(name) {
                bail!("unknown wire type `{name}`");
            }
        }
        TypeRef::Vec(inner) => {
            if matches!(inner.as_ref(), TypeRef::Vec(_)) {
                bail!("nested Vec is not supported");
            }
            validate_type(inner, names)?;
        }
        TypeRef::Bytes(size) => {
            if *size == 0 {
                bail!("zero-length byte arrays are not supported");
            }
        }
        _ => {}
    }
    Ok(())
}

fn order(model: &Model) -> Result<Vec<OrderedItem<'_>>> {
    let mut types = BTreeMap::new();
    for item in &model.enums {
        types.insert(item.name.as_str(), OrderedItem::Enum(item));
    }
    for item in &model.structs {
        types.insert(item.name.as_str(), OrderedItem::Struct(item));
    }
    let mut state = BTreeMap::new();
    let mut ordered = Vec::new();
    for name in types.keys() {
        visit_type(name, &types, &mut state, &mut ordered)?;
    }
    Ok(ordered)
}

fn type_dependencies<'a>(ty: &'a TypeRef, dependencies: &mut Vec<&'a str>) {
    match ty {
        TypeRef::Named(name) => dependencies.push(name),
        TypeRef::Vec(inner) => type_dependencies(inner, dependencies),
        _ => {}
    }
}

fn visit_type<'a>(
    name: &'a str,
    types: &BTreeMap<&'a str, OrderedItem<'a>>,
    state: &mut BTreeMap<&'a str, u8>,
    ordered: &mut Vec<OrderedItem<'a>>,
) -> Result<()> {
    match state.get(name).copied() {
        Some(2) => return Ok(()),
        Some(1) => bail!("cycle in wire types at `{name}`"),
        _ => {}
    }
    state.insert(name, 1);
    let item = *types
        .get(name)
        .with_context(|| format!("missing wire type `{name}`"))?;
    let mut dependencies = Vec::new();
    match item {
        OrderedItem::Struct(item) => {
            for field in &item.fields {
                type_dependencies(&field.ty, &mut dependencies);
            }
        }
        OrderedItem::Enum(item) => {
            for variant in &item.variants {
                if let Some(payload) = &variant.payload {
                    type_dependencies(payload, &mut dependencies);
                }
            }
        }
    }
    for dep in dependencies {
        visit_type(dep, types, state, ordered)?;
    }
    state.insert(name, 2);
    ordered.push(item);
    Ok(())
}

#[derive(Clone, Copy)]
enum OrderedItem<'a> {
    Enum(&'a EnumDef),
    Struct(&'a StructDef),
}

fn render_types(items: &[OrderedItem<'_>]) -> String {
    let mut out = String::new();
    out.push_str(
        "// @generated by `cargo xtask gen` from the wire_contract module. Do not edit.\n\n",
    );
    out.push_str("#pragma once\n\n");
    out.push_str("#include <array>\n#include <cstdint>\n#include <memory>\n#include <string>\n#include <vector>\n\n");
    out.push_str("#include \"core/id_tlv_extensions.h\"\n\n");
    out.push_str("namespace remote_exec {\nnamespace wire {\n\n");
    out.push_str(
        "template <typename T>\nstruct Optional {\n    bool has = false;\n    T value{};\n};\n\n",
    );
    for item in items {
        match item {
            OrderedItem::Enum(item) => render_enum_type(&mut out, item),
            OrderedItem::Struct(item) => render_struct_type(&mut out, item),
        }
    }
    out.push_str("}  // namespace wire\n}  // namespace remote_exec\n");
    out
}

fn render_enum_type(out: &mut String, item: &EnumDef) {
    if item.tagging.is_some() {
        render_sum_type(out, item);
        return;
    }
    render_docs(out, &item.docs, "");
    out.push_str(&format!(
        "enum class {} : {} {{\n",
        item.name,
        cpp_enum_underlying_type(item.variants.len())
    ));
    for variant in &item.variants {
        render_docs(out, &variant.docs, "    ");
        out.push_str(&format!("    {},\n", variant.rust));
    }
    out.push_str("};\n\n");
}

fn render_sum_type(out: &mut String, item: &EnumDef) {
    render_docs(out, &item.docs, "");
    let name = &item.name;
    out.push_str(&format!(
        "class {name} {{\npublic:\n    enum class Kind : {} {{\n",
        cpp_enum_underlying_type(item.variants.len())
    ));
    for variant in &item.variants {
        out.push_str(&format!("        {},\n", variant.rust));
    }
    out.push_str("    };\n");
    let first = &item.variants[0];
    let first_ty = cpp_type(first.payload.as_ref().expect("sum payload"));
    out.push_str(&format!(
        "    {name}() : kind_(Kind::{}), payload_(std::make_shared<const {first_ty}>()) {{}}\n",
        first.rust
    ));
    out.push_str("    Kind kind() const { return kind_; }\n");
    for variant in &item.variants {
        let ty = cpp_type(variant.payload.as_ref().expect("sum payload"));
        let factory = snake_case(&variant.rust);
        let kind = &variant.rust;
        out.push_str(&format!("    static {name} {factory}({ty} value) {{ return {name}(Kind::{kind}, std::make_shared<const {ty}>(std::move(value))); }}\n"));
        out.push_str(&format!("    const {ty}* as_{factory}() const {{ return kind_ == Kind::{kind} ? static_cast<const {ty}*>(payload_.get()) : nullptr; }}\n"));
    }
    out.push_str(&format!("private:\n    {name}(Kind kind, std::shared_ptr<const void> payload) : kind_(kind), payload_(std::move(payload)) {{}}\n    Kind kind_;\n    std::shared_ptr<const void> payload_;\n}};\n\n"));
}

fn render_struct_type(out: &mut String, item: &StructDef) {
    render_docs(out, &item.docs, "");
    if item.newtype {
        let field = &item.fields[0];
        out.push_str(&format!("struct {} {{\n", item.name));
        out.push_str(&format!("    {} value{{}};\n", cpp_type(&field.ty)));
        out.push_str("};\n\n");
        return;
    }
    out.push_str(&format!("struct {} {{\n", item.name));
    for field in &item.fields {
        render_docs(out, &field.docs, "    ");
        if field.optional {
            out.push_str(&format!(
                "    Optional<{}> {}{{}};\n",
                cpp_type(&field.ty),
                field.name
            ));
        } else {
            out.push_str(&format!(
                "    {} {}{{}};\n",
                cpp_type(&field.ty),
                field.name
            ));
        }
    }
    out.push_str("};\n\n");
}

fn render_codecs_h(items: &[OrderedItem<'_>]) -> String {
    let mut out = String::new();
    out.push_str(
        "// @generated by `cargo xtask gen` from the wire_contract module. Do not edit.\n\n",
    );
    out.push_str("#pragma once\n\n");
    out.push_str("#include <string>\n\n#include \"core/json_value.h\"\n");
    out.push_str("#include \"generated/wire_types.h\"\n\n");
    out.push_str("namespace remote_exec {\nnamespace wire {\n\n");
    for item in items {
        match item {
            OrderedItem::Enum(item) => {
                out.push_str(&format!(
                    "bool decode(const Json& value, {}* out, std::string* error);\n",
                    item.name
                ));
                if item.tagging.is_some() {
                    out.push_str(&format!("Json encode(const {}& value);\n\n", item.name));
                } else {
                    out.push_str(&format!("Json encode({} value);\n\n", item.name));
                }
            }
            OrderedItem::Struct(item) => {
                out.push_str(&format!(
                    "bool decode(const Json& value, {}* out, std::string* error);\n",
                    item.name
                ));
                out.push_str(&format!("Json encode(const {}& value);\n\n", item.name));
            }
        }
    }
    out.push_str("}  // namespace wire\n}  // namespace remote_exec\n");
    out
}

#[derive(Default)]
struct Usage {
    string: bool,
    boolean: bool,
    u8: bool,
    u16: bool,
    u32: bool,
    u64: bool,
    i32: bool,
    i64: bool,
    f64: bool,
    bytes: bool,
}

impl Usage {
    fn scan(items: &[OrderedItem<'_>]) -> Self {
        let mut usage = Self::default();
        for item in items {
            match item {
                OrderedItem::Struct(item) => {
                    for field in &item.fields {
                        usage.scan_type(&field.ty);
                    }
                }
                OrderedItem::Enum(item) => {
                    for variant in &item.variants {
                        if let Some(payload) = &variant.payload {
                            usage.scan_type(payload);
                        }
                    }
                }
            }
        }
        usage
    }

    fn scan_type(&mut self, ty: &TypeRef) {
        match ty {
            TypeRef::String => self.string = true,
            TypeRef::Bool => self.boolean = true,
            TypeRef::U8 => self.u8 = true,
            TypeRef::U16 => self.u16 = true,
            TypeRef::U32 => self.u32 = true,
            TypeRef::U64 => self.u64 = true,
            TypeRef::I32 => self.i32 = true,
            TypeRef::I64 => self.i64 = true,
            TypeRef::F64 => self.f64 = true,
            TypeRef::Json | TypeRef::Extensions => {}
            TypeRef::Blob => self.u8 = true,
            TypeRef::Bytes(_) => self.bytes = true,
            TypeRef::Vec(inner) => self.scan_type(inner),
            TypeRef::Named(_) => {}
        }
    }

    fn any_integer(&self) -> bool {
        self.u8 || self.u16 || self.u32 || self.u64 || self.i32 || self.i64
    }
}

fn render_codecs_cpp(items: &[OrderedItem<'_>]) -> String {
    let usage = Usage::scan(items);
    let mut out = String::new();
    out.push_str(
        "// @generated by `cargo xtask gen` from the wire_contract module. Do not edit.\n\n",
    );
    out.push_str(
        "#include \"generated/wire_codecs.h\"\n#include \"core/id_tlv_extensions_json.h\"\n\n",
    );
    out.push_str("#include <array>\n#include <cstdint>\n#include <limits>\n#include <string>\n#include <utility>\n\n");
    out.push_str("namespace remote_exec {\nnamespace wire {\nnamespace {\n\n");
    out.push_str("bool fail(const std::string& message, std::string* error) {\n");
    out.push_str(
        "    if (error != nullptr) {\n        *error = message;\n    }\n    return false;\n}\n\n",
    );
    if usage.string {
        out.push_str("bool decode_string(const Json& value, std::string* out, const char* field, std::string* error) {\n");
        out.push_str("    if (!value.is_string()) {\n        return fail(std::string(field) + \" must be a string\", error);\n    }\n");
        out.push_str("    *out = value.get<std::string>();\n    return true;\n}\n\n");
    }
    if usage.boolean {
        out.push_str("bool decode_bool(const Json& value, bool* out, const char* field, std::string* error) {\n");
        out.push_str("    if (!value.is_boolean()) {\n        return fail(std::string(field) + \" must be a boolean\", error);\n    }\n");
        out.push_str("    *out = value.get<bool>();\n    return true;\n}\n\n");
    }
    if usage.f64 {
        out.push_str("bool decode_f64(const Json& value, double* out, const char* field, std::string* error) {\n");
        out.push_str("    if (!value.is_number()) {\n        return fail(std::string(field) + \" must be a number\", error);\n    }\n");
        out.push_str("    *out = value.get<double>();\n    return true;\n}\n\n");
    }
    if usage.any_integer() {
        out.push_str(
            "bool require_integer(const Json& value, const char* field, std::string* error) {\n",
        );
        out.push_str("    if (!value.is_number_integer() && !value.is_number_unsigned()) {\n        return fail(std::string(field) + \" must be an integer\", error);\n    }\n    return true;\n}\n\n");
        for (used, name, ty) in [
            (usage.u8, "decode_u8", "std::uint8_t"),
            (usage.u16, "decode_u16", "std::uint16_t"),
            (usage.u32, "decode_u32", "std::uint32_t"),
            (usage.u64, "decode_u64", "std::uint64_t"),
            (usage.i32, "decode_i32", "std::int32_t"),
            (usage.i64, "decode_i64", "std::int64_t"),
        ] {
            if !used {
                continue;
            }
            out.push_str(&format!(
                "bool {name}(const Json& value, {ty}* out, const char* field, std::string* error) {{\n"
            ));
            out.push_str(
                "    if (!require_integer(value, field, error)) {\n        return false;\n    }\n",
            );
            if ty.starts_with("std::uint") {
                // nlohmann::json considers unsigned values integers too. Never
                // narrow them through int64_t before checking their range.
                out.push_str("    if (!value.is_number_unsigned() && value.get<std::int64_t>() < 0) {\n        return fail(std::string(field) + \" must not be negative\", error);\n    }\n");
                out.push_str("    const auto raw = value.get<std::uint64_t>();\n");
                if ty != "std::uint64_t" {
                    out.push_str(&format!(
                        "    if (raw > static_cast<std::uint64_t>(std::numeric_limits<{ty}>::max())) {{\n        return fail(std::string(field) + \" is out of range\", error);\n    }}\n"
                    ));
                }
                out.push_str("    *out = static_cast<");
                out.push_str(ty);
                out.push_str(">(raw);\n    return true;\n}\n\n");
            } else {
                out.push_str(&format!(
                    "    if (value.is_number_unsigned() && value.get<std::uint64_t>() > static_cast<std::uint64_t>(std::numeric_limits<{ty}>::max())) {{\n        return fail(std::string(field) + \" is out of range\", error);\n    }}\n"
                ));
                out.push_str("    const auto raw = value.get<std::int64_t>();\n");
                out.push_str(&format!(
                    "    if (raw < static_cast<std::int64_t>(std::numeric_limits<{ty}>::min()) || raw > static_cast<std::int64_t>(std::numeric_limits<{ty}>::max())) {{\n        return fail(std::string(field) + \" is out of range\", error);\n    }}\n"
                ));
                out.push_str("    *out = static_cast<");
                out.push_str(ty);
                out.push_str(">(raw);\n    return true;\n}\n\n");
            }
        }
    }
    if usage.bytes {
        out.push_str("int hex_digit(char value) {\n");
        out.push_str(
            "    if (value >= '0' && value <= '9') {\n        return value - '0';\n    }\n",
        );
        out.push_str(
            "    if (value >= 'a' && value <= 'f') {\n        return 10 + (value - 'a');\n    }\n",
        );
        out.push_str("    return -1;\n}\n\n");
        out.push_str("template <std::size_t N>\nbool decode_hex(const Json& value, std::array<std::uint8_t, N>* out, const char* field, std::string* error) {\n");
        out.push_str("    if (!value.is_string()) {\n        return fail(std::string(field) + \" must be a hex string\", error);\n    }\n");
        out.push_str("    const std::string text = value.get<std::string>();\n");
        out.push_str("    if (text.size() != N * 2) {\n        return fail(std::string(field) + \" has the wrong length\", error);\n    }\n");
        out.push_str("    for (std::size_t index = 0; index < N; ++index) {\n");
        out.push_str("        const int high = hex_digit(text[index * 2]);\n");
        out.push_str("        const int low = hex_digit(text[index * 2 + 1]);\n");
        out.push_str("        if (high < 0 || low < 0) {\n            return fail(std::string(field) + \" contains a non-hex character\", error);\n        }\n");
        out.push_str("        (*out)[index] = static_cast<std::uint8_t>((high << 4) | low);\n    }\n    return true;\n}\n\n");
        out.push_str("template <std::size_t N>\nstd::string encode_hex(const std::array<std::uint8_t, N>& value) {\n");
        out.push_str("    static const char digits[] = \"0123456789abcdef\";\n");
        out.push_str("    std::string text;\n    text.reserve(N * 2);\n");
        out.push_str("    for (const auto byte : value) {\n        text.push_back(digits[byte >> 4]);\n        text.push_back(digits[byte & 0x0F]);\n    }\n    return text;\n}\n\n");
    }
    out.push_str("}  // namespace\n\n");
    for item in items {
        match item {
            OrderedItem::Enum(item) => render_enum_codec(&mut out, item),
            OrderedItem::Struct(item) => render_struct_codec(&mut out, item),
        }
    }
    out.push_str("}  // namespace wire\n}  // namespace remote_exec\n");
    out
}

fn render_enum_codec(out: &mut String, item: &EnumDef) {
    if item.tagging.is_some() {
        render_sum_codec(out, item);
        return;
    }
    out.push_str(&format!(
        "bool decode(const Json& value, {}* out, std::string* error) {{\n",
        item.name
    ));
    out.push_str(&format!(
        "    if (!value.is_string()) {{\n        return fail(\"{} must be a string\", error);\n    }}\n",
        item.name
    ));
    out.push_str("    const std::string text = value.get<std::string>();\n");
    for variant in &item.variants {
        out.push_str(&format!(
            "    if (text == \"{}\") {{\n        *out = {}::{};\n        return true;\n    }}\n",
            variant.wire, item.name, variant.rust
        ));
    }
    out.push_str(&format!(
        "    return fail(\"unknown {} value\", error);\n}}\n\n",
        item.name
    ));

    out.push_str(&format!("Json encode({} value) {{\n", item.name));
    out.push_str("    switch (value) {\n");
    for variant in &item.variants {
        out.push_str(&format!(
            "        case {}::{}:\n            return \"{}\";\n",
            item.name, variant.rust, variant.wire
        ));
    }
    out.push_str("    }\n    return \"\";\n}\n\n");
}

fn render_sum_codec(out: &mut String, item: &EnumDef) {
    let name = &item.name;
    let (tag, content) = item.tagging.as_ref().expect("sum tagging");
    out.push_str(&format!(
        "bool decode(const Json& value, {name}* out, std::string* error) {{\n"
    ));
    out.push_str(&format!("    if (!value.is_object()) return fail(\"{name} must be an object\", error);\n    const auto tag = value.find(\"{tag}\");\n    const auto payload = value.find(\"{content}\");\n    if (tag == value.end() || !tag->is_string() || payload == value.end()) return fail(\"{name} requires {tag} and {content}\", error);\n    const std::string kind = tag->get<std::string>();\n"));
    for variant in &item.variants {
        let ty = variant.payload.as_ref().expect("sum payload");
        out.push_str(&format!("    if (kind == \"{}\") {{\n        {} decoded{{}};\n        {}\n        *out = {name}::{}(std::move(decoded));\n        return true;\n    }}\n",variant.wire, cpp_type(ty), decode_scalar(ty, "*payload", "decoded", name), snake_case(&variant.rust)));
    }
    out.push_str(&format!("    return fail(\"unknown {name} kind\", error);\n}}\n\nJson encode(const {name}& value) {{\n    Json out = Json::object();\n    switch (value.kind()) {{\n"));
    for variant in &item.variants {
        let factory = snake_case(&variant.rust);
        out.push_str(&format!("        case {name}::Kind::{}: {{\n            out[\"{tag}\"] = \"{}\";\n            out[\"{content}\"] = {};\n            return out;\n        }}\n", variant.rust, variant.wire, encode_scalar(variant.payload.as_ref().expect("sum payload"), &format!("*value.as_{factory}()"))));
    }
    out.push_str("    }\n    return out;\n}\n\n");
}

fn render_struct_codec(out: &mut String, item: &StructDef) {
    out.push_str(&format!(
        "bool decode(const Json& value, {}* out, std::string* error) {{\n",
        item.name
    ));
    if item.newtype {
        let field = &item.fields[0];
        out.push_str(&format!(
            "    {}\n",
            decode_scalar(&field.ty, "value", "out->value", &item.name)
        ));
        out.push_str("    return true;\n}\n\n");
        out.push_str(&format!("Json encode(const {}& value) {{\n", item.name));
        out.push_str(&format!(
            "    return {};\n}}\n\n",
            encode_scalar(&field.ty, "value.value")
        ));
        return;
    }
    out.push_str(&format!(
        "    if (!value.is_object()) {{\n        return fail(\"{} must be an object\", error);\n    }}\n",
        item.name
    ));
    if item.fields.is_empty() {
        out.push_str("    (void)out;\n");
    }
    for field in &item.fields {
        render_decode_field(out, item, field);
    }
    out.push_str("    return true;\n}\n\n");
    out.push_str(&format!("Json encode(const {}& value) {{\n", item.name));
    out.push_str("    Json out = Json::object();\n");
    if item.fields.is_empty() {
        out.push_str("    (void)value;\n");
    }
    for field in &item.fields {
        render_encode_field(out, item, field);
    }
    out.push_str("    return out;\n}\n\n");
}

fn render_decode_field(out: &mut String, item: &StructDef, field: &FieldDef) {
    if field.flatten {
        out.push_str(&format!(
            "    if (!decode(value, &out->{}, error)) {{\n        return false;\n    }}\n",
            field.name
        ));
        return;
    }
    let label = format!("{}.{}", item.name, field.wire);
    out.push_str("    {\n");
    out.push_str(&format!(
        "        const auto it = value.find(\"{}\");\n",
        field.wire
    ));
    if field.optional {
        out.push_str("        if (it != value.end() && !it->is_null()) {\n");
        if let TypeRef::Vec(inner) = &field.ty {
            render_decode_vec(
                out,
                inner,
                "(*it)",
                &format!("out->{}.value", field.name),
                &label,
                3,
            );
        } else {
            out.push_str(&format!(
                "            {}\n",
                decode_scalar(
                    &field.ty,
                    "*it",
                    &format!("out->{}.value", field.name),
                    &label
                )
            ));
        }
        out.push_str(&format!("            out->{}.has = true;\n", field.name));
        out.push_str("        }\n    }\n");
        return;
    }
    if field.zero_default {
        out.push_str("        if (it != value.end()) {\n");
        out.push_str(&format!(
            "            {}\n",
            decode_scalar(&field.ty, "*it", &format!("out->{}", field.name), &label)
        ));
        out.push_str(&format!(
            "        }} else {{\n            out->{} = {{}};\n        }}\n    }}\n",
            field.name
        ));
        return;
    }
    if field.empty_default {
        out.push_str("        if (it != value.end()) {\n");
        if let TypeRef::Vec(inner) = &field.ty {
            render_decode_vec(
                out,
                inner,
                "(*it)",
                &format!("out->{}", field.name),
                &label,
                3,
            );
        } else {
            out.push_str(&format!(
                "            {}\n",
                decode_scalar(&field.ty, "*it", &format!("out->{}", field.name), &label)
            ));
        }
        out.push_str("        }\n    }\n");
        return;
    }
    out.push_str(&format!(
        "        if (it == value.end()) {{\n            return fail(\"{label} is required\", error);\n        }}\n"
    ));
    if let TypeRef::Vec(inner) = &field.ty {
        render_decode_vec(
            out,
            inner,
            "(*it)",
            &format!("out->{}", field.name),
            &label,
            2,
        );
    } else {
        out.push_str(&format!(
            "        {}\n",
            decode_scalar(&field.ty, "*it", &format!("out->{}", field.name), &label)
        ));
    }
    out.push_str("    }\n");
}

fn render_decode_vec(
    out: &mut String,
    inner: &TypeRef,
    value: &str,
    target: &str,
    label: &str,
    indent: usize,
) {
    let pad = "    ".repeat(indent);
    out.push_str(&format!(
        "{pad}if (!{value}.is_array()) {{\n{pad}    return fail(\"{label} must be an array\", error);\n{pad}}}\n"
    ));
    out.push_str(&format!("{pad}{target}.clear();\n"));
    out.push_str(&format!("{pad}for (const auto& item : {value}) {{\n"));
    out.push_str(&format!("{pad}    {} element{{}};\n", cpp_type(inner)));
    out.push_str(&format!(
        "{pad}    {}\n",
        decode_scalar(inner, "item", "element", label)
    ));
    out.push_str(&format!(
        "{pad}    {target}.push_back(std::move(element));\n"
    ));
    out.push_str(&format!("{pad}}}\n"));
}

fn render_encode_field(out: &mut String, item: &StructDef, field: &FieldDef) {
    if field.flatten {
        out.push_str(&format!(
            "    {{\n        const Json flat = encode(value.{});\n        for (auto it = flat.begin(); it != flat.end(); ++it) {{\n            out[it.key()] = it.value();\n        }}\n    }}\n",
            field.name
        ));
        return;
    }
    if field.empty_default {
        out.push_str(&format!("    if (!value.{}.empty()) {{\n", field.name));
        render_encode_assignment(
            out,
            &field.ty,
            &format!("value.{}", field.name),
            &field.wire,
            2,
        );
        out.push_str("    }\n");
        return;
    }
    if field.optional {
        out.push_str(&format!("    if (value.{}.has) {{\n", field.name));
        render_encode_assignment(
            out,
            &field.ty,
            &format!("value.{}.value", field.name),
            &field.wire,
            2,
        );
        out.push_str("    }\n");
        return;
    }
    render_encode_assignment(
        out,
        &field.ty,
        &format!("value.{}", field.name),
        &field.wire,
        1,
    );
    let _ = item;
}

fn render_encode_assignment(
    out: &mut String,
    ty: &TypeRef,
    source: &str,
    key: &str,
    indent: usize,
) {
    let pad = "    ".repeat(indent);
    if let TypeRef::Vec(inner) = ty {
        out.push_str(&format!("{pad}out[\"{key}\"] = Json::array();\n"));
        out.push_str(&format!("{pad}for (const auto& item : {source}) {{\n"));
        out.push_str(&format!(
            "{pad}    out[\"{key}\"].push_back({});\n",
            encode_scalar(inner, "item")
        ));
        out.push_str(&format!("{pad}}}\n"));
        return;
    }
    out.push_str(&format!(
        "{pad}out[\"{key}\"] = {};\n",
        encode_scalar(ty, source)
    ));
}

fn decode_scalar(ty: &TypeRef, value: &str, target: &str, label: &str) -> String {
    match ty {
        TypeRef::String => format!(
            "if (!decode_string({value}, &{target}, \"{label}\", error)) {{\n    return false;\n}}"
        ),
        TypeRef::Bool => format!(
            "if (!decode_bool({value}, &{target}, \"{label}\", error)) {{\n    return false;\n}}"
        ),
        TypeRef::U8 => format!(
            "if (!decode_u8({value}, &{target}, \"{label}\", error)) {{\n    return false;\n}}"
        ),
        TypeRef::U16 => format!(
            "if (!decode_u16({value}, &{target}, \"{label}\", error)) {{\n    return false;\n}}"
        ),
        TypeRef::U32 => format!(
            "if (!decode_u32({value}, &{target}, \"{label}\", error)) {{\n    return false;\n}}"
        ),
        TypeRef::U64 => format!(
            "if (!decode_u64({value}, &{target}, \"{label}\", error)) {{\n    return false;\n}}"
        ),
        TypeRef::I32 => format!(
            "if (!decode_i32({value}, &{target}, \"{label}\", error)) {{\n    return false;\n}}"
        ),
        TypeRef::F64 => format!(
            "if (!decode_f64({value}, &{target}, \"{label}\", error)) {{\n    return false;\n}}"
        ),
        TypeRef::I64 => format!(
            "if (!decode_i64({value}, &{target}, \"{label}\", error)) {{\n    return false;\n}}"
        ),
        TypeRef::Json => format!("{target} = {value};"),
        TypeRef::Extensions => format!(
            "if (!id_tlv::extension_json::from_json_object({value}, &{target}, error)) return false;"
        ),
        TypeRef::Blob => format!(
            "if (!({value}).is_array()) return fail(\"{label} must be bytes\", error);\n{target}.clear();\nfor (const auto& byte : {value}) {{ std::uint8_t decoded; if (!decode_u8(byte, &decoded, \"{label}\", error)) return false; {target}.push_back(decoded); }}"
        ),
        TypeRef::Bytes(size) => format!(
            "if (!decode_hex<{size}>({value}, &{target}, \"{label}\", error)) {{\n    return false;\n}}"
        ),
        TypeRef::Named(_) => {
            format!("if (!decode({value}, &{target}, error)) {{\n    return false;\n}}")
        }
        TypeRef::Vec(_) => {
            "return fail(\"nested vector decode is not supported\", error);".to_string()
        }
    }
}

fn encode_scalar(ty: &TypeRef, source: &str) -> String {
    match ty {
        TypeRef::String
        | TypeRef::Bool
        | TypeRef::U8
        | TypeRef::U16
        | TypeRef::U32
        | TypeRef::U64
        | TypeRef::I32
        | TypeRef::I64
        | TypeRef::F64 => source.to_string(),
        TypeRef::Json | TypeRef::Blob => source.to_string(),
        TypeRef::Extensions => format!("id_tlv::extension_json::to_json({source})"),
        TypeRef::Bytes(_) => format!("encode_hex({source})"),
        TypeRef::Named(_) => format!("encode({source})"),
        TypeRef::Vec(_) => "Json()".to_string(),
    }
}

fn cpp_type(ty: &TypeRef) -> String {
    match ty {
        TypeRef::String => "std::string".to_string(),
        TypeRef::Bool => "bool".to_string(),
        TypeRef::U8 => "std::uint8_t".to_string(),
        TypeRef::U16 => "std::uint16_t".to_string(),
        TypeRef::U32 => "std::uint32_t".to_string(),
        TypeRef::U64 => "std::uint64_t".to_string(),
        TypeRef::I32 => "std::int32_t".to_string(),
        TypeRef::I64 => "std::int64_t".to_string(),
        TypeRef::F64 => "double".to_string(),
        TypeRef::Json => "Json".to_string(),
        TypeRef::Blob => "std::vector<std::uint8_t>".to_string(),
        TypeRef::Extensions => "remote_exec::id_tlv::Extensions".to_string(),
        TypeRef::Bytes(size) => format!("std::array<std::uint8_t, {size}>"),
        TypeRef::Vec(inner) => format!("std::vector<{}>", cpp_type(inner)),
        TypeRef::Named(name) => name.clone(),
    }
}

fn parse_type(ty: &Type) -> Result<TypeRef> {
    match ty {
        Type::Path(path) => {
            let segment = path.path.segments.last().context("empty type path")?;
            let ident = segment.ident.to_string();
            if ident == "Option" {
                bail!("Option is only supported as a direct field wrapper");
            }
            if ident == "Vec" {
                let inner = generic_arg(&segment.arguments)?;
                return Ok(TypeRef::Vec(Box::new(parse_type(inner)?)));
            }
            if ident == "Box" {
                return parse_type(generic_arg(&segment.arguments)?);
            }
            let ty = match ident.as_str() {
                "String" => TypeRef::String,
                "bool" => TypeRef::Bool,
                "u8" => TypeRef::U8,
                "u16" => TypeRef::U16,
                "u32" => TypeRef::U32,
                "u64" => TypeRef::U64,
                "NonZeroU32" => TypeRef::U32,
                "i32" => TypeRef::I32,
                "i64" => TypeRef::I64,
                "f64" => TypeRef::F64,
                "Value" => TypeRef::Json,
                "Binary" => TypeRef::Blob,
                "Extensions" => TypeRef::Extensions,
                "usize" | "isize" => bail!("platform-sized integers are not supported"),
                "f32" => bail!("f32 is not supported"),
                _ => TypeRef::Named(ident),
            };
            Ok(ty)
        }
        Type::Array(array) => {
            let element = parse_type(&array.elem)?;
            if element != TypeRef::U8 {
                bail!("only [u8; N] arrays are supported");
            }
            let size = parse_array_len(&array.len)?;
            Ok(TypeRef::Bytes(size))
        }
        _ => bail!("unsupported wire type: {}", quote_type(ty)),
    }
}

fn parse_array_len(expr: &Expr) -> Result<usize> {
    match expr {
        Expr::Lit(expr) => match &expr.lit {
            Lit::Int(value) => Ok(value.base10_parse::<usize>()?),
            _ => bail!("array length must be an integer literal"),
        },
        _ => bail!("array length must be an integer literal"),
    }
}

fn generic_arg(arguments: &PathArguments) -> Result<&Type> {
    match arguments {
        PathArguments::AngleBracketed(args) => match args.args.first() {
            Some(GenericArgument::Type(ty)) => Ok(ty),
            _ => bail!("missing generic type argument"),
        },
        _ => bail!("missing generic type argument"),
    }
}

fn split_option(ty: &Type) -> Option<&Type> {
    let Type::Path(path) = ty else {
        return None;
    };
    let segment = path.path.segments.last()?;
    if segment.ident != "Option" {
        return None;
    }
    generic_arg(&segment.arguments).ok()
}

fn contains_option(ty: &TypeRef) -> bool {
    match ty {
        TypeRef::Vec(inner) => contains_option(inner),
        _ => false,
    }
}

fn is_public(vis: &Visibility) -> bool {
    matches!(vis, Visibility::Public(_))
}

fn docs(attrs: &[Attribute]) -> Vec<String> {
    let mut docs = Vec::new();
    for attr in attrs {
        if !attr.path().is_ident("doc") {
            continue;
        }
        if let Meta::NameValue(value) = &attr.meta {
            if let Expr::Lit(expr) = &value.value {
                if let Lit::Str(text) = &expr.lit {
                    docs.push(text.value().trim_start().to_string());
                }
            }
        }
    }
    docs
}

fn render_docs(out: &mut String, docs: &[String], indent: &str) {
    for line in docs {
        out.push_str(&format!("{indent}// {line}\n"));
    }
}

fn serde_attrs(attrs: &[Attribute]) -> Result<BTreeMap<String, Option<String>>> {
    let mut map = BTreeMap::new();
    for attr in attrs {
        if !attr.path().is_ident("serde") {
            continue;
        }
        attr.parse_nested_meta(|meta| {
            let Some(ident) = meta.path.get_ident() else {
                return Ok(());
            };
            let key = ident.to_string();
            if meta.input.peek(syn::Token![=]) {
                let value: syn::LitStr = meta.value()?.parse()?;
                map.insert(key, Some(value.value()));
            } else {
                map.insert(key, None);
            }
            Ok(())
        })?;
    }
    Ok(map)
}

fn reject_field_attrs(
    struct_name: &str,
    field_name: &str,
    attrs: &BTreeMap<String, Option<String>>,
    flatten: bool,
) -> Result<()> {
    for unsupported in ["skip", "with", "borrow", "alias", "tag", "untagged"] {
        if attrs.contains_key(unsupported) {
            bail!("{struct_name}.{field_name}: serde({unsupported}) is not supported");
        }
    }
    if flatten && attrs.contains_key("skip_serializing_if") {
        bail!("{struct_name}.{field_name}: flattened fields cannot be optional");
    }
    Ok(())
}

fn apply_rename(name: &str, rule: &str) -> String {
    match rule {
        "snake_case" => snake_case(name),
        "lowercase" => name.to_ascii_lowercase(),
        "UPPERCASE" => name.to_ascii_uppercase(),
        "kebab-case" => snake_case(name).replace('_', "-"),
        "SCREAMING_SNAKE_CASE" => snake_case(name).to_ascii_uppercase(),
        "camelCase" => {
            let mut chars = name.chars();
            match chars.next() {
                Some(first) => first.to_ascii_lowercase().to_string() + chars.as_str(),
                None => String::new(),
            }
        }
        _ => name.to_string(),
    }
}

fn snake_case(name: &str) -> String {
    let mut out = String::new();
    for (index, ch) in name.chars().enumerate() {
        if ch.is_ascii_uppercase() {
            if index > 0 {
                out.push('_');
            }
            out.push(ch.to_ascii_lowercase());
        } else {
            out.push(ch);
        }
    }
    out
}

fn quote_type(ty: &Type) -> String {
    match ty {
        Type::Path(path) => path
            .path
            .segments
            .last()
            .map(|segment| segment.ident.to_string())
            .unwrap_or_else(|| "<path>".to_string()),
        _ => "<type>".to_string(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn tagged_payload_dependencies_precede_their_owner_and_generate_checked_accessors() {
        let definition: syn::File = syn::parse_str(
            r#"
            #[serde(tag = "kind", content = "value", rename_all = "snake_case")]
            pub enum Result { Exited(Exit), Failed(String) }
            pub enum Mode { Fast, Safe }
            pub struct Exit { pub code: i32 }
            pub struct Envelope { pub result: Result }
            "#,
        )
        .unwrap();
        let mut model = Model::default();
        for item in definition.items {
            match item {
                Item::Struct(item) => model.structs.push(parse_struct(&item).unwrap()),
                Item::Enum(item) => model.enums.push(parse_enum(&item).unwrap()),
                _ => unreachable!(),
            }
        }
        validate(&model).unwrap();
        let ordered = order(&model).unwrap();
        let header = render_types(&ordered);
        assert!(header.find("struct Exit").unwrap() < header.find("class Result").unwrap());
        assert!(header.find("class Result").unwrap() < header.find("struct Envelope").unwrap());
        assert!(header.contains("enum class Kind : std::uint8_t"));
        assert!(header.contains("enum class Mode : std::uint8_t"));
        assert!(header.contains("const Exit* as_exited() const"));
        assert!(header.contains("std::shared_ptr<const void> payload_"));
        assert!(!header.contains("Optional<Exit>"));
        let codec = render_codecs_cpp(&ordered);
        assert!(codec.contains("Result::exited(std::move(decoded))"));
        assert!(codec.contains("unknown Result kind"));
    }

    #[test]
    fn cpp_enum_underlying_type_fits_the_highest_discriminant() {
        assert_eq!(cpp_enum_underlying_type(1), "std::uint8_t");
        assert_eq!(cpp_enum_underlying_type(256), "std::uint8_t");
        assert_eq!(cpp_enum_underlying_type(257), "std::uint16_t");
        assert_eq!(cpp_enum_underlying_type(65_536), "std::uint16_t");
        assert_eq!(cpp_enum_underlying_type(65_537), "std::uint32_t");
    }

    #[test]
    fn rejects_ambiguous_enum_shapes_and_recursive_payloads() {
        for definition in [
            "pub enum Result { Exited(i32) }",
            r#"#[serde(tag = "kind", content = "value")] pub enum Result { Exited }"#,
            r#"#[serde(tag = "kind")] pub enum Result { Exited(i32) }"#,
            r#"#[serde(tag = "kind", content = "value")] pub enum Result { Values(Vec<i32>) }"#,
        ] {
            let item: syn::ItemEnum = syn::parse_str(definition).unwrap();
            assert!(parse_enum(&item).is_err());
        }
        let item: syn::ItemEnum = syn::parse_str(
            r#"#[serde(tag = "kind", content = "value")] pub enum Result { Nested(Result) }"#,
        )
        .unwrap();
        let model = Model {
            enums: vec![parse_enum(&item).unwrap()],
            ..Model::default()
        };
        assert!(order(&model).is_err());
    }
}
