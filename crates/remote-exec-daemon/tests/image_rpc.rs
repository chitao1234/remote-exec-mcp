mod support;

#[cfg(unix)]
use std::os::unix::fs::PermissionsExt;
use std::path::Path;

use image::{GenericImageView, ImageFormat};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{ImageReadRequest, ImageReadResponse};
use remote_exec_test_support::images::{blank_png, large_png, png_at_file_size};
use support::test_helpers::DEFAULT_TEST_TARGET;

async fn write_png(path: &Path, width: u32, height: u32) {
    write_image(path, width, height, ImageFormat::Png).await;
}

async fn write_image(path: &Path, width: u32, height: u32, format: ImageFormat) {
    let image = image::DynamicImage::new_rgba8(width, height);
    image.save_with_format(path, format).unwrap();
}

async fn write_invalid_bytes(path: &Path) {
    tokio::fs::write(path, b"not an image").await.unwrap();
}

async fn assert_passthrough(
    prefix: &str,
    extension: &str,
    format: ImageFormat,
    expected_mime: &str,
    width: u32,
    height: u32,
) {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join(format!("{prefix}.{extension}"));
    write_image(&path, width, height, format).await;
    let original = tokio::fs::read(&path).await.unwrap();

    let response = fixture
        .rpc::<ImageReadRequest, ImageReadResponse>(
            "/v1/image/read",
            &ImageReadRequest {
                path: format!("{prefix}.{extension}"),
                workdir: Some(".".to_string()),
                detail: None,
            },
        )
        .await;

    let (mime, returned) = (response.mime_type, response.bytes.0);
    assert_eq!(mime, expected_mime);
    assert_eq!(returned, original);
    assert_eq!(response.detail, None);
}

#[tokio::test]
async fn image_read_preserves_large_passthrough_bytes_by_default() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("tall.webp");
    write_image(&path, 64, 2048, ImageFormat::WebP).await;
    let original = tokio::fs::read(&path).await.unwrap();

    let response = fixture
        .rpc::<ImageReadRequest, ImageReadResponse>(
            "/v1/image/read",
            &ImageReadRequest {
                path: "tall.webp".to_string(),
                workdir: Some(".".to_string()),
                detail: None,
            },
        )
        .await;

    let (mime, returned) = (response.mime_type, response.bytes.0);
    assert_eq!(mime, "image/webp");
    assert_eq!(returned, original);
    assert_eq!(response.detail, None);
}

#[tokio::test]
async fn image_read_round_trips_real_large_png_and_exact_image_byte_limit() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    // Use typed responses here: converting a 20 MiB binary fixture through a
    // JSON array would amplify test memory without exercising production I/O.
    for original in [large_png().to_vec(), png_at_file_size(20 * 1024 * 1024)] {
        assert!(original.len() > 8 * 1024 * 1024);
        tokio::fs::write(fixture.workdir.join("large.png"), &original)
            .await
            .unwrap();
        let mut stream = mux
            .write_request(
                MessageKind::ImageReadRequest,
                &ImageReadRequest {
                    path: "large.png".into(),
                    workdir: None,
                    detail: Some("original".into()),
                },
            )
            .await;
        let response = remote_exec_mux::image::read_image_response(&mut stream, 20 * 1024 * 1024)
            .await
            .unwrap();
        assert_eq!(response.mime_type, "image/png");
        assert_eq!(response.detail.as_deref(), Some("original"));
        assert!(response.bytes.0 == original, "original image bytes changed");
    }
    drop(mux);
}

#[tokio::test]
async fn prepared_image_survives_backpressure_beyond_the_operation_deadline() {
    use std::time::Duration;
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "request_timeout_ms = 500",
    )
    .await;
    let original = large_png();
    tokio::fs::write(fixture.workdir.join("slow.png"), original)
        .await
        .unwrap();
    let mux = fixture.connect_mux().await;
    let mut stream = mux
        .write_request(
            MessageKind::ImageReadRequest,
            &ImageReadRequest {
                path: "slow.png".into(),
                workdir: None,
                detail: None,
            },
        )
        .await;
    let (kind, first) = remote_exec_mux::read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::RawData);
    // Receiving the first data frame proves preparation finished. Hold the
    // receive window beyond the operation deadline, then resume the same image.
    tokio::time::sleep(Duration::from_millis(750)).await;
    let rest = remote_exec_mux::image::read_image_response(&mut stream, 20 * 1024 * 1024)
        .await
        .unwrap();
    assert_eq!(first, original[..first.len()]);
    assert_eq!(rest.bytes.0, original[first.len()..]);
    assert_eq!(rest.mime_type, "image/png");
}

