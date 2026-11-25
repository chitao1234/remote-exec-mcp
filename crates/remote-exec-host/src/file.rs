use std::io::ErrorKind;
use std::path::{Path, PathBuf};
use std::sync::Arc;

use tokio::io::{AsyncReadExt, AsyncSeekExt};

use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::rpc::{
    FileEditRequest, FileEditResponse, FileReadRequest, FileReadResponse, FileWriteRequest,
    FileWriteResponse,
};

use crate::AppState;
use crate::error::FileError;
use crate::host_path::ResolvedHostPath;
use crate::path_authority::PathAuthority;
use crate::sandbox::SandboxAccess;
use crate::text_file::{TextFile, TextFileError, TextWriter, probe_file_encoding};

pub async fn read_file_local(
    state: Arc<AppState>,
    req: FileReadRequest,
) -> Result<FileReadResponse, FileError> {
    let mut source = open_file_read(state, req).await?;
    let mut output = String::new();
    while let Some(chunk) = source.next_chunk().await? {
        output.push_str(&chunk);
    }
    let summary = source.completion().expect("completed file read");
    Ok(FileReadResponse {
        output,
        lines_returned: summary.lines_returned,
        total_lines: summary.total_lines,
        eof: summary.eof,
    })
}

#[derive(Debug, Clone, Copy)]
pub struct FileReadSummary {
    pub lines_returned: u64,
    pub total_lines: Option<u64>,
    pub eof: bool,
}

/// One physical reader and its selection/decoder state. Completed chunks move
/// to the consumer; the source never retains a whole formatted page.
pub struct FileReadStream {
    file: tokio::fs::File,
    path: PathBuf,
    input: Box<[u8]>,
    input_at: usize,
    input_len: usize,
    encoding: ReadEncoding,
    legacy: Option<LegacyReadDecoder>,
    selection: ReadSelection,
    summary: Option<FileReadSummary>,
}

struct LegacyReadDecoder {
    decoder: encoding_rs::Decoder,
    output: Box<[u8]>,
    at: usize,
    len: usize,
    finished: bool,
}

#[derive(Clone, Copy)]
enum ReadEncoding {
    Utf8,
    Utf16 { little_endian: bool },
}

pub async fn open_file_read(
    state: Arc<AppState>,
    req: FileReadRequest,
) -> Result<FileReadStream, FileError> {
    if req.limit == 0 || req.max_bytes == 0 {
        return Err(FileError::invalid_request(
            "read.limit and read.max_bytes must be greater than zero",
        ));
    }
    let authority = PathAuthority::for_state(&state);
    let resolved = resolve_file_path(&authority, &req.path, SandboxAccess::Read)?;
    let path = resolved.path().to_path_buf();
    let metadata = authority
        .stat(&resolved)
        .await
        .map_err(|err| metadata_error(&path, err))?;
    if !metadata.is_file() {
        return Err(
            FileError::not_file(format!("file path `{}` is not a file", path.display()))
                .with_fact("path", ExtensionValue::string(path.to_string_lossy())),
        );
    }
    let mut file = authority
        .open_read(&resolved)
        .await
        .map_err(|err| text_read_error(&path, TextFileError::Io(err)))?;
    let mut input = vec![0; 32 * 1024].into_boxed_slice();
    let input_len = file
        .read(&mut input)
        .await
        .map_err(|err| text_read_error(&path, TextFileError::Io(err)))?;
    let autodetect = state
        .config
        .experimental_apply_patch_target_encoding_autodetect;
    let mut input_at = 0;
    let mut encoding = ReadEncoding::Utf8;
    let mut legacy = None;
    // ISO-2022-JP bytes can also be valid UTF-8. An escape in the initial
    // block therefore needs the same encoding probe as malformed UTF-8.
    if autodetect && input_len >= 2 && matches!(&input[..2], [0xff, 0xfe] | [0xfe, 0xff]) {
        encoding = ReadEncoding::Utf16 {
            little_endian: input[0] == 0xff,
        };
        input_at = 2;
    } else if should_probe_file_encoding(&input[..input_len], autodetect) {
        let descriptor = probe_file_encoding(&mut file, true, u64::MAX, None)
            .await
            .map_err(|err| text_read_error(&path, err))?;
        let bom = descriptor.bom().len() as u64;
        file.seek(std::io::SeekFrom::Start(bom))
            .await
            .map_err(|err| text_read_error(&path, TextFileError::Io(err)))?;
        legacy = Some(LegacyReadDecoder {
            decoder: descriptor.decoder(),
            output: vec![0; 32 * 1024].into_boxed_slice(),
            at: 0,
            len: 0,
            finished: false,
        });
        input_at = input_len;
    }
    Ok(FileReadStream {
        file,
        path,
        input,
        input_at,
        input_len,
        encoding,
        legacy,
        selection: ReadSelection::new(req.offset, req.limit, req.max_bytes),
        summary: None,
    })
}

