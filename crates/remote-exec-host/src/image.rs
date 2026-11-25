use std::fmt::Display;
use std::io::{Cursor, ErrorKind, Seek, SeekFrom, Write};
use std::path::Path;
use std::sync::Arc;

use image::{DynamicImage, ImageDecoder, ImageFormat, ImageReader, Limits};
use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::rpc::{ImageReadRequest, ImageReadResponse};

use crate::AppState;
use crate::error::ImageError;
use crate::path_authority::PathAuthority;
use crate::sandbox::SandboxAccess;
use tokio::io::AsyncReadExt;

pub const MAX_IMAGE_BYTES: u64 = 20 * 1024 * 1024;
const MAX_SOURCE_BYTES: u64 = 16 * 1024 * 1024;
const MAX_DIMENSION: u32 = 8000;
const MAX_PIXELS: u64 = 16 * 1024 * 1024;
const MAX_DECODE_BYTES: u64 = 128 * 1024 * 1024;

pub async fn read_image_local(
    state: Arc<AppState>,
    req: ImageReadRequest,
) -> Result<ImageReadResponse, ImageError> {
    tracing::info!(
        target = %state.config.target,
        path = %req.path,
        detail = req.detail.as_deref().unwrap_or("default"),
        has_workdir = req.workdir.is_some(),
        "image_read received"
    );
    let cwd = crate::exec::resolve_workdir_for_operation(&state, req.workdir.as_deref()).map_err(
        |err| {
            ImageError::internal(err.to_string())
                .with_fact("phase", ExtensionValue::string("workdir"))
        },
    )?;
    let authority = PathAuthority::for_state(&state);
    let resolved_path = authority
        .resolve_from(cwd.path(), &req.path, SandboxAccess::Read)
        .map_err(ImageError::from)?;
    let path = resolved_path.path();
    let metadata = authority
        .stat(&resolved_path)
        .await
        .map_err(|err| metadata_error(path, err))?;
    if !metadata.is_file() {
        return Err(
            ImageError::not_file(format!("image path `{}` is not a file", path.display()))
                .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
                .with_fact("phase", ExtensionValue::string("metadata")),
        );
    }

    check_bytes(path, metadata.len(), MAX_IMAGE_BYTES)?;
    let mut file = authority
        .open_read(&resolved_path)
        .await
        .map_err(|err| read_error(path, err))?;
    let metadata = file.metadata().await.map_err(|err| read_error(path, err))?;
    check_bytes(path, metadata.len(), MAX_IMAGE_BYTES)?;
    let mut bytes = crate::bounded_read::read_up_to(&mut file, 32)
        .await
        .map_err(|err| read_error(path, err))?;
    let format = source_format(path, &bytes)?;
    let limit = if passthrough_format(format) {
        MAX_IMAGE_BYTES
    } else {
        MAX_SOURCE_BYTES
    };
    check_bytes(path, metadata.len(), limit)?;
    bytes.reserve_exact((metadata.len() as usize).saturating_sub(bytes.len()));
    // Metadata is only an early rejection. The actual read has its own budget
    // so a growing file cannot turn this into an unbounded allocation.
    let mut remaining = (&mut file).take(limit + 1 - bytes.len() as u64);
    remaining
        .read_to_end(&mut bytes)
        .await
        .map_err(|err| read_error(path, err))?;
    check_bytes(path, bytes.len() as u64, limit)?;
    let (format, mut rendered_bytes) = render_image_bytes(path, bytes, format)?;
    // A growing source or encoder can cross a geometric allocation boundary.
    // Compact only that oversized backing; ordinary reads keep their allocation.
    if rendered_bytes.capacity() > MAX_IMAGE_BYTES as usize {
        rendered_bytes.shrink_to_fit();
    }
    let mime_type = image_mime(format)?;
    tracing::info!(
        target = %state.config.target,
        path = %path.display(),
        detail = req.detail.as_deref().unwrap_or("default"),
        image_bytes = rendered_bytes.len(),
        "image_read completed"
    );

    Ok(ImageReadResponse {
        mime_type: mime_type.into(),
        bytes: remote_exec_proto::id_tlv::value::Binary(rendered_bytes),
        detail: req.detail,
    })
}

fn passthrough_format(format: ImageFormat) -> bool {
    matches!(
        format,
        ImageFormat::Png | ImageFormat::Jpeg | ImageFormat::WebP
    )
}

fn process_error(path: &Path, err: impl Display) -> ImageError {
    ImageError::decode_failed(format!(
        "unable to process image at `{}`: {err}",
        path.display()
    ))
    .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
    .with_fact("phase", ExtensionValue::string("decode"))
}

