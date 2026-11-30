//! Generate passive private-store layouts, leaving persistence and owners local.

use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write;
use std::fs;
use std::path::Path;

use anyhow::{Context, Result, bail};
use serde::Deserialize;

mod cpp;
mod rust;

const RUST_OUT: &str = "crates/remote-exec-proto/src/generated/store_layouts.rs";
const CPP_OUT: &str = "crates/remote-exec-daemon-cpp/include/generated/store_layouts.h";

#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
struct Schema {
    store: BTreeMap<String, Store>,
}

#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
struct Store {
    module: String,
    magic: String,
    major: u16,
    minor: u16,
    root: String,
    #[serde(default)]
    cpp: bool,
    #[serde(default, rename = "enum")]
    enums: Vec<Enum>,
    #[serde(rename = "record")]
    records: Vec<Record>,
}

#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
struct Enum {
    name: String,
    // Private enums are closed u8 scalars, preserving the existing disk bytes.
    variants: BTreeMap<String, u8>,
}

#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
struct Record {
    name: String,
    fields: Vec<Field>,
}

#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
struct Field {
    name: String,
    id: u32,
    #[serde(rename = "type")]
    ty: String,
    presence: Presence,
    #[serde(default)]
    since_minor: Option<u16>,
    #[serde(default)]
    preserve_raw: bool,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "snake_case")]
enum Presence {
    Required,
    Optional,
    Defaulted,
}

pub fn generate(root: &Path, check: bool) -> Result<bool> {
    let schema = load(root)?;
    let rust = crate::format_with(
        root,
        "store_layouts.rs",
        "rustfmt",
        &["--edition", "2024"],
        &rust::render(&schema),
    )?;
    let cpp = crate::format_with(
        root,
        "store_layouts.h",
        "clang-format",
        &["-i", "-style=file"],
        &cpp::render(&schema),
    )?;
    let ok_rust = crate::emit(root, RUST_OUT, &rust, check)?;
    let ok_cpp = crate::emit(root, CPP_OUT, &cpp, check)?;
    Ok(ok_rust && ok_cpp)
}

fn load(root: &Path) -> Result<Schema> {
    let mut schema: Schema = toml::from_str(
        &fs::read_to_string(root.join("contract/stores.toml"))
            .context("read contract/stores.toml")?,
    )
    .context("parse contract/stores.toml")?;
    validate(&mut schema)?;
    Ok(schema)
}

fn validate(schema: &mut Schema) -> Result<()> {
    // The small external type vocabulary must exist in the real generated wire
    // model and implement exactly the codec/equality traits store preservation
    // uses. A renamed/removed wire type fails to compile this generator.
    fn wire_value<T: remote_exec_proto::id_tlv::value::Value + PartialEq>() {}
    wire_value::<remote_exec_proto::wire_contract::BrokerCompletion>();
    wire_value::<remote_exec_proto::wire_contract::ExecCloseCause>();
    wire_value::<remote_exec_proto::wire_contract::TranscriptSeal>();
    if schema.store.is_empty() {
        bail!("private-store schema has no stores");
    }
    let mut modules = BTreeSet::new();
    let mut magics = BTreeSet::new();
    for (name, store) in &mut schema.store {
        if !ident(name) || !ident(&store.module) || !modules.insert(store.module.clone()) {
            bail!("invalid or duplicate private-store module {name}");
        }
        if store.major == 0
            || store.magic.len() != 8
            || !store.magic.is_ascii()
            || !magics.insert(store.magic.clone())
        {
            bail!("{name}: store magic must be unique ASCII bytes and major positive");
        }
        let mut types = BTreeSet::new();
        for item in &store.enums {
            if !ident(&item.name) || !types.insert(item.name.clone()) || item.variants.is_empty() {
                bail!("{name}: invalid or duplicate enum {}", item.name);
            }
            let mut ids = BTreeSet::new();
            for (variant, id) in &item.variants {
                if !ident(variant) || *id == 0 || !ids.insert(*id) {
                    bail!(
                        "{name}.{}: enum names and IDs must be unique and positive",
                        item.name
                    );
                }
            }
        }
        for record in &store.records {
            if !ident(&record.name) || !types.insert(record.name.clone()) {
                bail!("{name}: invalid or duplicate record {}", record.name);
            }
        }
        if !store.records.iter().any(|record| record.name == store.root) {
            bail!("{name}: missing root record {}", store.root);
        }
        let record_names: BTreeSet<String> = store
            .records
            .iter()
            .map(|record| record.name.clone())
            .collect();
        for record in &mut store.records {
            if record.fields.is_empty() {
                bail!("{name}.{}: no fields", record.name);
            }
            let mut ids = BTreeSet::new();
            let mut names = BTreeSet::new();
            for field in &record.fields {
                if !ident(&field.name)
                    || field.name == "persistent_fields"
                    || field.id == 0
                    || !ids.insert(field.id)
                    || !names.insert(field.name.as_str())
                {
                    bail!(
                        "{name}.{}: invalid or duplicate field {}",
                        record.name,
                        field.name
                    );
                }
                let base = field.ty.strip_suffix("[]").unwrap_or(&field.ty);
                let array = base != field.ty;
                if array {
                    if !record_names.contains(base) || field.presence == Presence::Optional {
                        bail!("{name}.{}: arrays require a named store record", field.name);
                    }
                } else if record_names.contains(base) {
                    bail!(
                        "{name}.{}: nested store records use counted arrays",
                        field.name
                    );
                } else if !matches!(base, "string" | "u64" | "u8")
                    && !external(base)
                    && !types.contains(base)
                {
                    bail!("{name}.{}: unknown field type {base}", field.name);
                }
                if field.preserve_raw && (!external(base) || array) {
                    bail!(
                        "{name}.{}: preserve_raw is for typed immutable messages",
                        field.name
                    );
                }
                if let Some(since_minor) = field.since_minor {
                    if since_minor == 0
                        || since_minor > store.minor
                        || field.presence != Presence::Defaulted
                        || record.name != store.root
                    {
                        bail!(
                            "{name}.{}: since_minor requires a defaulted root field introduced by this store minor",
                            field.name
                        );
                    }
                }
                if field.presence == Presence::Defaulted
                    && !(array || matches!(base, "string" | "u64" | "u8"))
                {
                    bail!("{name}.{}: unsupported defaulted type", field.name);
                }
            }
            record.fields.sort_by_key(|field| field.id);
        }
        // The current disk layouts are a root plus arrays of flat records.
        // Keep this generator narrow instead of inventing a recursive schema DSL.
        for record in &store.records {
            for field in &record.fields {
                if let Some(child) = array_item(field) {
                    let child = store
                        .records
                        .iter()
                        .find(|record| record.name == child)
                        .unwrap();
                    if child.fields.iter().any(|field| array_item(field).is_some()) {
                        bail!(
                            "{name}.{}: nested record arrays are unsupported",
                            field.name
                        );
                    }
                }
            }
        }
        // Dependency order keeps C++11 records concrete without recursive types.
        let mut pending = std::mem::take(&mut store.records);
        let mut ordered = Vec::new();
        let mut available: BTreeSet<String> =
            store.enums.iter().map(|item| item.name.clone()).collect();
        while !pending.is_empty() {
            let Some(index) = pending.iter().position(|record| {
                record.fields.iter().all(|field| {
                    let base = field.ty.strip_suffix("[]").unwrap_or(&field.ty);
                    !types.contains(base) || available.contains(base)
                })
            }) else {
                bail!("{name}: recursive store records are unsupported");
            };
            let record = pending.remove(index);
            available.insert(record.name.clone());
            ordered.push(record);
        }
        store.records = ordered;
    }
    Ok(())
}