fn should_probe_file_encoding(bytes: &[u8], allow_autodetect: bool) -> bool {
    allow_autodetect
        && (std::str::from_utf8(bytes).is_err_and(|err| err.error_len().is_some())
            || crate::text_file::may_be_iso2022_jp(bytes))
}

impl FileReadStream {
    pub fn completion(&self) -> Option<FileReadSummary> {
        self.summary
    }

    async fn next_byte(&mut self) -> Result<Option<u8>, FileError> {
        if self.legacy.is_some() {
            return self.next_legacy_byte().await;
        }
        if self.input_at == self.input_len {
            self.input_len = self
                .file
                .read(&mut self.input)
                .await
                .map_err(|err| text_read_error(&self.path, TextFileError::Io(err)))?;
            self.input_at = 0;
            if self.input_len == 0 {
                return Ok(None);
            }
        }
        let byte = self.input[self.input_at];
        self.input_at += 1;
        Ok(Some(byte))
    }

    async fn next_legacy_byte(&mut self) -> Result<Option<u8>, FileError> {
        loop {
            let legacy = self.legacy.as_mut().expect("legacy reader");
            if legacy.at < legacy.len {
                let byte = legacy.output[legacy.at];
                legacy.at += 1;
                return Ok(Some(byte));
            }
            if legacy.finished {
                return Ok(None);
            }
            if self.input_at == self.input_len {
                self.input_len = self
                    .file
                    .read(&mut self.input)
                    .await
                    .map_err(|err| text_read_error(&self.path, TextFileError::Io(err)))?;
                self.input_at = 0;
            }
            let (result, consumed, written) = legacy.decoder.decode_to_utf8_without_replacement(
                &self.input[self.input_at..self.input_len],
                &mut legacy.output,
                self.input_len == 0,
            );
            self.input_at += consumed;
            legacy.at = 0;
            legacy.len = written;
            legacy.finished =
                self.input_len == 0 && result == encoding_rs::DecoderResult::InputEmpty;
            if matches!(result, encoding_rs::DecoderResult::Malformed(_, _)) {
                return Err(self.invalid_text());
            }
        }
    }

    fn invalid_text(&self) -> FileError {
        FileError::decode_failed(format!(
            "unable to decode file `{}` as text: invalid or incomplete Unicode",
            self.path.display()
        ))
        .with_fact("path", ExtensionValue::string(self.path.to_string_lossy()))
    }