#[tokio::test]
async fn image_read_rejects_one_byte_above_image_limit_and_stays_usable() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("oversized.png");
    tokio::fs::write(&path, large_png()).await.unwrap();
    tokio::fs::OpenOptions::new()
        .write(true)
        .open(&path)
        .await
        .unwrap()
        .set_len(20 * 1024 * 1024 + 1)
        .await
        .unwrap();
    let error = fixture
        .rpc_error(
            "/v1/image/read",
            &ImageReadRequest {
                path: "oversized.png".into(),
                workdir: None,
                detail: None,
            },
        )
        .await;
    assert_eq!(error.wire_code(), "image_limit_exceeded");
    assert_eq!(error.details.to_json()["limit_bytes"], 20 * 1024 * 1024);
    tokio::fs::write(&path, blank_png(2, 2)).await.unwrap();
    let response = fixture
        .rpc::<_, ImageReadResponse>(
            "/v1/image/read",
            &ImageReadRequest {
                path: "oversized.png".into(),
                workdir: None,
                detail: None,
            },
        )
        .await;
    assert_eq!(response.mime_type, "image/png");
}

#[tokio::test]
async fn small_encoded_images_still_enforce_dimension_and_total_pixel_limits() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    for (width, height) in [(8001, 1), (4096, 4097)] {
        let original = blank_png(width, height);
        assert!(original.len() < 1024 * 1024);
        tokio::fs::write(fixture.workdir.join("dimensions.png"), original)
            .await
            .unwrap();
        let error = fixture
            .rpc_error(
                "/v1/image/read",
                &ImageReadRequest {
                    path: "dimensions.png".into(),
                    workdir: None,
                    detail: Some("original".into()),
                },
            )
            .await;
        assert_eq!(error.wire_code(), "image_limit_exceeded");
    }
}

#[tokio::test]
async fn image_conversion_has_a_separate_source_byte_budget() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("oversized.bmp");
    write_image(&path, 2, 2, ImageFormat::Bmp).await;
    tokio::fs::OpenOptions::new()
        .write(true)
        .open(&path)
        .await
        .unwrap()
        .set_len(16 * 1024 * 1024 + 1)
        .await
        .unwrap();
    let error = fixture
        .rpc_error(
            "/v1/image/read",
            &ImageReadRequest {
                path: "oversized.bmp".into(),
                workdir: None,
                detail: None,
            },
        )
        .await;
    assert_eq!(error.wire_code(), "image_limit_exceeded");
    assert_eq!(error.details.to_json()["limit_bytes"], 16 * 1024 * 1024);
}

#[tokio::test]
async fn image_conversion_reports_a_png_that_exceeds_the_output_budget() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let (width, height) = (4096u16, 4000u16);
    // An indexed TGA fits the source budget at one byte per pixel. Its
    // uncorrelated palette colors expand to three bytes per pixel in PNG.
    let mut tga = vec![0; 18];
    tga[1] = 1; // Color map present.
    tga[2] = 1; // Uncompressed indexed pixels.
    tga[5..7].copy_from_slice(&256u16.to_le_bytes());
    tga[7] = 24;
    tga[12..14].copy_from_slice(&width.to_le_bytes());
    tga[14..16].copy_from_slice(&height.to_le_bytes());
    tga[16] = 8;
    let mut random = 0x93a1_7d2bu32;
    let mut next_color = || {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        random.to_le_bytes()
    };
    for _ in 0..256 {
        tga.extend_from_slice(&next_color()[..3]);
    }
    for _ in 0..u32::from(width) * u32::from(height) {
        tga.push(next_color()[0]);
    }
    assert!(tga.len() < 16 * 1024 * 1024);
    tokio::fs::write(fixture.workdir.join("indexed.tga"), tga)
        .await
        .unwrap();
    let error = fixture
        .rpc_error(
            "/v1/image/read",
            &ImageReadRequest {
                path: "indexed.tga".into(),
                workdir: None,
                detail: None,
            },
        )
        .await;
    assert_eq!(error.wire_code(), "image_limit_exceeded");
    assert_eq!(error.details.to_json()["phase"], "encode");
    assert_eq!(error.details.to_json()["limit_bytes"], 20 * 1024 * 1024);
}

