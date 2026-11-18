//! Stable ID assignments are reviewed source data, never regenerated from order.
use super::{EnumDef, FieldDef, Model, StructDef};
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::path::Path;

use anyhow::{Context, Result, bail};
use serde::Deserialize;

#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Schema {
    #[serde(rename = "struct")]
    structs: BTreeMap<String, StructSchema>,
    #[serde(rename = "enum")]
    enums: BTreeMap<String, EnumSchema>,
}

#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
struct StructSchema {
    #[serde(default)]
    since_minor: u16,
    #[serde(default)]
    fields: BTreeMap<String, FieldSchema>,
}

#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
struct FieldSchema {
    id: u32,
    presence: Presence,
    #[serde(default)]
    since_minor: u16,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "snake_case")]
enum Presence {
    Required,
    Optional,
    Defaulted,
}

#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
struct EnumSchema {
    openness: Openness,
    #[serde(default)]
    since_minor: u16,
    variants: BTreeMap<String, VariantSchema>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "snake_case")]
enum Openness {
    Closed,
    Open,
}

#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
struct VariantSchema {
    id: u32,
    #[serde(default)]
    since_minor: u16,
}

pub(super) fn load(root: &Path, model: &Model) -> Result<Schema> {
    let schema: Schema = toml::from_str(
        &fs::read_to_string(root.join("contract/id_tlv.toml"))
            .context("read contract/id_tlv.toml")?,
    )
    .context("parse contract/id_tlv.toml")?;
    let contract: crate::Contract =
        toml::from_str(&fs::read_to_string(root.join("contract/contract.toml"))?)?;
    validate(&schema, model, contract.protocol.max_minor)?;
    Ok(schema)
}

fn expected_presence(field: &FieldDef) -> Presence {
    if field.optional {
        Presence::Optional
    } else if field.empty_default || field.zero_default {
        Presence::Defaulted
    } else {
        Presence::Required
    }
}

fn validate(schema: &Schema, model: &Model, max_minor: u16) -> Result<()> {
    if schema.structs.len() != model.structs.len() || schema.enums.len() != model.enums.len() {
        bail!("ID-TLV schema type inventory differs from Rust wire types");
    }
    for item in &model.structs {
        let spec = schema
            .structs
            .get(&item.name)
            .with_context(|| format!("missing ID-TLV struct {}", item.name))?;
        if spec.since_minor > max_minor || spec.fields.len() != item.fields.len() {
            bail!(
                "{}: ID-TLV field inventory or introduction minor is invalid",
                item.name
            );
        }
        let mut ids = BTreeSet::new();
        for field in &item.fields {
            let slot = spec
                .fields
                .get(&field.name)
                .with_context(|| format!("missing ID-TLV field {}.{}", item.name, field.name))?;
            if slot.id == 0 || !ids.insert(slot.id) {
                bail!(
                    "{}.{}: field ID must be positive and unique",
                    item.name,
                    field.name
                );
            }
            if slot.presence != expected_presence(field) {
                bail!(
                    "{}.{}: ID-TLV presence differs from its Rust type/default",
                    item.name,
                    field.name
                );
            }
            if slot.since_minor < spec.since_minor
                || slot.since_minor > max_minor
                || (slot.since_minor > spec.since_minor && slot.presence == Presence::Required)
            {
                bail!(
                    "{}.{}: minor additions must be optional or defaulted",
                    item.name,
                    field.name
                );
            }
        }
    }
    for item in &model.enums {
        let spec = schema
            .enums
            .get(&item.name)
            .with_context(|| format!("missing ID-TLV enum {}", item.name))?;
        if spec.since_minor > max_minor || spec.variants.len() != item.variants.len() {
            bail!(
                "{}: ID-TLV variant inventory or introduction minor is invalid",
                item.name
            );
        }
        let mut ids = BTreeSet::new();
        for variant in &item.variants {
            let slot = spec.variants.get(&variant.rust).with_context(|| {
                format!("missing ID-TLV variant {}.{}", item.name, variant.rust)
            })?;
            if slot.id == 0 || !ids.insert(slot.id) {
                bail!(
                    "{}.{}: enum ID must be positive and unique",
                    item.name,
                    variant.rust
                );
            }
            if slot.since_minor < spec.since_minor || slot.since_minor > max_minor {
                bail!(
                    "{}.{}: invalid enum introduction minor",
                    item.name,
                    variant.rust
                );
            }
        }
    }
    Ok(())
}