    async fn next_character(&mut self) -> Result<Option<char>, FileError> {
        let Some(first) = self.next_byte().await? else {
            return Ok(None);
        };
        if let ReadEncoding::Utf16 { little_endian } = self.encoding {
            if self.legacy.is_none() {
                let second = self.next_byte().await?.ok_or_else(|| self.invalid_text())?;
                let unit = if little_endian {
                    u16::from_le_bytes([first, second])
                } else {
                    u16::from_be_bytes([first, second])
                };
                let codepoint = if (0xd800..=0xdbff).contains(&unit) {
                    let a = self.next_byte().await?.ok_or_else(|| self.invalid_text())?;
                    let b = self.next_byte().await?.ok_or_else(|| self.invalid_text())?;
                    let trail = if little_endian {
                        u16::from_le_bytes([a, b])
                    } else {
                        u16::from_be_bytes([a, b])
                    };
                    if !(0xdc00..=0xdfff).contains(&trail) {
                        return Err(self.invalid_text());
                    }
                    0x10000 + ((u32::from(unit) - 0xd800) << 10) + u32::from(trail) - 0xdc00
                } else {
                    u32::from(unit)
                };
                return char::from_u32(codepoint)
                    .map(Some)
                    .ok_or_else(|| self.invalid_text());
            }
        }
        if first < 0x80 {
            return Ok(Some(char::from(first)));
        }
        let width = match first {
            0xc2..=0xdf => 2,
            0xe0..=0xef => 3,
            0xf0..=0xf4 => 4,
            _ => return Err(self.invalid_text()),
        };
        let mut bytes = [0u8; 4];
        bytes[0] = first;
        for byte in &mut bytes[1..width] {
            *byte = self.next_byte().await?.ok_or_else(|| self.invalid_text())?;
        }
        let text = std::str::from_utf8(&bytes[..width]).map_err(|_| self.invalid_text())?;
        Ok(text.chars().next())
    }

    pub async fn next_chunk(&mut self) -> Result<Option<String>, FileError> {
        let result = self.next_chunk_inner().await;
        result.map_err(|error| {
            let phase = match error.code() {
                remote_exec_proto::rpc::RpcErrorCode::FileDecodeFailed => "decode",
                _ => "read",
            };
            error
                .with_fact("path", ExtensionValue::string(self.path.to_string_lossy()))
                .with_fact("phase", ExtensionValue::string(phase))
        })
    }

    async fn next_chunk_inner(&mut self) -> Result<Option<String>, FileError> {
        if self.summary.is_some() {
            return Ok(None);
        }
        let mut chunk = String::new();
        while chunk.len() < 32 * 1024 {
            if self.selection.range_finished() {
                let eof = self.next_byte().await?.is_none();
                let summary = self.selection.finish(eof, &mut chunk)?;
                self.summary = Some(summary);
                break;
            }
            let Some(character) = self.next_character().await? else {
                let summary = self.selection.finish(true, &mut chunk)?;
                self.summary = Some(summary);
                break;
            };
            self.selection.push(character, &mut chunk)?;
        }
        Ok((!chunk.is_empty()).then_some(chunk))
    }
}

struct ReadSelection {
    start: u64,
    end: u64,
    line: u64,
    active: bool,
    pending_cr: bool,
    returned: u64,
    emitted: u64,
    max_bytes: u64,
}

impl ReadSelection {
    fn new(offset: Option<u64>, limit: u64, max_bytes: u64) -> Self {
        let start = normalize_offset(offset);
        Self {
            start,
            end: start.saturating_add(limit - 1),
            line: 1,
            active: false,
            pending_cr: false,
            returned: 0,
            emitted: 0,
            max_bytes,
        }
    }
    fn append(&mut self, text: &str, output: &mut String) -> Result<(), FileError> {
        if text.len() as u64 > self.max_bytes.saturating_sub(self.emitted) {
            return Err(FileError::too_large(format!(
                "formatted read exceeds max_read_bytes {}",
                self.max_bytes
            ))
            .with_fact(
                "actual_bytes",
                ExtensionValue::uint(self.emitted + text.len() as u64),
            )
            .with_fact("limit_bytes", ExtensionValue::uint(self.max_bytes))
            .with_fact("limit_resource", ExtensionValue::string("formatted_bytes")));
        }
        self.emitted += text.len() as u64;
        output.push_str(text);
        Ok(())
    }
    fn range_finished(&self) -> bool {
        self.line > self.end
    }
    fn push(&mut self, ch: char, output: &mut String) -> Result<(), FileError> {
        let selected = self.line >= self.start && self.line <= self.end;
        if !self.active {
            self.active = true;
            if selected {
                let separator = if self.returned == 0 { "" } else { "\n" };
                self.append(&format!("{separator}{}: ", self.line), output)?;
                self.returned += 1;
            }
        }
        if ch == '\n' {
            self.pending_cr = false;
            self.active = false;
            self.line = self.line.saturating_add(1);
        } else if selected {
            if self.pending_cr {
                self.append("\r", output)?;
            }
            self.pending_cr = ch == '\r';
            if !self.pending_cr {
                self.append(ch.encode_utf8(&mut [0; 4]), output)?;
            }
        }
        Ok(())
    }
    fn finish(&mut self, eof: bool, output: &mut String) -> Result<FileReadSummary, FileError> {
        if self.pending_cr {
            self.append("\r", output)?;
            self.pending_cr = false;
        }
        let total = self.line - 1 + u64::from(self.active);
        let footer = if self.returned == 0 {
            if total == 0 {
                "(file is empty)".into()
            } else {
                format!("(offset out of range, file only has {total} lines)")
            }
        } else if eof {
            format!("\n\n(EOF reached, file has {total} lines)")
        } else {
            format!(
                "\n\n(showing lines {}-{}; total lines unknown)",
                self.start,
                self.start + self.returned - 1
            )
        };
        self.append(&footer, output)?;
        Ok(FileReadSummary {
            lines_returned: self.returned,
            total_lines: eof.then_some(total),
            eof,
        })
    }
}

