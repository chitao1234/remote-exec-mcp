//! Stable ID assignments are reviewed source data, never regenerated from order.
use super::{EnumDef, FieldDef, Model, StructDef};
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::path::Path;

use anyhow::{Context, Result, bail};
use serde::Deserialize;

mod typed;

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
    typed::generate(root, model, schema, check)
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
            ..Model::default()
        }
    }

    #[test]
    fn ids_are_explicit_and_independent_of_source_order() {
        let model = model();
        let schema: Schema = toml::from_str(SCHEMA).unwrap();
        validate(&schema, &model, 0).unwrap();
        assert_eq!(schema.structs["Sample"].fields["name"].id, 3);
        assert_eq!(schema.structs["Sample"].fields["count"].id, 1);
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
