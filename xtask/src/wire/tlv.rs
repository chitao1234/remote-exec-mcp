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
    /// Codec storage policy only; this does not change the wire layout.
    #[serde(default)]
    owned_payload: Option<String>,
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

impl Schema {
    pub(super) fn field_id(&self, record: &str, field: &str) -> Option<u32> {
        Some(self.structs.get(record)?.fields.get(field)?.id)
    }

    pub(super) fn introduction_minor(&self, name: &str) -> Option<u16> {
        self.structs
            .get(name)
            .map(|spec| spec.since_minor)
            .or_else(|| self.enums.get(name).map(|spec| spec.since_minor))
    }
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
        if let Some(payload) = &spec.owned_payload {
            let selected = item
                .fields
                .iter()
                .find(|field| &field.name == payload)
                .with_context(|| format!("{}: missing owned_payload {payload}", item.name))?;
            if item.newtype
                || selected.optional
                || !matches!(selected.ty, super::TypeRef::String | super::TypeRef::Blob)
                || spec.fields[payload].presence != Presence::Required
                || spec.fields[payload].since_minor != spec.since_minor
            {
                bail!(
                    "{}: owned_payload must be a baseline required string or bytes field of a named struct",
                    item.name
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

/// Exercise nonzero evolution through the production renderers without changing
/// the live protocol's supported minor range or adding test types to its schema.
pub(super) fn generate_minor_fixture(root: &Path, check: bool) -> Result<bool> {
    const FIXTURES: &str = "crates/remote-exec-proto/tests/fixtures";
    let source = fs::read_to_string(root.join(FIXTURES).join("minor_evolution_types.rs"))?;
    let mut model = Model::default();
    super::collect_source(&mut model, &source, "minor_fixture")?;
    super::validate(&model)?;
    let schema: Schema = toml::from_str(&fs::read_to_string(
        root.join(FIXTURES).join("minor_evolution.toml"),
    )?)?;
    validate(&schema, &model, 1)?;

    let mut types = String::from(
        "// @generated by `cargo xtask gen`. Do not edit.\n#pragma once\n#include \"generated/wire_types.h\"\nnamespace remote_exec { namespace wire {\n",
    );
    for item in super::order(&model)? {
        match item {
            super::OrderedItem::Struct(item) => super::render_struct_type(&mut types, item),
            super::OrderedItem::Enum(item) => super::render_enum_type(&mut types, item),
        }
    }
    types.push_str("} } // namespace remote_exec::wire\n");
    let (rust, cpp) = typed::render(&model, &schema, "minor_fixture_types.h")?;
    let outputs = [
        (
            "minor_fixture_types.h",
            "crates/remote-exec-daemon-cpp/tests/generated/minor_fixture_types.h",
            "clang-format",
            ["-i", "-style=file"],
            types,
        ),
        (
            "minor_fixture_tlv.h",
            "crates/remote-exec-daemon-cpp/tests/generated/minor_fixture_tlv.h",
            "clang-format",
            ["-i", "-style=file"],
            cpp,
        ),
        (
            "minor_fixture_tlv.rs",
            "crates/remote-exec-proto/tests/fixtures/generated_minor_tlv.rs",
            "rustfmt",
            ["--edition", "2024"],
            rust,
        ),
    ];
    let mut ok = true;
    for (name, path, formatter, args, text) in outputs {
        let formatted = crate::format_with(root, name, formatter, &args, &text)?;
        ok &= crate::emit(root, path, &formatted, check)?;
    }
    Ok(ok)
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
    fn owned_payload_requires_a_real_required_text_or_binary_field() {
        for payload in ["missing", "count", "enabled"] {
            let mut schema: Schema = toml::from_str(SCHEMA).unwrap();
            schema.structs.get_mut("Sample").unwrap().owned_payload = Some(payload.into());
            assert!(validate(&schema, &model(), 0).is_err(), "{payload}");
        }
        let mut schema: Schema = toml::from_str(SCHEMA).unwrap();
        let record = schema.structs.get_mut("Sample").unwrap();
        record.owned_payload = Some("name".into());
        validate(&schema, &model(), 0).unwrap();
        // Baseline is relative to the record's introduction, not always zero.
        let record = schema.structs.get_mut("Sample").unwrap();
        record.since_minor = 1;
        for field in record.fields.values_mut() {
            field.since_minor = 1;
        }
        validate(&schema, &model(), 1).unwrap();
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

    #[test]
    fn typed_renderer_rejects_open_enums_without_unknown_storage() {
        let mut model = Model::default();
        super::super::collect_source(&mut model, "pub enum Mode { Existing }", "fixture").unwrap();
        let schema: Schema = toml::from_str(
            r#"
            [struct]
            [enum.Mode]
            openness = "open"
            [enum.Mode.variants.Existing]
            id = 1
            "#,
        )
        .unwrap();
        validate(&schema, &model, 0).unwrap();
        let error = typed::render(&model, &schema, "fixture.h").unwrap_err();
        assert!(
            error.to_string().contains("unknown numeric representation"),
            "{error}"
        );
    }

    #[test]
    fn unsupported_fields_are_rejected_before_rendering() {
        for (source, expected) in [
            (
                "pub struct Bad { pub value: usize }",
                "platform-sized integers",
            ),
            (
                "pub struct Bad { pub values: Vec<Option<u32>> }",
                "Option is only supported as a direct field wrapper",
            ),
            ("pub struct Bad { pub values: Vec<Vec<u32>> }", "nested Vec"),
            (
                "pub struct Bad { pub values: [u32; 4] }",
                "only [u8; N] arrays",
            ),
        ] {
            let mut model = Model::default();
            let error = super::super::collect_source(&mut model, source, "fixture")
                .and_then(|()| super::super::validate(&model))
                .unwrap_err();
            assert!(error.to_string().contains(expected), "{source}: {error}");
        }
    }
}