pub async fn write_file_local(
    state: Arc<AppState>,
    req: FileWriteRequest,
) -> Result<FileWriteResponse, FileError> {
    let mut source =
        open_file_write(state, req.path, req.max_bytes, req.content.len() as u64).await?;
    for chunk in req.content.as_bytes().chunks(32 * 1024) {
        source.write_chunk(chunk).await?;
    }
    source.finish().await
}

pub struct FileWriteStream {
    file: TextWriter<tokio::fs::File>,
    path: PathBuf,
    carry: Vec<u8>,
    received: u64,
    expected: u64,
    lines: u64,
    last_newline: bool,
    created: bool,
}

pub async fn open_file_write(
    state: Arc<AppState>,
    path: String,
    max_bytes: u64,
    content_bytes: u64,
) -> Result<FileWriteStream, FileError> {
    open_file_write_cancellable(state, path, max_bytes, content_bytes, None).await
}

/// Cancellation blocks mutation after asynchronous encoding detection. The
/// final check deliberately does not promise to interrupt an accepted OS open.
pub async fn open_file_write_cancellable(
    state: Arc<AppState>,
    path: String,
    max_bytes: u64,
    content_bytes: u64,
    cancel: Option<&tokio_util::sync::CancellationToken>,
) -> Result<FileWriteStream, FileError> {
    if max_bytes == 0 {
        return Err(FileError::invalid_request(
            "write.max_bytes must be greater than zero",
        ));
    }
    enforce_max_bytes(Path::new(&path), content_bytes, max_bytes)?;
    let authority = PathAuthority::for_state(&state);
    let resolved = resolve_file_path(&authority, &path, SandboxAccess::Write)?;
    let target = ensure_writable_file_target(&authority, &resolved, max_bytes).await?;
    let encoding = if target.created {
        crate::text_file::TextEncoding::Utf8
    } else {
        let mut original = authority
            .open_read(&resolved)
            .await
            .map_err(|err| text_read_error(resolved.path(), TextFileError::Io(err)))?;
        probe_file_encoding(
            &mut original,
            state
                .config
                .experimental_apply_patch_target_encoding_autodetect,
            max_bytes,
            cancel,
        )
        .await
        .map_err(|err| text_read_error(resolved.path(), err))?
    };
    let path = resolved.path().to_path_buf();
    if cancel.is_some_and(tokio_util::sync::CancellationToken::is_cancelled) {
        return Err(
            FileError::write_failed("file write preparation was cancelled")
                .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
                .with_fact("phase", ExtensionValue::string("prepare")),
        );
    }
    let file = authority
        .open_write(&resolved, false)
        .await
        .map_err(|err| write_error(&path, err))?;
    let file = TextWriter::new(file, &encoding, Some(max_bytes))
        .await
        .map_err(|err| text_write_encoding_error(&path, err))?;
    Ok(FileWriteStream {
        file,
        path,
        carry: Vec::new(),
        received: 0,
        expected: content_bytes,
        lines: 0,
        last_newline: false,
        created: target.created,
    })
}

