use std::io::ErrorKind;
use std::path::{Path, PathBuf};
use std::sync::Arc;

use tokio::io::{AsyncReadExt, AsyncSeekExt, AsyncWriteExt};

use remote_exec_proto::rpc::{
    FileEditRequest, FileEditResponse, FileReadRequest, FileReadResponse, FileWriteRequest,
    FileWriteResponse,
};

use crate::AppState;
use crate::error::FileError;
use crate::host_path::ResolvedHostPath;
use crate::path_authority::PathAuthority;
use crate::sandbox::SandboxAccess;
use crate::text_file::{
    TextEncoding, TextFile, TextFileError, TextFileErrorKind, probe_file_encoding,
};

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
        return Err(FileError::not_file(format!(
            "file path `{}` is not a file",
            path.display()
        )));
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
    if autodetect && input_len >= 2 && matches!(&input[..2], [0xff, 0xfe] | [0xfe, 0xff]) {
        encoding = ReadEncoding::Utf16 {
            little_endian: input[0] == 0xff,
        };
        input_at = 2;
    } else if autodetect
        && std::str::from_utf8(&input[..input_len]).is_err_and(|err| err.error_len().is_some())
    {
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
            )));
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
    file: tokio::fs::File,
    path: PathBuf,
    encoding: TextEncoding,
    carry: Vec<u8>,
    received: u64,
    expected: u64,
    encoded: u64,
    max_bytes: u64,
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
        TextEncoding::Utf8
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
        return Err(FileError::write_failed(
            "file write preparation was cancelled",
        ));
    }
    let mut file = authority
        .open_write(&resolved, false)
        .await
        .map_err(|err| write_error(&path, err))?;
    file.write_all(encoding.bom())
        .await
        .map_err(|err| write_error(&path, err))?;
    let encoded = encoding.bom().len() as u64;
    Ok(FileWriteStream {
        file,
        path,
        encoding,
        carry: Vec::new(),
        received: 0,
        expected: content_bytes,
        encoded,
        max_bytes,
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
            return Err(FileError::invalid_request(
                "file write exceeds its declared input length",
            ));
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
        if self.encoding.is_utf8() {
            enforce_max_bytes(
                &self.path,
                self.encoded.saturating_add(valid as u64),
                self.max_bytes,
            )?;
            self.file
                .write_all(text.as_bytes())
                .await
                .map_err(|err| write_error(&self.path, err))?;
            self.encoded += valid as u64;
        } else {
            let mut start = 0;
            while start < text.len() {
                let mut end = (start + 32 * 1024).min(text.len());
                while !text.is_char_boundary(end) {
                    end -= 1;
                }
                let encoded = self
                    .encoding
                    .encode_content(&text[start..end])
                    .map_err(|err| text_write_encoding_error(&self.path, err))?;
                enforce_max_bytes(
                    &self.path,
                    self.encoded.saturating_add(encoded.len() as u64),
                    self.max_bytes,
                )?;
                self.file
                    .write_all(&encoded)
                    .await
                    .map_err(|err| write_error(&self.path, err))?;
                self.encoded += encoded.len() as u64;
                start = end;
            }
        }
        Ok(())
    }

    pub async fn finish(mut self) -> Result<FileWriteResponse, FileError> {
        if self.received != self.expected || !self.carry.is_empty() {
            return Err(FileError::invalid_request(
                "file write input is truncated or ends in incomplete UTF-8",
            ));
        }
        self.file
            .flush()
            .await
            .map_err(|err| write_error(&self.path, err))?;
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
        return Err(FileError::invalid_request(
            "edit.old_string must not be empty",
        ));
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

    let updated = if req.replace_all {
        text.text.replace(&req.old_string, &req.new_string)
    } else {
        text.text.replacen(&req.old_string, &req.new_string, 1)
    };
    let content = text
        .encode(&updated)
        .map_err(|err| text_write_encoding_error(path, err))?;
    write_all(&authority, &resolved_path, false, &content)
        .await
        .map_err(|err| write_error(path, err))?;
    let line_count = count_lines(&updated);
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

async fn write_all(
    authority: &PathAuthority<'_>,
    path: &ResolvedHostPath,
    create_parent: bool,
    content: &[u8],
) -> std::io::Result<()> {
    let mut file = authority.open_write(path, create_parent).await?;
    file.write_all(content).await?;
    file.flush().await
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
        Ok(_) => Err(FileError::not_file(format!(
            "file path `{}` is not a file",
            path.display()
        ))),
        Err(err) if err.kind() == ErrorKind::NotFound => Ok(WritableFileTarget { created: true }),
        Err(err) => Err(FileError::write_failed(format!(
            "unable to access file `{}`: {err}",
            path.display()
        ))),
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

fn count_lines(text: &str) -> u64 {
    text.lines().count() as u64
}

fn metadata_error(path: &Path, err: std::io::Error) -> FileError {
    if err.kind() == ErrorKind::NotFound {
        FileError::missing(format!("unable to locate file `{}`: {err}", path.display()))
    } else {
        FileError::read_failed(format!("unable to access file `{}`: {err}", path.display()))
    }
}

fn enforce_max_bytes(path: &Path, len: u64, max_bytes: u64) -> Result<(), FileError> {
    if len > max_bytes {
        return Err(FileError::too_large(format!(
            "file `{}` is {len} bytes, exceeding max_read_bytes {max_bytes}",
            path.display()
        )));
    }
    Ok(())
}

fn text_read_error(path: &Path, err: TextFileError) -> FileError {
    match err.kind() {
        TextFileErrorKind::TooLarge => {
            FileError::too_large(format!("file `{}`: {err}", path.display()))
        }
        TextFileErrorKind::Io => {
            FileError::read_failed(format!("unable to read file `{}`: {err}", path.display()))
        }
        TextFileErrorKind::Decode | TextFileErrorKind::Encode | TextFileErrorKind::Binary => {
            FileError::decode_failed(format!(
                "unable to decode file `{}` as text: {err}",
                path.display()
            ))
        }
    }
}

fn text_write_encoding_error(path: &Path, err: TextFileError) -> FileError {
    FileError::write_failed(format!(
        "unable to encode updated text for file `{}`: {err}",
        path.display()
    ))
}

fn write_error(path: &Path, err: std::io::Error) -> FileError {
    FileError::write_failed(format!("unable to write file `{}`: {err}", path.display()))
}

#[cfg(test)]
mod tests {
    use super::{ReadSelection, count_lines};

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
