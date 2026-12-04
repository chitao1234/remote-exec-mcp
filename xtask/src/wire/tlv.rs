//! Stable ID assignments are reviewed source data, never regenerated from order.
use super::{EnumDef, FieldDef, Model, StructDef};
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::path::Path;

use anyhow::{Context, Result, bail};
use serde::Deserialize;

mod c;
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
    // Retired trailing fields still required by older receivers.
    #[serde(default)]
    legacy_u64: Vec<LegacyU64>,
}

#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
struct LegacyU64 {
    id: u32,
    value: u64,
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
        let mut last = ids.last().copied().unwrap_or_default();
        for field in &spec.legacy_u64 {
            if item.newtype || field.id <= last {
                bail!(
                    "{}: legacy field IDs must follow active IDs in order",
                    item.name
                );
            }
            last = field.id;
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

pub(super) fn generate(
    root: &Path,
    contract: &crate::Contract,
    model: &Model,
    schema: &Schema,
    check: bool,
) -> Result<bool> {
    let typed_ok = typed::generate(root, model, schema, check)?;
    let c_ok = c::generate(root, contract, model, schema, check)?;
    Ok(typed_ok && c_ok)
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
    let (rust, cpp) = typed::render_with_policy(
        &model,
        &schema,
        "minor_fixture_types.h",
        |name| match name {
            "BorrowRecord" => typed::CodecPolicy {
                owned_payload: Some("text"),
                rust_view: true,
                cpp_view: true,
                ..Default::default()
            },
            _ => Default::default(),
        },
    )?;
    let outputs = [
        (
            "crates/remote-exec-daemon-cpp/tests/generated/minor_fixture_types.h",
            true,
            types,
        ),
        (
            "crates/remote-exec-daemon-cpp/tests/generated/minor_fixture_tlv.h",
            true,
            cpp,
        ),
        (
            "crates/remote-exec-proto/tests/fixtures/generated_minor_tlv.rs",
            false,
            rust,
        ),
    ];
    let mut ok = true;
    for (path, clang, text) in outputs {
        let formatted = if clang {
            crate::format_clang(root, path, &text)?
        } else {
            crate::format_with(
                root,
                "minor_fixture_tlv.rs",
                "rustfmt",
                &["--edition", "2024"],
                &text,
            )?
        };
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
    fn codec_storage_policy_is_not_part_of_the_wire_schema() {
        for policy in ["owned_payload = \"name\"", "borrowed_view = true"] {
            let schema = SCHEMA.replace("[struct.Sample]", &format!("[struct.Sample]\n{policy}"));
            assert!(toml::from_str::<Schema>(&schema).is_err());
        }
    }

    #[test]
    fn codec_payloads_require_a_baseline_required_text_or_binary_field() {
        let model = model();
        let mut schema: Schema = toml::from_str(SCHEMA).unwrap();
        let spec = schema.structs.get_mut("Sample").unwrap();
        for payload in ["missing", "count", "enabled"] {
            assert!(typed::validate_payload(&model.structs[0], spec, payload).is_err());
        }
        typed::validate_payload(&model.structs[0], spec, "name").unwrap();
        spec.since_minor = 1;
        for field in spec.fields.values_mut() {
            field.since_minor = 1;
        }
        typed::validate_payload(&model.structs[0], spec, "name").unwrap();
        spec.fields.get_mut("name").unwrap().since_minor = 2;
        assert!(typed::validate_payload(&model.structs[0], spec, "name").is_err());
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