pub(super) fn generate(root: &Path, model: &Model, schema: &Schema, check: bool) -> Result<bool> {
    let mut rust = String::from(
        "// @generated by `cargo xtask gen` from contract/id_tlv.toml. Do not edit.\n\n",
    );
    rust.push_str("#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum Presence { Required, Optional, Defaulted }\n");
    rust.push_str(
        "#[derive(Debug, Clone, Copy, PartialEq, Eq)]\npub enum Openness { Closed, Open }\n",
    );
    rust.push_str("pub struct Field { pub name: &'static str, pub id: u32, pub presence: Presence, pub since_minor: u16 }\n");
    rust.push_str(
        "pub struct Variant { pub name: &'static str, pub id: u32, pub since_minor: u16 }\n",
    );
    rust.push_str("pub struct Struct { pub name: &'static str, pub since_minor: u16, pub fields: &'static [Field] }\n");
    rust.push_str("pub struct Enum { pub name: &'static str, pub since_minor: u16, pub openness: Openness, pub variants: &'static [Variant] }\n");
    rust.push_str("pub const STRUCTS: &[Struct] = &[\n");
    for item in &model.structs {
        render_struct(&mut rust, item, &schema.structs[&item.name]);
    }
    rust.push_str("];\npub const ENUMS: &[Enum] = &[\n");
    for item in &model.enums {
        render_enum(&mut rust, item, &schema.enums[&item.name]);
    }
    rust.push_str("];\n");
    let rust = crate::format_with(root, "id_tlv.rs", "rustfmt", &["--edition", "2024"], &rust)?;
    crate::emit(
        root,
        "crates/remote-exec-proto/src/generated/id_tlv.rs",
        &rust,
        check,
    )
}

fn render_struct(out: &mut String, item: &StructDef, spec: &StructSchema) {
    out.push_str(&format!(
        "Struct {{ name: {:?}, since_minor: {}, fields: &[\n",
        item.name, spec.since_minor
    ));
    let mut fields: Vec<_> = item.fields.iter().collect();
    fields.sort_by_key(|field| spec.fields[&field.name].id);
    for field in fields {
        let slot = &spec.fields[&field.name];
        out.push_str(&format!(
            "Field {{ name: {:?}, id: {}, presence: Presence::{:?}, since_minor: {} }},\n",
            field.name, slot.id, slot.presence, slot.since_minor
        ));
    }
    out.push_str("] },\n");
}

fn render_enum(out: &mut String, item: &EnumDef, spec: &EnumSchema) {
    out.push_str(&format!(
        "Enum {{ name: {:?}, since_minor: {}, openness: Openness::{:?}, variants: &[\n",
        item.name, spec.since_minor, spec.openness
    ));
    for variant in &item.variants {
        let slot = &spec.variants[&variant.rust];
        out.push_str(&format!(
            "Variant {{ name: {:?}, id: {}, since_minor: {} }},\n",
            variant.rust, slot.id, slot.since_minor
        ));
    }
    out.push_str("] },\n");
}

#[cfg(test)]
mod tests {
    use super::super::parse_struct;
    use super::*;

    const SOURCE: &str = r#"pub struct Sample {
        pub name: String,
        #[serde(default, skip_serializing_if = "Option::is_none")]
        pub count: Option<u64>,
        #[serde(default)]
        pub enabled: bool,
    }"#;
    const SCHEMA: &str = r#"
        [struct.Sample]
        [struct.Sample.fields.name]
        id = 3
        presence = "required"
        [struct.Sample.fields.count]
        id = 1
        presence = "optional"
        [struct.Sample.fields.enabled]
        id = 2
        presence = "defaulted"
        [enum]
    "#;

    fn model() -> Model {
        Model {
            structs: vec![parse_struct(&syn::parse_str(SOURCE).unwrap()).unwrap()],
            enums: vec![],
        }
    }

    #[test]
    fn ids_are_explicit_and_independent_of_source_order() {
        let model = model();
        let schema: Schema = toml::from_str(SCHEMA).unwrap();
        validate(&schema, &model, 0).unwrap();
        let mut output = String::new();
        render_struct(&mut output, &model.structs[0], &schema.structs["Sample"]);
        assert!(
            output.find("name: \"count\", id: 1").unwrap()
                < output.find("name: \"name\", id: 3").unwrap()
        );
    }

    #[test]
    fn rejects_duplicate_zero_missing_and_incorrect_presence() {
        for broken in [
            SCHEMA.replace("id = 3", "id = 1"),
            SCHEMA.replace("id = 3", "id = 0"),
            SCHEMA.replace("fields.name", "fields.renamed"),
            SCHEMA.replace("presence = \"required\"", "presence = \"optional\""),
        ] {
            let schema: Schema = toml::from_str(&broken).unwrap();
            assert!(validate(&schema, &model(), 0).is_err(), "{broken}");
        }
    }

    #[test]
    fn compatible_minor_additions_cannot_make_old_fields_required() {
        let mut schema: Schema = toml::from_str(SCHEMA).unwrap();
        schema
            .structs
            .get_mut("Sample")
            .unwrap()
            .fields
            .get_mut("name")
            .unwrap()
            .since_minor = 1;
        assert!(validate(&schema, &model(), 1).is_err());
        schema
            .structs
            .get_mut("Sample")
            .unwrap()
            .fields
            .get_mut("name")
            .unwrap()
            .since_minor = 0;
        schema
            .structs
            .get_mut("Sample")
            .unwrap()
            .fields
            .get_mut("count")
            .unwrap()
            .since_minor = 1;
        assert!(validate(&schema, &model(), 0).is_err());
        validate(&schema, &model(), 1).unwrap();
        schema.structs.get_mut("Sample").unwrap().since_minor = 1;
        assert!(validate(&schema, &model(), 1).is_err());
    }
}
