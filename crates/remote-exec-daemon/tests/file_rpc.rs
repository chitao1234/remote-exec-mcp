mod support;

use encoding_rs::SHIFT_JIS;
use remote_exec_proto::rpc::{
    FileEditRequest, FileEditResponse, FileReadRequest, FileReadResponse, FileWriteRequest,
    FileWriteResponse,
};
use remote_exec_test_support::test_helpers::{DEFAULT_TEST_TARGET, utf16le_bom_bytes};
use support::encoded_bytes;

#[tokio::test]
async fn read_file_formats_line_numbers_and_reminders() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    tokio::fs::write(fixture.workdir.join("sample.txt"), "one\ntwo\nthree\n")
        .await
        .unwrap();

    let response = fixture
        .rpc::<_, FileReadResponse>(
            "/v1/file/read",
            &FileReadRequest {
                path: "sample.txt".to_string(),
                offset: Some(0),
                limit: 2,
                max_bytes: 1024,
            },
        )
        .await;

    assert_eq!(
        response.output,
        "1: one\n2: two\n\n(showing lines 1-2; total lines unknown)"
    );
    assert_eq!(response.lines_returned, 2);
    assert_eq!(response.total_lines, None);
    assert!(!response.eof);
}

#[tokio::test]
async fn write_and_edit_file_update_default_workdir_paths() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;

    let write = fixture
        .rpc::<_, FileWriteResponse>(
            "/v1/file/write",
            &FileWriteRequest {
                path: "demo.txt".to_string(),
                content: "red blue red\n".to_string(),
                max_bytes: 1024,
            },
        )
        .await;
    assert!(write.created);
    assert_eq!(write.line_count, 1);

    let err = fixture
        .rpc_error(
            "/v1/file/edit",
            &FileEditRequest {
                path: "demo.txt".to_string(),
                old_string: "red".to_string(),
                new_string: "green".to_string(),
                replace_all: false,
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(err.wire_code(), "file_old_string_ambiguous");

    let edit = fixture
        .rpc::<_, FileEditResponse>(
            "/v1/file/edit",
            &FileEditRequest {
                path: "demo.txt".to_string(),
                old_string: "red".to_string(),
                new_string: "green".to_string(),
                replace_all: true,
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(edit.replacements, 2);
    assert_eq!(edit.line_count, 1);
    assert_eq!(
        tokio::fs::read_to_string(fixture.workdir.join("demo.txt"))
            .await
            .unwrap(),
        "green blue green\n"
    );
}

#[tokio::test]
async fn read_write_and_edit_enforce_existing_file_size_limit() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    tokio::fs::write(fixture.workdir.join("large.txt"), "0123456789\n")
        .await
        .unwrap();

    let read = fixture
        .rpc_error(
            "/v1/file/read",
            &FileReadRequest {
                path: "large.txt".to_string(),
                offset: None,
                limit: 10,
                max_bytes: 4,
            },
        )
        .await;
    assert_eq!(read.wire_code(), "file_too_large");

    let write = fixture
        .rpc_error(
            "/v1/file/write",
            &FileWriteRequest {
                path: "large.txt".to_string(),
                content: "small\n".to_string(),
                max_bytes: 4,
            },
        )
        .await;
    assert_eq!(write.wire_code(), "file_too_large");

    let edit = fixture
        .rpc_error(
            "/v1/file/edit",
            &FileEditRequest {
                path: "large.txt".to_string(),
                old_string: "0".to_string(),
                new_string: "x".to_string(),
                replace_all: false,
                max_bytes: 4,
            },
        )
        .await;
    assert_eq!(edit.wire_code(), "file_too_large");
    assert_eq!(
        tokio::fs::read_to_string(fixture.workdir.join("large.txt"))
            .await
            .unwrap(),
        "0123456789\n"
    );
    let exact = fixture
        .rpc::<_, FileReadResponse>(
            "/v1/file/read",
            &FileReadRequest {
                path: "large.txt".to_string(),
                offset: None,
                limit: 10,
                max_bytes: 128,
            },
        )
        .await;
    assert!(exact.output.contains("0123456789"));
    assert!(exact.eof);
}

#[tokio::test]
async fn file_tools_enforce_sandbox_access() {
    let fixture = support::spawn::spawn_daemon_with_extra_config_for_workdir(
        DEFAULT_TEST_TARGET,
        |workdir| {
            let read_allow = toml::Value::Array(vec![toml::Value::String(
                workdir.join("readable").display().to_string(),
            )]);
            let write_allow = toml::Value::Array(vec![toml::Value::String(
                workdir.join("writable").display().to_string(),
            )]);
            format!(
                r#"[sandbox.read]
allow = {read_allow}

[sandbox.write]
allow = {write_allow}
"#
            )
        },
    )
    .await;
    tokio::fs::write(fixture.workdir.join("blocked-read.txt"), "blocked\n")
        .await
        .unwrap();
    tokio::fs::write(fixture.workdir.join("blocked-write.txt"), "blocked\n")
        .await
        .unwrap();

    let read = fixture
        .rpc_error(
            "/v1/file/read",
            &FileReadRequest {
                path: "blocked-read.txt".to_string(),
                offset: None,
                limit: 10,
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(read.wire_code(), "sandbox_denied");
    assert!(read.message.is_empty());

    let write = fixture
        .rpc_error(
            "/v1/file/write",
            &FileWriteRequest {
                path: "blocked-write.txt".to_string(),
                content: "updated\n".to_string(),
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(write.wire_code(), "sandbox_denied");
    assert!(write.message.is_empty());

    let edit = fixture
        .rpc_error(
            "/v1/file/edit",
            &FileEditRequest {
                path: "blocked-write.txt".to_string(),
                old_string: "blocked".to_string(),
                new_string: "updated".to_string(),
                replace_all: false,
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(edit.wire_code(), "sandbox_denied");
    assert!(edit.message.is_empty());
}

#[tokio::test]
async fn edit_rejects_empty_old_string() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    tokio::fs::write(fixture.workdir.join("demo.txt"), "hello\n")
        .await
        .unwrap();

    let err = fixture
        .rpc_error(
            "/v1/file/edit",
            &FileEditRequest {
                path: "demo.txt".to_string(),
                old_string: String::new(),
                new_string: "updated".to_string(),
                replace_all: false,
                max_bytes: 1024,
            },
        )
        .await;

    assert_eq!(err.wire_code(), "bad_request");
    assert_eq!(err.details.to_json()["field"], "old_string");
}

#[tokio::test]
async fn file_tools_reject_zero_limits_and_invalid_targets_without_mutation() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let existing = fixture.workdir.join("existing.txt");
    tokio::fs::write(&existing, b"original").await.unwrap();
    for (path, limit, max_bytes, code) in [
        ("existing.txt", 0, 128, "bad_request"),
        ("existing.txt", 1, 0, "bad_request"),
        (".", 1, 128, "file_not_file"),
        ("missing.txt", 1, 128, "file_missing"),
        #[cfg(unix)]
        ("existing.txt/child", 1, 128, "file_read_failed"),
    ] {
        let error = fixture
            .rpc_error(
                "/v1/file/read",
                &FileReadRequest {
                    path: path.into(),
                    offset: None,
                    limit,
                    max_bytes,
                },
            )
            .await;
        assert_eq!(error.wire_code(), code);
    }
    for (path, max_bytes, code) in [
        ("existing.txt", 0, "bad_request"),
        ("new.txt", 0, "bad_request"),
        (".", 128, "file_not_file"),
        ("existing.txt/child", 128, "file_write_failed"),
    ] {
        let error = fixture
            .rpc_error(
                "/v1/file/write",
                &FileWriteRequest {
                    path: path.into(),
                    content: "replacement".into(),
                    max_bytes,
                },
            )
            .await;
        assert_eq!(error.wire_code(), code);
    }
    for (path, max_bytes, code) in [
        ("existing.txt", 0, "bad_request"),
        (".", 128, "file_not_file"),
        ("existing.txt", 128, "file_old_string_not_found"),
    ] {
        let error = fixture
            .rpc_error(
                "/v1/file/edit",
                &FileEditRequest {
                    path: path.into(),
                    old_string: "absent".into(),
                    new_string: "replacement".into(),
                    replace_all: false,
                    max_bytes,
                },
            )
            .await;
        assert_eq!(error.wire_code(), code);
    }
    assert_eq!(tokio::fs::read(existing).await.unwrap(), b"original");
    assert!(!fixture.workdir.join("new.txt").exists());
}

#[tokio::test]
async fn malformed_utf16_is_rejected_in_both_byte_orders() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        support::ENCODING_AUTODETECT_CONFIG,
    )
    .await;
    let path = fixture.workdir.join("malformed.txt");
    let request = FileReadRequest {
        path: "malformed.txt".into(),
        offset: None,
        limit: 1,
        max_bytes: 128,
    };
    for little_endian in [false, true] {
        let bom = if little_endian {
            [0xff, 0xfe]
        } else {
            [0xfe, 0xff]
        };
        for (units, tail) in [
            (&[0x0061u16][..], &[0x00u8][..]),
            (&[0x0061, 0xd800][..], &[][..]),
            (&[0x0061, 0xd800, 0x0062][..], &[][..]),
            (&[0x0061, 0xdc00][..], &[][..]),
        ] {
            let mut bytes = bom.to_vec();
            for unit in units {
                bytes.extend(if little_endian {
                    unit.to_le_bytes()
                } else {
                    unit.to_be_bytes()
                });
            }
            bytes.extend_from_slice(tail);
            tokio::fs::write(&path, &bytes).await.unwrap();
            let error = fixture.rpc_error("/v1/file/read", &request).await;
            assert_eq!(error.wire_code(), "file_decode_failed");
            assert!(
                error.details.to_json()["path"]
                    .as_str()
                    .unwrap()
                    .ends_with("malformed.txt")
            );
            assert_eq!(tokio::fs::read(&path).await.unwrap(), bytes);
        }
    }
    tokio::fs::write(&path, utf16le_bom_bytes("recovered"))
        .await
        .unwrap();
    let response: FileReadResponse = fixture.rpc("/v1/file/read", &request).await;
    assert!(response.output.starts_with("1: recovered"));
}

#[tokio::test]
async fn read_write_and_edit_preserve_autodetected_utf16le_encoding() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        support::ENCODING_AUTODETECT_CONFIG,
    )
    .await;
    let path = fixture.workdir.join("utf16.txt");
    tokio::fs::write(&path, utf16le_bom_bytes("hello\nworld\n"))
        .await
        .unwrap();

    let read = fixture
        .rpc::<_, FileReadResponse>(
            "/v1/file/read",
            &FileReadRequest {
                path: "utf16.txt".to_string(),
                offset: None,
                limit: 10,
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(
        read.output,
        "1: hello\n2: world\n\n(EOF reached, file has 2 lines)"
    );

    fixture
        .rpc::<_, FileEditResponse>(
            "/v1/file/edit",
            &FileEditRequest {
                path: "utf16.txt".to_string(),
                old_string: "world".to_string(),
                new_string: "there".to_string(),
                replace_all: false,
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(
        tokio::fs::read(&path).await.unwrap(),
        utf16le_bom_bytes("hello\nthere\n")
    );

    fixture
        .rpc::<_, FileWriteResponse>(
            "/v1/file/write",
            &FileWriteRequest {
                path: "utf16.txt".to_string(),
                content: "done\n".to_string(),
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(
        tokio::fs::read(&path).await.unwrap(),
        utf16le_bom_bytes("done\n")
    );
}

#[tokio::test]
async fn write_and_edit_report_write_failure_for_unencodable_detected_text() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        support::ENCODING_AUTODETECT_CONFIG,
    )
    .await;
    let path = fixture.workdir.join("shift-jis.txt");
    tokio::fs::write(&path, encoded_bytes(SHIFT_JIS, "価格\n"))
        .await
        .unwrap();

    let write = fixture
        .rpc_error(
            "/v1/file/write",
            &FileWriteRequest {
                path: "shift-jis.txt".to_string(),
                content: "価格 😀\n".to_string(),
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(write.wire_code(), "file_write_failed");
    assert_eq!(write.details.to_json()["phase"], "encode");

    // Streaming writes may leave an accepted prefix on conversion failure.
    // Seed the independent edit check with a fresh encoded source.
    tokio::fs::write(&path, encoded_bytes(SHIFT_JIS, "価格\n"))
        .await
        .unwrap();

    let edit = fixture
        .rpc_error(
            "/v1/file/edit",
            &FileEditRequest {
                path: "shift-jis.txt".to_string(),
                old_string: "価格".to_string(),
                new_string: "価格 😀".to_string(),
                replace_all: false,
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(edit.wire_code(), "file_write_failed");
    assert_eq!(edit.details.to_json()["phase"], "encode");
    assert_eq!(
        tokio::fs::read(&path).await.unwrap(),
        encoded_bytes(SHIFT_JIS, "価格\n")
    );
}

#[tokio::test]
async fn edit_expands_from_borrowed_pieces_without_applying_the_read_limit_to_the_result() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("expansion.txt");
    tokio::fs::write(&path, "a".repeat(4096)).await.unwrap();
    let replacement = "b".repeat(2048);
    let edited = fixture
        .rpc::<_, FileEditResponse>(
            "/v1/file/edit",
            &FileEditRequest {
                path: "expansion.txt".into(),
                old_string: "a".into(),
                new_string: replacement.clone(),
                replace_all: true,
                max_bytes: 4096,
            },
        )
        .await;
    assert_eq!(edited.replacements, 4096);
    assert_eq!(edited.line_count, 1);
    assert_eq!(
        tokio::fs::metadata(&path).await.unwrap().len(),
        8 * 1024 * 1024
    );
    let mut file = tokio::fs::File::open(&path).await.unwrap();
    let mut prefix = [0; 32];
    tokio::io::AsyncReadExt::read_exact(&mut file, &mut prefix)
        .await
        .unwrap();
    assert_eq!(&prefix, &[b'b'; 32]);
}

#[tokio::test]
async fn range_read_skips_large_lines_and_stops_before_unselected_invalid_bytes() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mut source = vec![b'x'; 32 * 1024 - 1];
    source.extend_from_slice("🙂\nselected\r\n".as_bytes());
    source.extend(std::iter::repeat_n(b'z', 2 * 1024 * 1024));
    source.push(0xff);
    tokio::fs::write(fixture.workdir.join("large.txt"), source)
        .await
        .unwrap();
    let response = fixture
        .rpc::<_, FileReadResponse>(
            "/v1/file/read",
            &FileReadRequest {
                path: "large.txt".into(),
                offset: Some(2),
                limit: 1,
                max_bytes: 128,
            },
        )
        .await;
    assert_eq!(
        response.output,
        "2: selected\n\n(showing lines 2-2; total lines unknown)"
    );
    assert_eq!(response.lines_returned, 1);
    assert_eq!(response.total_lines, None);
    assert!(!response.eof);
}

#[tokio::test]
async fn range_read_counts_only_when_it_reaches_real_eof() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    for (text, offset, expected, count) in [
        ("", 1, "(file is empty)", 0),
        ("a\r\nb", 2, "2: b\n\n(EOF reached, file has 2 lines)", 2),
        (
            "a\r\nb\n",
            99,
            "(offset out of range, file only has 2 lines)",
            2,
        ),
    ] {
        tokio::fs::write(fixture.workdir.join("range.txt"), text)
            .await
            .unwrap();
        let response = fixture
            .rpc::<_, FileReadResponse>(
                "/v1/file/read",
                &FileReadRequest {
                    path: "range.txt".into(),
                    offset: Some(offset),
                    limit: 1,
                    max_bytes: 128,
                },
            )
            .await;
        assert_eq!(response.output, expected);
        assert_eq!(response.total_lines, Some(count));
        assert!(response.eof);
    }
}

#[tokio::test]
async fn range_read_streams_bom_utf16_across_native_read_boundaries() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        support::ENCODING_AUTODETECT_CONFIG,
    )
    .await;
    let text = format!("{}🙂\r\nselected\r\n", "x".repeat(16 * 1024 - 2));
    tokio::fs::write(fixture.workdir.join("range.txt"), utf16le_bom_bytes(&text))
        .await
        .unwrap();
    let response = fixture
        .rpc::<_, FileReadResponse>(
            "/v1/file/read",
            &FileReadRequest {
                path: "range.txt".into(),
                offset: Some(2),
                limit: 1,
                max_bytes: 128,
            },
        )
        .await;
    assert_eq!(
        response.output,
        "2: selected\n\n(EOF reached, file has 2 lines)"
    );
    assert_eq!(response.total_lines, Some(2));
}

#[tokio::test]
async fn legacy_range_read_uses_the_returned_budget_without_buffering_the_source() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        support::ENCODING_AUTODETECT_CONFIG,
    )
    .await;
    // One ASCII byte places a two-byte Shift-JIS character across the 32 KiB
    // physical boundary. The source is much larger than the returned budget.
    let text = format!(
        "x{}\n選択した価格\r\n後続\n",
        "価格を更新します。".repeat(5000)
    );
    let bytes = encoded_bytes(SHIFT_JIS, &text);
    assert!(bytes.len() > 64 * 1024);
    tokio::fs::write(fixture.workdir.join("legacy.txt"), bytes)
        .await
        .unwrap();
    let response = fixture
        .rpc::<_, FileReadResponse>(
            "/v1/file/read",
            &FileReadRequest {
                path: "legacy.txt".into(),
                offset: Some(2),
                limit: 1,
                max_bytes: 128,
            },
        )
        .await;
    assert_eq!(
        response.output,
        "2: 選択した価格\n\n(showing lines 2-2; total lines unknown)"
    );
    assert_eq!(response.total_lines, None);
    assert!(!response.eof);
}

#[tokio::test]
async fn write_probes_large_old_encoding_and_rejects_invalid_sources_before_truncation() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        support::ENCODING_AUTODETECT_CONFIG,
    )
    .await;
    let path = fixture.workdir.join("old.txt");
    let original = encoded_bytes(SHIFT_JIS, &"価格を更新します。\n".repeat(8000));
    tokio::fs::write(&path, original).await.unwrap();
    fixture
        .rpc::<_, FileWriteResponse>(
            "/v1/file/write",
            &FileWriteRequest {
                path: "old.txt".into(),
                content: "更新した価格\n".into(),
                max_bytes: 1024 * 1024,
            },
        )
        .await;
    assert_eq!(
        tokio::fs::read(&path).await.unwrap(),
        encoded_bytes(SHIFT_JIS, "更新した価格\n")
    );
    for bytes in [vec![0xff, 0, 0xfe, 1, 0xfd, 2], vec![0xff, 0xfe, b'x']] {
        tokio::fs::write(&path, &bytes).await.unwrap();
        let error = fixture
            .rpc_error(
                "/v1/file/write",
                &FileWriteRequest {
                    path: "old.txt".into(),
                    content: "must not replace invalid input".into(),
                    max_bytes: 1024,
                },
            )
            .await;
        assert_eq!(error.wire_code(), "file_decode_failed");
        assert_eq!(tokio::fs::read(&path).await.unwrap(), bytes);
    }
}

#[tokio::test]
async fn write_without_autodetection_rejects_old_non_utf8_before_truncating() {
    let fixture = support::spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let path = fixture.workdir.join("legacy.txt");
    let original = encoded_bytes(SHIFT_JIS, "価格を更新します。\n");
    tokio::fs::write(&path, &original).await.unwrap();
    let read = fixture
        .rpc_error(
            "/v1/file/read",
            &FileReadRequest {
                path: "legacy.txt".into(),
                offset: None,
                limit: 8,
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(read.wire_code(), "file_decode_failed");
    let error = fixture
        .rpc_error(
            "/v1/file/write",
            &FileWriteRequest {
                path: "legacy.txt".into(),
                content: "must not replace encoded input".into(),
                max_bytes: 1024,
            },
        )
        .await;
    assert_eq!(error.wire_code(), "file_decode_failed");
    assert_eq!(tokio::fs::read(path).await.unwrap(), original);
}

#[tokio::test]
async fn write_budget_counts_the_encoded_utf16_output() {
    let fixture = support::spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        support::ENCODING_AUTODETECT_CONFIG,
    )
    .await;
    let path = fixture.workdir.join("utf16.txt");
    tokio::fs::write(&path, utf16le_bom_bytes("x"))
        .await
        .unwrap();
    let error = fixture
        .rpc_error(
            "/v1/file/write",
            &FileWriteRequest {
                path: "utf16.txt".into(),
                content: "abc".into(),
                max_bytes: 5,
            },
        )
        .await;
    assert_eq!(error.wire_code(), "file_too_large");
    assert!(tokio::fs::metadata(path).await.unwrap().len() <= 5);
}