#[tokio::test]
async fn image_read_preserves_small_png_jpeg_and_webp_bytes_by_default() {
    assert_passthrough("small", "png", ImageFormat::Png, "image/png", 64, 64).await;
    assert_passthrough("small", "jpg", ImageFormat::Jpeg, "image/jpeg", 64, 64).await;
    assert_passthrough("small", "webp", ImageFormat::WebP, "image/webp", 64, 64).await;
}

#[tokio::test]
async fn image_read_preserves_original_detail_for_passthrough_formats() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("original.webp");
    write_image(&path, 2050, 64, ImageFormat::WebP).await;
    let original = tokio::fs::read(&path).await.unwrap();

    let response = fixture
        .rpc::<ImageReadRequest, ImageReadResponse>(
            "/v1/image/read",
            &ImageReadRequest {
                path: "original.webp".to_string(),
                workdir: Some(".".to_string()),
                detail: Some("original".to_string()),
            },
        )
        .await;

    let (mime, returned) = (response.mime_type, response.bytes.0);
    assert_eq!(mime, "image/webp");
    assert_eq!(returned, original);
    assert_eq!(response.detail, Some("original".to_string()));
}

#[tokio::test]
async fn image_read_preserves_large_png_bytes_by_default() {
    assert_passthrough("large", "png", ImageFormat::Png, "image/png", 2050, 64).await;
}

#[tokio::test]
async fn image_read_preserves_large_jpeg_bytes_by_default() {
    assert_passthrough("large", "jpg", ImageFormat::Jpeg, "image/jpeg", 64, 2050).await;
}

#[tokio::test]
async fn image_read_reencodes_gif_in_default_mode() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("anim.gif");
    write_image(&path, 64, 64, ImageFormat::Gif).await;
    let original = tokio::fs::read(&path).await.unwrap();

    let response = fixture
        .rpc::<ImageReadRequest, ImageReadResponse>(
            "/v1/image/read",
            &ImageReadRequest {
                path: "anim.gif".to_string(),
                workdir: Some(".".to_string()),
                detail: None,
            },
        )
        .await;

    let (mime, bytes) = (response.mime_type, response.bytes.0);
    assert_eq!(mime, "image/png");
    assert_ne!(bytes, original);
}

#[tokio::test]
async fn image_read_transcodes_ppm_to_png() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("chart.ppm");
    let original = b"P6\n2 1\n255\n\xFF\x00\x00\x00\x80\xFF";
    tokio::fs::write(&path, original).await.unwrap();

    let response = fixture
        .rpc::<ImageReadRequest, ImageReadResponse>(
            "/v1/image/read",
            &ImageReadRequest {
                path: "chart.ppm".to_string(),
                workdir: Some(".".to_string()),
                detail: None,
            },
        )
        .await;

    let (mime, bytes) = (response.mime_type, response.bytes.0);
    let image = image::load_from_memory(&bytes).unwrap();
    assert_eq!(mime, "image/png");
    assert_eq!(image.dimensions(), (2, 1));
    assert_ne!(bytes, original);
}