fn ident(name: &str) -> bool {
    let mut bytes = name.bytes();
    bytes
        .next()
        .is_some_and(|byte| byte.is_ascii_alphabetic() || byte == b'_')
        && bytes.all(|byte| byte.is_ascii_alphanumeric() || byte == b'_')
}

fn external(name: &str) -> bool {
    matches!(
        name,
        "BrokerCompletion" | "ExecCloseCause" | "TranscriptSeal"
    )
}

fn array_item(field: &Field) -> Option<&str> {
    field.ty.strip_suffix("[]")
}

fn is_enum(store: &Store, name: &str) -> bool {
    store.enums.iter().any(|item| item.name == name)
}

fn ids(record: &Record, raw_only: bool) -> String {
    record
        .fields
        .iter()
        .filter(|field| !raw_only || field.preserve_raw)
        .map(|field| field.id.to_string())
        .collect::<Vec<_>>()
        .join(", ")
}

#[cfg(test)]
mod tests {
    use super::*;

    fn schema() -> Schema {
        toml::from_str(include_str!("../../contract/stores.toml")).unwrap()
    }

    #[test]
    fn checked_schema_generates_the_existing_private_formats() {
        let mut schema = schema();
        validate(&mut schema).unwrap();
        let broker = &schema.store["BrokerSessions"];
        assert_eq!(broker.magic.as_bytes(), b"REXSESS\0");
        let session = broker
            .records
            .iter()
            .find(|record| record.name == "Session")
            .unwrap();
        assert_eq!(ids(session, true), "8");
        assert_eq!(
            schema.store["RustTranscript"].magic.as_bytes(),
            b"REXTRSR\0"
        );
        assert_eq!(schema.store["CppTranscript"].magic.as_bytes(), b"REXTRSC\0");
        let rust = rust::render(&schema);
        let cpp = cpp::render(&schema);
        assert!(rust.contains("pub struct SessionRef<'a>"));
        assert!(
            rust.contains("pub completion: Option<&'a crate::wire_contract::BrokerCompletion>")
        );
        assert!(cpp.contains("const wire::TranscriptSeal* seal"));
    }

    #[test]
    fn duplicate_ids_and_recursive_layouts_fail_generation() {
        let mut duplicate = schema();
        let record = &mut duplicate.store.get_mut("BrokerSessions").unwrap().records[0];
        record.fields[1].id = record.fields[0].id;
        assert!(validate(&mut duplicate).is_err());
        let mut recursive = schema();
        recursive.store.get_mut("BrokerSessions").unwrap().records[0].fields[0].ty =
            "Root[]".into();
        assert!(validate(&mut recursive).is_err());
        let mut raw_scalar = schema();
        raw_scalar.store.get_mut("BrokerSessions").unwrap().records[0].fields[0].preserve_raw =
            true;
        assert!(validate(&mut raw_scalar).is_err());
    }
}