fn decode_error(path: &Path, err: image::ImageError) -> ImageError {
    match err {
        image::ImageError::Limits(_) => ImageError::limit_exceeded("")
            .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
            .with_fact("phase", ExtensionValue::string("decode"))
            .with_fact("limit_resource", ExtensionValue::string("decoder")),
        _ => process_error(path, err),
    }
}

fn metadata_error(path: &Path, err: std::io::Error) -> ImageError {
    let error = if err.kind() == ErrorKind::NotFound {
        ImageError::missing(format!(
            "unable to locate image at `{}`: {err}",
            path.display()
        ))
    } else {
        ImageError::internal(format!(
            "unable to access image at `{}`: {err}",
            path.display()
        ))
    };
    error
        .with_io(err)
        .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
        .with_fact("phase", ExtensionValue::string("metadata"))
}

fn read_error(path: &Path, err: std::io::Error) -> ImageError {
    ImageError::internal(format!(
        "unable to read image at `{}`: {err}",
        path.display()
    ))
    .with_io(err)
    .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
    .with_fact("phase", ExtensionValue::string("read"))
}

fn check_bytes(path: &Path, bytes: u64, limit: u64) -> Result<(), ImageError> {
    if bytes > limit {
        return Err(ImageError::limit_exceeded(format!(
            "image `{}` exceeds its {limit}-byte image limit",
            path.display()
        ))
        .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
        .with_fact("actual_bytes", ExtensionValue::uint(bytes))
        .with_fact("limit_bytes", ExtensionValue::uint(limit))
        .with_fact("limit_resource", ExtensionValue::string("source_bytes"))
        .with_fact("phase", ExtensionValue::string("read")));
    }
    Ok(())
}

struct ImageOutput {
    bytes: Cursor<Vec<u8>>,
    exceeded: bool,
}

impl Write for ImageOutput {
    fn write(&mut self, bytes: &[u8]) -> std::io::Result<usize> {
        if bytes.len() as u64 > MAX_IMAGE_BYTES.saturating_sub(self.bytes.position()) {
            self.exceeded = true;
            return Err(std::io::Error::other(
                "encoded image exceeds image byte limit",
            ));
        }
        self.bytes.write(bytes)
    }
    fn flush(&mut self) -> std::io::Result<()> {
        Ok(())
    }
}

impl Seek for ImageOutput {
    fn seek(&mut self, position: SeekFrom) -> std::io::Result<u64> {
        self.bytes.seek(position)
    }
}

fn encode_processed_image(path: &Path, image: &DynamicImage) -> Result<Vec<u8>, ImageError> {
    let mut out = ImageOutput {
        bytes: Cursor::new(Vec::new()),
        exceeded: false,
    };
    let result = image.write_to(&mut out, ImageFormat::Png);
    if out.exceeded {
        return Err(ImageError::limit_exceeded(format!(
            "encoded image `{}` exceeds {MAX_IMAGE_BYTES} bytes",
            path.display()
        ))
        .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
        .with_fact("phase", ExtensionValue::string("encode"))
        .with_fact("limit_bytes", ExtensionValue::uint(MAX_IMAGE_BYTES))
        .with_fact("limit_resource", ExtensionValue::string("encoded_bytes")));
    }
    result.map_err(|err| {
        ImageError::internal(format!(
            "unable to encode image at `{}`: {err}",
            path.display()
        ))
        .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
        .with_fact("phase", ExtensionValue::string("encode"))
    })?;
    Ok(out.bytes.into_inner())
}

fn source_format(path: &Path, bytes: &[u8]) -> Result<ImageFormat, ImageError> {
    Ok(match image::guess_format(bytes) {
        Ok(format) => format,
        Err(err) => match ImageFormat::from_path(path) {
            Ok(ImageFormat::Tga) => ImageFormat::Tga,
            _ => return Err(process_error(path, err)),
        },
    })
}

