use std::io::Write;
use std::path::Path;

use anyhow::Context;
use base64::Engine;

use crate::ToolResponse;

pub fn emit_response(response: &ToolResponse, json: bool) -> anyhow::Result<()> {
    if json {
        let mut output = std::io::stdout().lock();
        serde_json::to_writer_pretty(&mut output, response).context("serializing CLI response")?;
        writeln!(output).context("writing CLI response")?;
        return Ok(());
    }

    let text = response.text_output();
    if text.is_empty() {
        return Ok(());
    }
    if response.is_error {
        eprintln!("{text}");
    } else {
        println!("{text}");
    }

    Ok(())
}

pub fn emit_view_image_response(
    response: &ToolResponse,
    json: bool,
    output_path: Option<&Path>,
) -> anyhow::Result<()> {
    if json {
        return emit_response(response, true);
    }

    if response.is_error {
        return emit_response(response, false);
    }

    if let Some(path) = output_path {
        println!("Wrote image to {}", path.display());
        return Ok(());
    }

    if let Some(image_url) = response.first_image_url() {
        println!("{image_url}");
    }

    Ok(())
}

pub async fn write_image_output(response: &ToolResponse, out: &Path) -> anyhow::Result<()> {
    let image_url = response
        .first_image_url()
        .context("view_image response did not include an image payload")?;
    let bytes = decode_data_url(image_url)?;
    tokio::fs::write(out, bytes)
        .await
        .with_context(|| format!("writing {}", out.display()))?;
    Ok(())
}

pub fn decode_data_url(image_url: &str) -> anyhow::Result<Vec<u8>> {
    let (metadata, payload) = image_url
        .split_once(',')
        .context("image payload was not a valid data URL")?;
    anyhow::ensure!(
        metadata.starts_with("data:") && metadata.ends_with(";base64"),
        "image payload was not a base64 data URL"
    );
    base64::engine::general_purpose::STANDARD
        .decode(payload)
        .context("decoding image data URL")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn invalid_image_payload_preserves_existing_output() {
        let temp = tempfile::tempdir().unwrap();
        let output = temp.path().join("image.png");
        for (image_url, expected_error) in [
            (None, "did not include an image payload"),
            (Some("not-a-data-url"), "not a valid data URL"),
            (Some("data:image/png,AAAA"), "not a base64 data URL"),
            (
                Some("https://example.invalid/;base64,AAAA"),
                "not a base64 data URL",
            ),
            (Some("data:image/png;base64,%%%"), "decoding image data URL"),
        ] {
            std::fs::write(&output, b"existing image").unwrap();
            let response = ToolResponse {
                is_error: false,
                structured_content: serde_json::Value::Null,
                raw_content: image_url
                    .map(|image_url| {
                        serde_json::json!({ "type": "input_image", "image_url": image_url })
                    })
                    .into_iter()
                    .collect(),
            };
            let error = write_image_output(&response, &output).await.unwrap_err();
            assert!(error.to_string().contains(expected_error), "{error:#}");
            assert_eq!(std::fs::read(&output).unwrap(), b"existing image");
        }
    }
}