#[tokio::test]
async fn image_read_transcodes_additional_non_native_formats_to_png() {
    for (extension, format) in [
        ("bmp", ImageFormat::Bmp),
        ("ico", ImageFormat::Ico),
        ("tga", ImageFormat::Tga),
    ] {
        let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
        let path = fixture.workdir.join(format!("chart.{extension}"));
        write_image(&path, 2, 1, format).await;
        let original = tokio::fs::read(&path).await.unwrap();

        let response = fixture
            .rpc::<ImageReadRequest, ImageReadResponse>(
                "/v1/image/read",
                &ImageReadRequest {
                    path: format!("chart.{extension}"),
                    workdir: Some(".".to_string()),
                    detail: None,
                },
            )
            .await;

        let (mime, bytes) = (response.mime_type, response.bytes.0);
        let image = image::load_from_memory(&bytes).unwrap();
        assert_eq!(mime, "image/png");
        assert_eq!(image.dimensions(), (2, 1));
        assert_ne!(bytes, original);
    }
}

#[tokio::test]
async fn image_read_reports_missing_file_with_path_context() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let err = fixture
        .rpc_error(
            "/v1/image/read",
            &ImageReadRequest {
                path: "missing.png".to_string(),
                workdir: Some(".".to_string()),
                detail: None,
            },
        )
        .await;

    assert_eq!(err.wire_code(), "image_missing");
    assert!(
        err.details.to_json()["path"]
            .as_str()
            .unwrap()
            .ends_with("missing.png")
    );
}

#[cfg(windows)]
#[tokio::test]
async fn image_read_accepts_msys_style_absolute_paths_on_windows() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("msys-path.png");
    write_png(&path, 48, 48).await;
    let original = tokio::fs::read(&path).await.unwrap();

    let response = fixture
        .rpc::<ImageReadRequest, ImageReadResponse>(
            "/v1/image/read",
            &ImageReadRequest {
                path: support::msys_style_path(&path),
                workdir: None,
                detail: None,
            },
        )
        .await;

    let (mime, returned) = (response.mime_type, response.bytes.0);
    assert_eq!(mime, "image/png");
    assert_eq!(returned, original);
}

#[cfg(windows)]
#[tokio::test]
async fn image_read_accepts_windows_posix_root_paths_on_windows() {
    let fixture = support::spawn::spawn_daemon_with_extra_config_for_workdir(
        DEFAULT_TEST_TARGET,
        |workdir| {
            let root = workdir.join("synthetic-msys-root");
            format!(
                "windows_posix_root = {}\n",
                toml::Value::String(root.display().to_string())
            )
        },
    )
    .await;
    let root = fixture.workdir.join("synthetic-msys-root");
    let path = root.join("assets").join("synthetic-root.png");
    tokio::fs::create_dir_all(path.parent().unwrap())
        .await
        .unwrap();
    write_png(&path, 48, 48).await;
    let original = tokio::fs::read(&path).await.unwrap();

    let response = fixture
        .rpc::<ImageReadRequest, ImageReadResponse>(
            "/v1/image/read",
            &ImageReadRequest {
                path: "/assets/synthetic-root.png".to_string(),
                workdir: None,
                detail: None,
            },
        )
        .await;

    let (mime, returned) = (response.mime_type, response.bytes.0);
    assert_eq!(mime, "image/png");
    assert_eq!(returned, original);
}

#[tokio::test]
async fn image_read_rejects_directory_paths_with_path_context() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let dir = fixture.workdir.join("nested");
    tokio::fs::create_dir_all(&dir).await.unwrap();

    let err = fixture
        .rpc_error(
            "/v1/image/read",
            &ImageReadRequest {
                path: "nested".to_string(),
                workdir: Some(".".to_string()),
                detail: None,
            },
        )
        .await;

    assert_eq!(err.wire_code(), "image_not_file");
    assert_eq!(
        err.details.to_json()["path"],
        dir.to_string_lossy().as_ref()
    );
}

#[tokio::test]
async fn image_read_wraps_invalid_image_failures_with_path_context() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("broken.png");
    write_invalid_bytes(&path).await;

    let err = fixture
        .rpc_error(
            "/v1/image/read",
            &ImageReadRequest {
                path: "broken.png".to_string(),
                workdir: Some(".".to_string()),
                detail: None,
            },
        )
        .await;

    assert_eq!(err.wire_code(), "image_decode_failed");
    assert!(
        err.details.to_json()["path"]
            .as_str()
            .unwrap()
            .ends_with("broken.png")
    );
}