impl FileWriteStream {
    /// Join the file's accepted blocking write on cancellation. This publishes
    /// no successful operation result and cannot roll back a written prefix.
    pub async fn abort(mut self) -> std::io::Result<()> {
        self.file.flush().await
    }

    pub async fn write_chunk(&mut self, bytes: &[u8]) -> Result<(), FileError> {
        if bytes.len() as u64 > self.expected.saturating_sub(self.received) {
            return Err(
                FileError::invalid_request("file write exceeds its declared input length")
                    .with_fact("path", ExtensionValue::string(self.path.to_string_lossy()))
                    .with_fact("phase", ExtensionValue::string("receive"))
                    .with_fact("reason", ExtensionValue::string("file_write_length")),
            );
        }
        self.received += bytes.len() as u64;
        for &byte in bytes {
            if byte == b'\n' {
                self.lines += 1;
            }
            self.last_newline = byte == b'\n';
        }
        // Keep only a split UTF-8 code point across input blocks. A block does
        // not require a whole incoming document or an encoded-document copy.
        let mut combined = Vec::new();
        let bytes = if self.carry.is_empty() {
            bytes
        } else {
            combined.reserve(self.carry.len() + bytes.len());
            combined.append(&mut self.carry);
            combined.extend_from_slice(bytes);
            &combined
        };
        let valid = match std::str::from_utf8(bytes) {
            Ok(_) => bytes.len(),
            Err(error) if error.error_len().is_none() => error.valid_up_to(),
            Err(error) => {
                return Err(text_write_encoding_error(
                    &self.path,
                    TextFileError::Encode(error.to_string()),
                ));
            }
        };
        self.carry.extend_from_slice(&bytes[valid..]);
        let text = std::str::from_utf8(&bytes[..valid]).expect("validated UTF-8");
        self.file
            .write(text)
            .await
            .map_err(|err| text_write_encoding_error(&self.path, err))?;
        Ok(())
    }

    pub async fn finish(self) -> Result<FileWriteResponse, FileError> {
        if self.received != self.expected || !self.carry.is_empty() {
            return Err(FileError::invalid_request(
                "file write input is truncated or ends in incomplete UTF-8",
            )
            .with_fact("path", ExtensionValue::string(self.path.to_string_lossy()))
            .with_fact("phase", ExtensionValue::string("receive"))
            .with_fact("reason", ExtensionValue::string("file_write_length")));
        }
        self.file
            .finish()
            .await
            .map_err(|err| text_write_encoding_error(&self.path, err))?;
        Ok(FileWriteResponse {
            created: self.created,
            line_count: self.lines + u64::from(self.received > 0 && !self.last_newline),
        })
    }
}

