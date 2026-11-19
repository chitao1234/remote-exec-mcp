use anyhow::{Context, anyhow};

/// Edit one root string without serializing the surrounding configuration.
/// Parsed spans keep comments, mixed line endings, and string contents intact.
pub fn set_top_level_string(text: &str, key: &str, value: &str) -> anyhow::Result<String> {
    let document = toml_edit::ImDocument::parse(text).context("parsing config")?;
    let encoded = toml_edit::Value::from(value).to_string();
    if let Some(item) = document.get(key) {
        let value = item
            .as_value()
            .filter(|value| value.is_str())
            .ok_or_else(|| anyhow!("config key {key} must be a string"))?;
        let span = value
            .span()
            .ok_or_else(|| anyhow!("missing source span for config key {key}"))?;
        let mut updated = text.to_owned();
        updated.replace_range(span, &encoded);
        return Ok(updated);
    }

    let newline = match text.find('\n') {
        Some(end) if text[..end].ends_with('\r') => "\r\n",
        _ => "\n",
    };
    let bom = if text.starts_with('\u{feff}') { 3 } else { 0 };
    let mut insertion = bom;
    for line in text[bom..].split_inclusive('\n') {
        let content = line.trim_matches([' ', '\t', '\r', '\n']);
        if !content.is_empty() && !content.starts_with('#') {
            break;
        }
        insertion += line.len();
    }

    let mut updated = String::with_capacity(text.len() + key.len() + encoded.len() + 8);
    updated.push_str(&text[..insertion]);
    // A comment-only file may end in an unterminated line. Separate the new
    // assignment while retaining the original file's lack of a final newline.
    if insertion > bom && !text[..insertion].ends_with('\n') {
        updated.push_str(newline);
    }
    updated.push_str(&toml_edit::Key::new(key).to_string());
    updated.push_str(" = ");
    updated.push_str(&encoded);
    if insertion < text.len() || text.ends_with('\n') || text.len() == bom {
        updated.push_str(newline);
    }
    updated.push_str(&text[insertion..]);
    Ok(updated)
}

#[cfg(test)]
mod tests {
    use super::set_top_level_string;

    #[test]
    fn replacing_a_string_preserves_every_byte_outside_its_value() {
        for (key, empty) in [
            ("broker_id", "\"\""),
            ("\"broker_id\"", "''"),
            ("\"broker_\\u0069d\"", "\"\"\"\r\n\"\"\""),
        ] {
            for newline in ["\n", "\r\n"] {
                for final_newline in ["", newline] {
                    let prefix = format!("\u{feff}# header{newline}{key}\t=  ");
                    let suffix = format!(
                        " # inline{newline}payload = '''\r\nkeep\r\nmixed\n'''{newline}[extra]{newline}broker_id = 'nested'{final_newline}"
                    );
                    let original = format!("{prefix}{empty}{suffix}");
                    let updated = set_top_level_string(&original, "broker_id", "new-id").unwrap();
                    assert_eq!(updated, format!("{prefix}\"new-id\"{suffix}"));
                    let parsed = toml_edit::ImDocument::parse(updated.as_str()).unwrap();
                    assert_eq!(parsed["broker_id"].as_str(), Some("new-id"));
                    assert_eq!(parsed["extra"]["broker_id"].as_str(), Some("nested"));
                }
            }
        }
    }

    #[test]
    fn inserting_a_root_string_keeps_headers_nested_keys_and_eof() {
        for newline in ["\n", "\r\n"] {
            for final_newline in ["", newline] {
                let prefix = format!("\u{feff}# header{newline}{newline}");
                let suffix = format!(
                    "[extra]{newline}broker_id = 'nested'\ncontent = '''\r\nkeep\r\n'''{final_newline}"
                );
                let updated =
                    set_top_level_string(&format!("{prefix}{suffix}"), "broker_id", "new-id")
                        .unwrap();
                assert_eq!(
                    updated,
                    format!("{prefix}broker_id = \"new-id\"{newline}{suffix}")
                );
                let parsed = toml_edit::ImDocument::parse(updated.as_str()).unwrap();
                assert_eq!(parsed["broker_id"].as_str(), Some("new-id"));
                assert_eq!(parsed["extra"]["broker_id"].as_str(), Some("nested"));
            }
        }
    }

    #[test]
    fn insertion_handles_empty_and_comment_only_files() {
        for (text, expected) in [
            ("", "broker_id = \"new-id\"\n"),
            ("\u{feff}", "\u{feff}broker_id = \"new-id\"\n"),
            ("# header", "# header\nbroker_id = \"new-id\""),
            ("# header\r\n", "# header\r\nbroker_id = \"new-id\"\r\n"),
        ] {
            assert_eq!(
                set_top_level_string(text, "broker_id", "new-id").unwrap(),
                expected
            );
        }
    }

    #[test]
    fn replacing_the_last_value_keeps_its_original_terminator() {
        for ending in ["", "\n", "\r\n"] {
            let text = format!("# header\r\nbroker_id = ''{ending}");
            assert_eq!(
                set_top_level_string(&text, "broker_id", "new-id").unwrap(),
                format!("# header\r\nbroker_id = \"new-id\"{ending}")
            );
        }
    }

    #[test]
    fn edit_rejects_invalid_toml_and_non_string_root_items() {
        for text in ["broker_id =", "broker_id = 1", "[broker_id]\n"] {
            assert!(set_top_level_string(text, "broker_id", "new-id").is_err());
        }
    }
}