#[tokio::test]
async fn image_read_accepts_detail_as_a_noop() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("small.png");
    write_png(&path, 32, 32).await;

    let response = fixture
        .rpc::<ImageReadRequest, ImageReadResponse>(
            "/v1/image/read",
            &ImageReadRequest {
                path: "small.png".to_string(),
                workdir: Some(".".to_string()),
                detail: Some("low".to_string()),
            },
        )
        .await;

    let (mime, returned) = (response.mime_type, response.bytes.0);
    assert_eq!(mime, "image/png");
    assert_eq!(returned, tokio::fs::read(path).await.unwrap());
    assert_eq!(response.detail, Some("low".to_string()));
}

#[tokio::test]
async fn image_read_uses_resolved_path_not_workdir_for_sandbox_checks() {
    let fixture = support::spawn::spawn_daemon_with_extra_config_for_workdir(
        DEFAULT_TEST_TARGET,
        |workdir| {
            let allow = toml::Value::Array(vec![toml::Value::String(
                workdir.join("visible").display().to_string(),
            )]);
            format!(
                r#"[sandbox.read]
allow = {allow}
"#
            )
        },
    )
    .await;
    let visible = fixture.workdir.join("visible");
    let hidden = fixture.workdir.join("hidden");
    tokio::fs::create_dir_all(&visible).await.unwrap();
    tokio::fs::create_dir_all(&hidden).await.unwrap();
    write_png(&visible.join("ok.png"), 16, 16).await;

    let response = fixture
        .rpc::<ImageReadRequest, ImageReadResponse>(
            "/v1/image/read",
            &ImageReadRequest {
                path: "../visible/ok.png".to_string(),
                workdir: Some("hidden".to_string()),
                detail: None,
            },
        )
        .await;

    assert_eq!(response.mime_type, "image/png");
    assert!(!response.bytes.0.is_empty());
}

#[tokio::test]
async fn image_read_rejects_paths_outside_read_sandbox() {
    let fixture = support::spawn::spawn_daemon_with_extra_config_for_workdir(
        DEFAULT_TEST_TARGET,
        |workdir| {
            let allow = toml::Value::Array(vec![toml::Value::String(
                workdir.join("visible").display().to_string(),
            )]);
            format!(
                r#"[sandbox.read]
allow = {allow}
"#
            )
        },
    )
    .await;
    let hidden = fixture.workdir.join("hidden");
    tokio::fs::create_dir_all(&hidden).await.unwrap();
    write_png(&hidden.join("blocked.png"), 16, 16).await;

    let err = fixture
        .rpc_error(
            "/v1/image/read",
            &ImageReadRequest {
                path: "hidden/blocked.png".to_string(),
                workdir: None,
                detail: None,
            },
        )
        .await;

    assert_eq!(err.wire_code(), "sandbox_denied");
    assert!(err.message.is_empty());
}

#[cfg(unix)]
#[tokio::test]
async fn image_read_reports_permission_denied_as_internal_error() {
    if support::running_as_root() {
        return;
    }

    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let hidden = fixture.workdir.join("hidden");
    tokio::fs::create_dir_all(&hidden).await.unwrap();
    write_png(&hidden.join("blocked.png"), 16, 16).await;

    let original_mode = std::fs::metadata(&hidden).unwrap().permissions().mode();
    let mut blocked_perms = std::fs::metadata(&hidden).unwrap().permissions();
    blocked_perms.set_mode(0o000);
    std::fs::set_permissions(&hidden, blocked_perms).unwrap();

    let err = fixture
        .rpc_error(
            "/v1/image/read",
            &ImageReadRequest {
                path: "hidden/blocked.png".to_string(),
                workdir: None,
                detail: None,
            },
        )
        .await;

    let mut restored_perms = std::fs::metadata(&hidden).unwrap().permissions();
    restored_perms.set_mode(original_mode);
    std::fs::set_permissions(&hidden, restored_perms).unwrap();

    assert_eq!(err.wire_code(), "internal_error");
    assert_eq!(err.system.unwrap().kind, "permission_denied");
}