pub async fn edit_file_local(
    state: Arc<AppState>,
    req: FileEditRequest,
) -> Result<FileEditResponse, FileError> {
    tracing::info!(
        target = %state.config.target,
        path = %req.path,
        old_string_len = req.old_string.len(),
        new_string_len = req.new_string.len(),
        replace_all = req.replace_all,
        max_bytes = req.max_bytes,
        "file edit received"
    );

    if req.max_bytes == 0 {
        return Err(FileError::invalid_request(
            "edit.max_bytes must be greater than zero",
        ));
    }
    if req.old_string.is_empty() {
        return Err(
            FileError::invalid_request("edit.old_string must not be empty")
                .with_fact("field", ExtensionValue::string("old_string")),
        );
    }

    let authority = PathAuthority::for_state(&state);
    let resolved_path = resolve_file_path(&authority, &req.path, SandboxAccess::Write)?;
    let path = resolved_path.path();
    let metadata = authority
        .stat(&resolved_path)
        .await
        .map_err(|err| metadata_error(path, err))?;
    if !metadata.is_file() {
        return Err(FileError::not_file(format!(
            "file path `{}` is not a file",
            path.display()
        )));
    }
    enforce_max_bytes(path, metadata.len(), req.max_bytes)?;

    let text =
        read_text_file_with_max_bytes(&state, &authority, &resolved_path, req.max_bytes).await?;
    let matches = text.text.match_indices(&req.old_string).count();
    match matches {
        0 => {
            return Err(FileError::old_string_not_found(format!(
                "old_string was not found in `{}`",
                path.display()
            )));
        }
        1 => {}
        count if !req.replace_all => {
            return Err(FileError::old_string_ambiguous(format!(
                "old_string matched {count} times in `{}`; set replace_all to replace every match",
                path.display()
            )));
        }
        _ => {}
    }

    text.encoding
        .validate_new_text(&req.new_string)
        .map_err(|err| text_write_encoding_error(path, err))?;
    let file = authority
        .open_write(&resolved_path, false)
        .await
        .map_err(|err| write_error(path, err))?;
    // The source remains one owner; expansion is written directly from slices
    // and the caller's replacement, not assembled as an updated document.
    let mut output = TextWriter::new(file, &text.encoding, None)
        .await
        .map_err(|err| text_write_encoding_error(path, err))?;
    let mut line_count = 0u64;
    let mut has_tail = false;
    let pieces = text
        .text
        .splitn(
            if req.replace_all { usize::MAX } else { 2 },
            &req.old_string,
        )
        .enumerate()
        .flat_map(|(index, original)| {
            [
                (index != 0).then_some(req.new_string.as_str()),
                Some(original),
            ]
            .into_iter()
            .flatten()
        })
        .inspect(|piece| {
            line_count += piece.bytes().filter(|byte| *byte == b'\n').count() as u64;
            if !piece.is_empty() {
                has_tail = !piece.ends_with('\n');
            }
        });
    output
        .write_pieces(pieces)
        .await
        .map_err(|err| text_write_encoding_error(path, err))?;
    output
        .finish()
        .await
        .map_err(|err| text_write_encoding_error(path, err))?;
    line_count += u64::from(has_tail);
    tracing::info!(
        target = %state.config.target,
        path = %path.display(),
        replacements = matches,
        line_count,
        "file edit completed"
    );

    Ok(FileEditResponse {
        replacements: matches as u64,
        line_count,
    })
}

struct WritableFileTarget {
    created: bool,
}

fn resolve_file_path(
    authority: &PathAuthority<'_>,
    raw: &str,
    access: SandboxAccess,
) -> Result<ResolvedHostPath, FileError> {
    authority.resolve(raw, access).map_err(FileError::from)
}

async fn ensure_writable_file_target(
    authority: &PathAuthority<'_>,
    resolved: &ResolvedHostPath,
    max_bytes: u64,
) -> Result<WritableFileTarget, FileError> {
    let path = resolved.path();
    match authority.stat(resolved).await {
        Ok(metadata) if metadata.is_file() => {
            enforce_max_bytes(path, metadata.len(), max_bytes)?;
            Ok(WritableFileTarget { created: false })
        }
        Ok(_) => Err(
            FileError::not_file(format!("file path `{}` is not a file", path.display()))
                .with_fact("path", ExtensionValue::string(path.to_string_lossy())),
        ),
        Err(err) if err.kind() == ErrorKind::NotFound => Ok(WritableFileTarget { created: true }),
        Err(err) => Err(FileError::write_failed(format!(
            "unable to access file `{}`: {err}",
            path.display()
        ))
        .with_io(err)
        .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
        .with_fact("phase", ExtensionValue::string("metadata"))),
    }
}

async fn read_text_file_with_max_bytes(
    state: &Arc<AppState>,
    authority: &PathAuthority<'_>,
    resolved: &ResolvedHostPath,
    max_bytes: u64,
) -> Result<TextFile, FileError> {
    let path = resolved.path();
    let mut file = authority
        .open_read(resolved)
        .await
        .map_err(|err| text_read_error(path, TextFileError::Io(err)))?;
    let metadata = file
        .metadata()
        .await
        .map_err(|err| text_read_error(path, TextFileError::Io(err)))?;
    enforce_max_bytes(path, metadata.len(), max_bytes)?;
    let bytes = crate::bounded_read::read_up_to(&mut file, max_bytes.saturating_add(1))
        .await
        .map_err(|err| text_read_error(path, TextFileError::Io(err)))?;
    enforce_max_bytes(path, bytes.len() as u64, max_bytes)?;
    TextFile::from_bytes(
        bytes,
        state
            .config
            .experimental_apply_patch_target_encoding_autodetect,
    )
    .map_err(|err| text_read_error(path, err))
}