fn render_image_bytes(
    path: &Path,
    bytes: Vec<u8>,
    source_format: ImageFormat,
) -> Result<(ImageFormat, Vec<u8>), ImageError> {
    let mut limits = Limits::default();
    limits.max_image_width = Some(MAX_DIMENSION);
    limits.max_image_height = Some(MAX_DIMENSION);
    limits.max_alloc = Some(MAX_DECODE_BYTES);
    let mut reader = ImageReader::with_format(Cursor::new(bytes.as_slice()), source_format);
    reader.limits(limits);
    let decoder = reader
        .into_decoder()
        .map_err(|err| decode_error(path, err))?;
    let (width, height) = decoder.dimensions();
    if width == 0 || height == 0 {
        return Err(process_error(path, "empty image dimensions"));
    }
    if width > MAX_DIMENSION
        || height > MAX_DIMENSION
        || u64::from(width) * u64::from(height) > MAX_PIXELS
        || decoder.total_bytes() > MAX_DECODE_BYTES
    {
        let resource = if width > MAX_DIMENSION || height > MAX_DIMENSION {
            "max_dimension"
        } else if u64::from(width) * u64::from(height) > MAX_PIXELS {
            "max_pixels"
        } else {
            "max_decode_bytes"
        };
        let limit = match resource {
            "max_dimension" => u64::from(MAX_DIMENSION),
            "max_pixels" => MAX_PIXELS,
            _ => MAX_DECODE_BYTES,
        };
        let failure = ImageError::limit_exceeded("")
            .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
            .with_fact("phase", ExtensionValue::string("decode"))
            .with_fact("limit_resource", ExtensionValue::string(resource))
            .with_fact("width", ExtensionValue::uint(u64::from(width)))
            .with_fact("height", ExtensionValue::uint(u64::from(height)));
        return Err(if resource == "max_decode_bytes" {
            failure.with_fact("limit_bytes", ExtensionValue::uint(limit))
        } else {
            failure.with_fact("limit", ExtensionValue::uint(limit))
        });
    }
    if passthrough_format(source_format) {
        drop(decoder);
        return Ok((source_format, bytes));
    }

    let image = DynamicImage::from_decoder(decoder).map_err(|err| decode_error(path, err))?;
    let rendered_bytes = encode_processed_image(path, &image)?;
    Ok((ImageFormat::Png, rendered_bytes))
}

fn image_mime(format: ImageFormat) -> Result<&'static str, ImageError> {
    let mime = match format {
        ImageFormat::Png => "image/png",
        ImageFormat::Jpeg => "image/jpeg",
        ImageFormat::WebP => "image/webp",
        ImageFormat::Gif => "image/gif",
        other => {
            return Err(ImageError::internal(format!(
                "unexpected output image format `{other:?}`"
            ))
            .with_fact("phase", ExtensionValue::string("encode")));
        }
    };

    Ok(mime)
}

#[cfg(test)]
mod tests {
    use std::io::{Cursor, Seek, SeekFrom, Write};

    use remote_exec_proto::id_tlv::extensions::ExtensionValue;

    use super::{ImageOutput, MAX_IMAGE_BYTES};

    #[test]
    fn png_encoding_reports_an_output_limit_for_incompressible_pixels() {
        let (width, height) = (2560, 2304);
        let mut pixels = vec![0; width * height * 4];
        let mut random = 0x93a1_7d2bu32;
        for pixel in pixels.chunks_exact_mut(4) {
            random ^= random << 13;
            random ^= random >> 17;
            random ^= random << 5;
            pixel.copy_from_slice(&random.to_le_bytes());
        }
        let image = image::RgbaImage::from_raw(width as u32, height as u32, pixels).unwrap();
        let error = super::encode_processed_image(
            std::path::Path::new("converted.tga"),
            &image::DynamicImage::ImageRgba8(image),
        )
        .unwrap_err();
        assert_eq!(
            error.code(),
            remote_exec_proto::rpc::RpcErrorCode::ImageLimitExceeded
        );
        assert!(error.to_string().contains("encoded image"));
        let host_error: crate::error::HostRpcError = error.into();
        assert_eq!(
            host_error
                .details
                .get("limit_resource")
                .and_then(ExtensionValue::as_str),
            Some("encoded_bytes")
        );
        assert_eq!(
            host_error
                .details
                .get("phase")
                .and_then(ExtensionValue::as_str),
            Some("encode")
        );
    }

    #[test]
    fn source_byte_limit_keeps_path_and_byte_budget_facts() {
        let path = std::path::Path::new("large.png");
        let error = super::check_bytes(path, 11, 10).unwrap_err();
        let host_error: crate::error::HostRpcError = error.into();
        assert_eq!(
            host_error
                .details
                .get("path")
                .and_then(ExtensionValue::as_str),
            Some("large.png")
        );
        assert_eq!(
            host_error
                .details
                .get("limit_resource")
                .and_then(ExtensionValue::as_str),
            Some("source_bytes")
        );
        assert_eq!(
            host_error
                .details
                .get("limit_bytes")
                .and_then(ExtensionValue::as_uint),
            Some(10)
        );
    }

    #[test]
    fn image_encoding_budget_checks_seeked_writes_before_growing_the_output() {
        let mut output = ImageOutput {
            bytes: Cursor::new(Vec::new()),
            exceeded: false,
        };
        output.seek(SeekFrom::Start(MAX_IMAGE_BYTES)).unwrap();
        assert!(output.write_all(b"x").is_err());
        assert!(output.exceeded);
        assert!(output.bytes.get_ref().is_empty());
        output.seek(SeekFrom::Start(0)).unwrap();
        output.write_all(b"ok").unwrap();
        assert_eq!(output.bytes.into_inner(), b"ok");
    }
}