fn normalize_offset(offset: Option<u64>) -> u64 {
    match offset {
        None | Some(0) => 1,
        Some(value) => value,
    }
}

#[cfg(test)]
fn count_lines(text: &str) -> u64 {
    text.lines().count() as u64
}

fn metadata_error(path: &Path, err: std::io::Error) -> FileError {
    let failure = if err.kind() == ErrorKind::NotFound {
        FileError::missing(format!("unable to locate file `{}`: {err}", path.display()))
    } else {
        FileError::read_failed(format!("unable to access file `{}`: {err}", path.display()))
    };
    failure
        .with_io(err)
        .with_fact("phase", ExtensionValue::string("metadata"))
        .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
}

fn enforce_max_bytes(path: &Path, len: u64, max_bytes: u64) -> Result<(), FileError> {
    if len > max_bytes {
        return Err(FileError::too_large(format!(
            "file `{}` is {len} bytes, exceeding max_read_bytes {max_bytes}",
            path.display()
        ))
        .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
        .with_fact("actual_bytes", ExtensionValue::uint(len))
        .with_fact("limit_bytes", ExtensionValue::uint(max_bytes))
        .with_fact("limit_resource", ExtensionValue::string("file_bytes")));
    }
    Ok(())
}

fn text_read_error(path: &Path, err: TextFileError) -> FileError {
    let failure = match err {
        TextFileError::TooLarge(limit) => FileError::too_large(format!(
            "file `{}`: file exceeds max_read_bytes {limit}",
            path.display()
        ))
        .with_fact("limit_resource", ExtensionValue::string("file_bytes"))
        .with_fact("limit_bytes", ExtensionValue::uint(limit))
        .with_fact("phase", ExtensionValue::string("read")),
        TextFileError::Io(error) => {
            FileError::read_failed(format!("unable to read file `{}`: {error}", path.display()))
                .with_io(error)
                .with_fact("phase", ExtensionValue::string("read"))
        }
        error => FileError::decode_failed(format!(
            "unable to decode file `{}` as text: {error}",
            path.display()
        ))
        .with_fact("phase", ExtensionValue::string("decode")),
    };
    failure.with_fact("path", ExtensionValue::string(path.to_string_lossy()))
}

fn text_write_encoding_error(path: &Path, err: TextFileError) -> FileError {
    match err {
        TextFileError::TooLarge(limit) => {
            return FileError::too_large(format!(
                "file `{}`: file exceeds max_read_bytes {limit}",
                path.display()
            ))
            .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
            .with_fact("phase", ExtensionValue::string("encode"))
            .with_fact(
                "limit_resource",
                ExtensionValue::string("encoded_file_bytes"),
            )
            .with_fact("limit_bytes", ExtensionValue::uint(limit));
        }
        TextFileError::Io(err) => return write_error(path, err),
        err => FileError::write_failed(format!(
            "unable to encode updated text for file `{}`: {err}",
            path.display()
        ))
        .with_fact("phase", ExtensionValue::string("encode"))
        .with_fact("path", ExtensionValue::string(path.to_string_lossy())),
    }
}

fn write_error(path: &Path, err: std::io::Error) -> FileError {
    FileError::write_failed(format!("unable to write file `{}`: {err}", path.display()))
        .with_io(err)
        .with_fact("phase", ExtensionValue::string("write"))
        .with_fact("path", ExtensionValue::string(path.to_string_lossy()))
}

#[cfg(test)]
mod tests {
    use super::{ReadSelection, count_lines, should_probe_file_encoding};
    use remote_exec_proto::id_tlv::extensions::ExtensionValue;

    #[test]
    fn read_probe_considers_ascii_compatible_iso2022_jp_signatures() {
        let bytes = encoding_rs::ISO_2022_JP.encode("日本語\n").0.into_owned();
        assert!(std::str::from_utf8(&bytes).is_ok());
        assert!(should_probe_file_encoding(&bytes, true));
        assert!(should_probe_file_encoding(b"ASCII prefix\x1b", true));
        assert!(!should_probe_file_encoding(&bytes, false));
        assert!(!should_probe_file_encoding(b"ordinary utf8 text", true));
    }

    #[tokio::test]
    async fn truncated_legacy_character_maps_to_file_decode_failed() {
        use super::{FileReadStream, LegacyReadDecoder, ReadEncoding};
        let temp = tempfile::tempdir().unwrap();
        let path = temp.path().join("legacy.txt");
        let expected_path = path.to_string_lossy().into_owned();
        std::fs::write(&path, [0x82]).unwrap(); // Incomplete Shift_JIS lead byte.
        let mut stream = FileReadStream {
            file: tokio::fs::File::open(&path).await.unwrap(),
            path,
            input: vec![0; 32].into_boxed_slice(),
            input_at: 0,
            input_len: 0,
            encoding: ReadEncoding::Utf8,
            legacy: Some(LegacyReadDecoder {
                decoder: encoding_rs::SHIFT_JIS.new_decoder_without_bom_handling(),
                output: vec![0; 32].into_boxed_slice(),
                at: 0,
                len: 0,
                finished: false,
            }),
            selection: ReadSelection::new(None, 2, 128),
            summary: None,
        };
        let error = stream.next_chunk().await.unwrap_err();
        assert_eq!(
            error.code(),
            remote_exec_proto::rpc::RpcErrorCode::FileDecodeFailed
        );
        let host_error: crate::error::HostRpcError = error.into();
        assert_eq!(
            host_error
                .details
                .get("path")
                .and_then(ExtensionValue::as_str),
            Some(expected_path.as_str())
        );
        assert_eq!(
            host_error
                .details
                .get("phase")
                .and_then(ExtensionValue::as_str),
            Some("decode")
        );
        assert!(stream.completion().is_none());
    }

    #[tokio::test]
    async fn conversion_flush_io_failure_maps_to_file_write_failed() {
        use crate::text_file::{TextEncoding, TextWriter};
        let (writer, reader) = tokio::io::duplex(8);
        let encoding = TextEncoding::Detected {
            encoding: encoding_rs::UTF_16LE,
            bom: vec![0xff, 0xfe],
        };
        let mut writer = TextWriter::new(writer, &encoding, None).await.unwrap();
        writer.write("text").await.unwrap();
        drop(reader);
        let error = writer.finish().await.unwrap_err();
        let error = super::text_write_encoding_error(std::path::Path::new("utf16.txt"), error);
        assert_eq!(
            error.code(),
            remote_exec_proto::rpc::RpcErrorCode::FileWriteFailed
        );
        assert!(error.to_string().contains("unable to write file"));
        let host_error: crate::error::HostRpcError = error.into();
        assert_eq!(
            host_error
                .details
                .get("phase")
                .and_then(ExtensionValue::as_str),
            Some("write")
        );
    }

    #[test]
    fn selected_lines_stream_crlf_and_unknown_total() {
        let mut selection = ReadSelection::new(Some(0), 2, 1024);
        let mut output = String::new();
        for ch in "a\r\nb\n".chars() {
            selection.push(ch, &mut output).unwrap();
        }
        assert!(selection.range_finished());
        let summary = selection.finish(false, &mut output).unwrap();
        assert_eq!(
            output,
            "1: a\n2: b\n\n(showing lines 1-2; total lines unknown)"
        );
        assert_eq!(summary.total_lines, None);
        assert_eq!(summary.lines_returned, 2);
    }

    #[test]
    fn line_count_handles_trailing_newlines() {
        assert_eq!(count_lines("a\nb\n"), 2);
        assert_eq!(count_lines("\n\n"), 2);
        assert_eq!(count_lines(""), 0);
    }
}
