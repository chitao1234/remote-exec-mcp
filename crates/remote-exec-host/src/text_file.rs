use std::borrow::Cow;
use std::collections::VecDeque;
use std::fmt;
use tokio::io::{AsyncRead, AsyncReadExt, AsyncSeekExt, AsyncWrite, AsyncWriteExt, BufWriter};
use tokio_util::sync::CancellationToken;

use chardetng::{EncodingDetector, Iso2022JpDetection, Utf8Detection};
use encoding_rs::{
    DecoderResult, EncoderResult, Encoding, GB18030, GBK, ISO_2022_JP, UTF_8, UTF_16BE, UTF_16LE,
};

#[derive(Debug, Clone)]
pub(crate) struct TextFile {
    pub(crate) text: String,
    pub(crate) encoding: TextEncoding,
}

#[derive(Debug, Clone)]
pub(crate) enum TextEncoding {
    Utf8,
    Detected {
        encoding: &'static Encoding,
        bom: Vec<u8>,
    },
}

#[derive(Debug)]
pub(crate) enum TextFileError {
    Io(std::io::Error),
    Decode(String),
    Encode(String),
    Binary(String),
    TooLarge(u64),
}

impl TextFile {
    /// Load one patch source. UTF-8 transfers the raw allocation directly;
    /// other encodings release it before collecting the decoded document.
    pub(crate) async fn read_file(
        file: &mut tokio::fs::File,
        allow_autodetect: bool,
        max_bytes: u64,
    ) -> Result<Self, TextFileError> {
        let length = file.metadata().await.map_err(TextFileError::Io)?.len();
        if length > max_bytes {
            return Err(TextFileError::TooLarge(max_bytes));
        }
        let mut bytes = Vec::with_capacity(length.min(usize::MAX as u64) as usize);
        file.take(max_bytes.saturating_add(1))
            .read_to_end(&mut bytes)
            .await
            .map_err(TextFileError::Io)?;
        if bytes.len() as u64 > max_bytes {
            return Err(TextFileError::TooLarge(max_bytes));
        }

        // Canonical ISO-2022-JP can be ASCII and must precede UTF-8 identity.
        // Validate the candidate into a discard sink, retaining only scratch.
        let mut decoded_bytes = 0;
        let iso = if allow_autodetect
            && Encoding::for_bom(&bytes).is_none()
            && has_iso2022_jp_jis_escape(&bytes)
        {
            let mut input = bytes.as_slice();
            match decode_validated_reader(&mut input, ISO_2022_JP, 0, max_bytes, None, |block| {
                decoded_bytes += block.len();
            })
            .await
            {
                Ok(()) => true,
                Err(error @ TextFileError::Binary(_)) => return Err(error),
                Err(_) => false,
            }
        } else {
            false
        };
        let (encoding, bom) = if iso {
            (ISO_2022_JP, Vec::new())
        } else {
            match String::from_utf8(bytes) {
                Ok(text) => {
                    return Ok(Self {
                        text,
                        encoding: TextEncoding::Utf8,
                    });
                }
                Err(error) if !allow_autodetect => {
                    return Err(TextFileError::Decode(error.to_string()));
                }
                Err(error) => bytes = error.into_bytes(),
            }
            let (encoding, bom_len) = detect_encoding(&bytes);
            // Count into a discard sink before releasing the raw document.
            // Otherwise geometric growth can transiently retain two large
            // decoded allocations, undoing the source-buffer memory saving.
            decoded_bytes = 0;
            let mut input = &bytes[bom_len..];
            decode_validated_reader(
                &mut input,
                encoding,
                bom_len as u64,
                max_bytes,
                None,
                |block| decoded_bytes += block.len(),
            )
            .await?;
            (encoding, bytes[..bom_len].to_vec())
        };
        drop(bytes);
        file.seek(std::io::SeekFrom::Start(bom.len() as u64))
            .await
            .map_err(TextFileError::Io)?;
        let mut text = String::with_capacity(decoded_bytes);
        decode_validated_reader(file, encoding, bom.len() as u64, max_bytes, None, |block| {
            text.push_str(block)
        })
        .await?;
        Ok(Self {
            text,
            encoding: TextEncoding::Detected { encoding, bom },
        })
    }

    #[cfg(test)]
    pub(crate) fn encode(&self, text: &str) -> Result<Vec<u8>, TextFileError> {
        match &self.encoding {
            TextEncoding::Utf8 => Ok(text.as_bytes().to_vec()),
            TextEncoding::Detected { encoding, bom } => {
                let encoded = encode_text_for_encoding(encoding, text)?;
                let mut output = Vec::with_capacity(bom.len() + encoded.len());
                output.extend_from_slice(bom);
                output.extend_from_slice(&encoded);
                Ok(output)
            }
        }
    }

    pub(crate) fn from_bytes(
        bytes: Vec<u8>,
        allow_encoding_autodetect: bool,
    ) -> Result<Self, TextFileError> {
        if allow_encoding_autodetect
            && Encoding::for_bom(&bytes).is_none()
            && has_iso2022_jp_jis_escape(&bytes)
        {
            if let Ok(text) = decode_without_replacement(ISO_2022_JP, &bytes) {
                if text_has_exact_encoding_roundtrip(ISO_2022_JP, &text, &bytes) {
                    if !looks_like_text(&text) {
                        return Err(TextFileError::Binary(
                            "detected ISO-2022-JP content does not look like text".into(),
                        ));
                    }
                    return Ok(Self {
                        text: text.into_owned(),
                        encoding: TextEncoding::Detected {
                            encoding: ISO_2022_JP,
                            bom: Vec::new(),
                        },
                    });
                }
            }
        }
        match String::from_utf8(bytes) {
            Ok(text) => Ok(Self {
                text,
                encoding: TextEncoding::Utf8,
            }),
            Err(err) if allow_encoding_autodetect => {
                let bytes = err.into_bytes();
                let (encoding, bom_len) = detect_encoding(&bytes);
                let content_bytes = &bytes[bom_len..];
                let text = decode_without_replacement(encoding, content_bytes)?.into_owned();

                if !looks_like_text(&text) {
                    return Err(TextFileError::Binary(format!(
                        "detected {} content does not look like text",
                        encoding.name()
                    )));
                }

                if !text_has_exact_encoding_roundtrip(encoding, &text, content_bytes) {
                    return Err(TextFileError::Decode(format!(
                        "detected {} content did not round-trip cleanly",
                        encoding.name()
                    )));
                }

                Ok(Self {
                    text,
                    encoding: TextEncoding::Detected {
                        encoding,
                        bom: bytes[..bom_len].to_vec(),
                    },
                })
            }
            Err(err) => Err(TextFileError::Decode(err.to_string())),
        }
    }
}

impl TextEncoding {
    pub(crate) fn encoder(&self) -> TextEncoder {
        let encoding = match self {
            Self::Utf8 => UTF_8,
            Self::Detected { encoding, .. } => *encoding,
        };
        TextEncoder {
            kind: if encoding == UTF_8 {
                EncoderKind::Utf8
            } else if encoding == UTF_16LE || encoding == UTF_16BE {
                EncoderKind::Utf16(encoding == UTF_16LE)
            } else {
                EncoderKind::Legacy(encoding.new_encoder())
            },
            scratch: vec![0; if encoding == UTF_8 { 0 } else { 32 * 1024 }].into_boxed_slice(),
            finished: false,
        }
    }

    /// Preflight only text introduced by the caller. Retained source text is
    /// encoded as it is written and can still fail after truncation.
    pub(crate) fn validate_new_text(&self, text: &str) -> Result<(), TextFileError> {
        self.validate_new_texts(std::iter::once(text))
    }

    pub(crate) fn validate_new_texts<'a>(
        &self,
        texts: impl IntoIterator<Item = &'a str>,
    ) -> Result<(), TextFileError> {
        if self.is_utf8() {
            return Ok(());
        }
        let mut encoder = self.encoder();
        for mut text in texts {
            while !text.is_empty() {
                let (read, _) = encoder.next(text, false)?;
                text = &text[read..];
            }
        }
        loop {
            let (_, bytes) = encoder.next("", true)?;
            if bytes.is_empty() {
                return Ok(());
            }
        }
    }
    pub(crate) fn decoder(&self) -> encoding_rs::Decoder {
        match self {
            Self::Utf8 => UTF_8.new_decoder_without_bom_handling(),
            Self::Detected { encoding, .. } => encoding.new_decoder_without_bom_handling(),
        }
    }

    pub(crate) fn bom(&self) -> &[u8] {
        match self {
            Self::Utf8 => &[],
            Self::Detected { bom, .. } => bom,
        }
    }

    #[cfg(test)]
    pub(crate) fn encode_content(&self, text: &str) -> Result<Vec<u8>, TextFileError> {
        match self {
            Self::Utf8 => Ok(text.as_bytes().to_vec()),
            Self::Detected { encoding, .. } => encode_text_for_encoding(encoding, text),
        }
    }

    pub(crate) fn is_utf8(&self) -> bool {
        matches!(self, Self::Utf8)
    }
}

enum EncoderKind {
    Utf8,
    Utf16(bool),
    Legacy(encoding_rs::Encoder),
}

/// One encoder lives across all result spans, including legacy shift state.
pub(crate) struct TextEncoder {
    kind: EncoderKind,
    scratch: Box<[u8]>,
    finished: bool,
}

impl TextEncoder {
    fn next<'a>(
        &'a mut self,
        text: &'a str,
        last: bool,
    ) -> Result<(usize, &'a [u8]), TextFileError> {
        if self.finished {
            debug_assert!(text.is_empty());
            return Ok((0, &[]));
        }
        match &mut self.kind {
            EncoderKind::Utf8 => {
                self.finished = last;
                Ok((text.len(), text.as_bytes()))
            }
            EncoderKind::Utf16(little_endian) => {
                let mut read = 0;
                let mut written = 0;
                for ch in text.chars() {
                    let count = ch.len_utf16() * 2;
                    if count > self.scratch.len() - written {
                        break;
                    }
                    for unit in ch.encode_utf16(&mut [0; 2]) {
                        let bytes = if *little_endian {
                            unit.to_le_bytes()
                        } else {
                            unit.to_be_bytes()
                        };
                        self.scratch[written..written + 2].copy_from_slice(&bytes);
                        written += 2;
                    }
                    read += ch.len_utf8();
                }
                self.finished = last && read == text.len();
                Ok((read, &self.scratch[..written]))
            }
            EncoderKind::Legacy(encoder) => {
                let (result, read, written) =
                    encoder.encode_from_utf8_without_replacement(text, &mut self.scratch, last);
                if let EncoderResult::Unmappable(ch) = result {
                    return Err(TextFileError::Encode(format!(
                        "updated text character {ch:?} cannot be represented in detected {} encoding",
                        encoder.encoding().name()
                    )));
                }
                self.finished = last && result == EncoderResult::InputEmpty;
                Ok((read, &self.scratch[..written]))
            }
        }
    }
}

/// The file owns accepted writes; conversion holds one bounded scratch buffer.
/// No complete updated document or encoded-document copy is retained.
pub(crate) struct TextWriter<W> {
    writer: BufWriter<W>,
    encoder: TextEncoder,
    written: u64,
    limit: Option<u64>,
}

impl<W: AsyncWrite + Unpin> TextWriter<W> {
    pub(crate) async fn new(
        writer: W,
        encoding: &TextEncoding,
        limit: Option<u64>,
    ) -> Result<Self, TextFileError> {
        let mut output = Self {
            writer: BufWriter::with_capacity(32 * 1024, writer),
            encoder: encoding.encoder(),
            written: 0,
            limit,
        };
        Self::write_bytes(
            &mut output.writer,
            &mut output.written,
            output.limit,
            encoding.bom(),
        )
        .await?;
        Ok(output)
    }

    async fn write_bytes(
        writer: &mut BufWriter<W>,
        written: &mut u64,
        limit: Option<u64>,
        bytes: &[u8],
    ) -> Result<(), TextFileError> {
        let next = written
            .checked_add(bytes.len() as u64)
            .ok_or_else(|| TextFileError::TooLarge(limit.unwrap_or(u64::MAX)))?;
        if let Some(limit) = limit.filter(|limit| next > *limit) {
            return Err(TextFileError::TooLarge(limit));
        }
        writer.write_all(bytes).await.map_err(TextFileError::Io)?;
        *written = next;
        Ok(())
    }

    pub(crate) async fn write(&mut self, mut text: &str) -> Result<(), TextFileError> {
        while !text.is_empty() {
            let (read, bytes) = self.encoder.next(text, false)?;
            Self::write_bytes(&mut self.writer, &mut self.written, self.limit, bytes).await?;
            text = &text[read..];
        }
        Ok(())
    }

    /// Coalesce only spans already available to this result. This avoids an
    /// encoder/future call for every short source line or replacement without
    /// waiting for a timer or retaining a document-sized output buffer.
    #[allow(
        clippy::manual_async_fn,
        reason = "Rust 1.85 needs the explicit Send future boundary for borrowed iterator spans"
    )]
    pub(crate) fn write_pieces<'a, 'writer, I>(
        &'writer mut self,
        pieces: I,
    ) -> impl std::future::Future<Output = Result<(), TextFileError>> + Send + 'writer
    where
        'a: 'writer,
        W: Send,
        I: IntoIterator<Item = &'a str> + Send + 'writer,
        I::IntoIter: Send,
    {
        async move {
            const BATCH_BYTES: usize = 32 * 1024;
            let mut batch = String::with_capacity(BATCH_BYTES);
            for piece in pieces {
                if piece.len() >= BATCH_BYTES {
                    if !batch.is_empty() {
                        self.write(&batch).await?;
                        batch.clear();
                    }
                    self.write(piece).await?;
                } else {
                    if piece.len() > BATCH_BYTES - batch.len() {
                        self.write(&batch).await?;
                        batch.clear();
                    }
                    batch.push_str(piece);
                }
            }
            if !batch.is_empty() {
                self.write(&batch).await?;
            }
            Ok(())
        }
    }

    pub(crate) async fn finish(mut self) -> Result<(), TextFileError> {
        loop {
            let (_, bytes) = self.encoder.next("", true)?;
            if bytes.is_empty() {
                break;
            }
            Self::write_bytes(&mut self.writer, &mut self.written, self.limit, bytes).await?;
        }
        self.flush().await.map_err(TextFileError::Io)
    }

    pub(crate) async fn flush(&mut self) -> std::io::Result<()> {
        self.writer.flush().await
    }
}

impl fmt::Display for TextFileError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Self::Io(err) => write!(f, "{err}"),
            Self::TooLarge(limit) => write!(f, "file exceeds max_read_bytes {limit}"),
            Self::Decode(message) | Self::Encode(message) | Self::Binary(message) => {
                f.write_str(message)
            }
        }
    }
}

impl std::error::Error for TextFileError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        match self {
            Self::Io(err) => Some(err),
            Self::Decode(_) | Self::Encode(_) | Self::Binary(_) | Self::TooLarge(_) => None,
        }
    }
}

fn check_probe_cancel(cancel: Option<&CancellationToken>) -> Result<(), TextFileError> {
    if cancel.is_some_and(CancellationToken::is_cancelled) {
        return Err(TextFileError::Io(std::io::Error::new(
            std::io::ErrorKind::Interrupted,
            "file encoding probe was cancelled",
        )));
    }
    Ok(())
}

/// Select only an encoding descriptor. Detection and validation retain fixed
/// work buffers, never the old document. UTF-8 keeps priority over detection,
/// including a UTF-8 BOM, matching TextFile::from_bytes.
pub(crate) async fn probe_file_encoding(
    file: &mut tokio::fs::File,
    allow_autodetect: bool,
    max_bytes: u64,
    cancel: Option<&CancellationToken>,
) -> Result<TextEncoding, TextFileError> {
    file.rewind().await.map_err(TextFileError::Io)?;
    let mut input = vec![0; 32 * 1024].into_boxed_slice();
    let mut scratch = vec![0; 32 * 1024].into_boxed_slice();
    let mut utf8 = UTF_8.new_decoder_without_bom_handling();
    let mut valid_utf8 = true;
    let mut detector = allow_autodetect.then(|| EncodingDetector::new(Iso2022JpDetection::Allow));
    let mut prefix = Vec::with_capacity(1024);
    let mut iso2022_jp_probe = Iso2022JpProbe::default();
    let mut iso2022_jp_validator: Option<Iso2022JpValidator> = None;
    let mut iso2022_jp_prefix_possible = allow_autodetect;
    let mut iso2022_jp_prefix_characters = 0;
    let mut iso2022_jp_prefix_controls = 0;
    let mut total = 0u64;
    loop {
        check_probe_cancel(cancel)?;
        let wanted = input.len().min(
            max_bytes
                .saturating_sub(total)
                .saturating_add(1)
                .min(usize::MAX as u64) as usize,
        );
        let count = file
            .read(&mut input[..wanted])
            .await
            .map_err(TextFileError::Io)?;
        total = total.saturating_add(count as u64);
        if total > max_bytes {
            return Err(TextFileError::TooLarge(max_bytes));
        }
        prefix.extend(
            input[..count]
                .iter()
                .take(1024_usize.saturating_sub(prefix.len())),
        );
        iso2022_jp_probe.feed(&input[..count]);
        if let Some(validator) = &mut iso2022_jp_validator {
            if !validator.feed(&input[..count], count == 0) {
                iso2022_jp_validator = None;
            }
        } else if iso2022_jp_prefix_possible {
            if let Some(escape_at) = input[..count].iter().position(|&byte| byte == 0x1b) {
                let ascii_prefix = &input[..escape_at];
                if record_iso2022_jp_ascii_prefix(
                    ascii_prefix,
                    &mut iso2022_jp_prefix_characters,
                    &mut iso2022_jp_prefix_controls,
                ) {
                    let mut validator = Iso2022JpValidator::new(
                        iso2022_jp_prefix_characters,
                        iso2022_jp_prefix_controls,
                    );
                    if validator.feed(&input[escape_at..count], count == 0) {
                        iso2022_jp_validator = Some(validator);
                    }
                }
                iso2022_jp_prefix_possible = false;
            } else if !record_iso2022_jp_ascii_prefix(
                &input[..count],
                &mut iso2022_jp_prefix_characters,
                &mut iso2022_jp_prefix_controls,
            ) {
                iso2022_jp_prefix_possible = false;
            }
        }
        if let Some(detector) = &mut detector {
            detector.feed(&input[..count], count == 0);
        }
        if valid_utf8 {
            let mut consumed = 0;
            loop {
                let (result, read, _) = utf8.decode_to_utf8_without_replacement(
                    &input[consumed..count],
                    &mut scratch,
                    count == 0,
                );
                consumed += read;
                match result {
                    DecoderResult::InputEmpty => break,
                    DecoderResult::OutputFull => {}
                    DecoderResult::Malformed(_, _) => {
                        valid_utf8 = false;
                        break;
                    }
                }
            }
        }
        if count == 0 {
            break;
        }
    }
    let has_utf8_bom = prefix.starts_with(&[0xef, 0xbb, 0xbf]);
    if allow_autodetect
        && !has_utf8_bom
        && iso2022_jp_probe.has_jis_escape
        && iso2022_jp_validator.is_some()
    {
        file.rewind().await.map_err(TextFileError::Io)?;
        return Ok(TextEncoding::Detected {
            encoding: ISO_2022_JP,
            bom: Vec::new(),
        });
    }
    if valid_utf8 {
        file.rewind().await.map_err(TextFileError::Io)?;
        return Ok(TextEncoding::Utf8);
    }
    let (encoding, bom_len) = {
        let Some(detector) = detector else {
            return Err(TextFileError::Decode(
                "target file is not valid UTF-8 text".into(),
            ));
        };
        if let Some((encoding, bom)) = Encoding::for_bom(&prefix) {
            (encoding, bom)
        } else if let Some(encoding) = bomless_utf16_encoding(&prefix, total) {
            (encoding, 0)
        } else {
            (detector.guess(None, Utf8Detection::Allow), 0)
        }
    };
    let encoding = if encoding == GBK { GB18030 } else { encoding };
    validate_detected_stream(file, encoding, bom_len, max_bytes, cancel).await?;
    file.rewind().await.map_err(TextFileError::Io)?;
    Ok(TextEncoding::Detected {
        encoding,
        bom: prefix[..bom_len].to_vec(),
    })
}

/// Validates an ISO-2022-JP candidate alongside the UTF-8/detector pass. The
/// candidate decoder and encoder retain their state across input chunks, so a
/// successful candidate needs no separate file validation pass.
struct Iso2022JpValidator {
    decoder: encoding_rs::Decoder,
    encoder: encoding_rs::Encoder,
    originals: VecDeque<u8>,
    decoded: Box<[u8]>,
    encoded: Box<[u8]>,
    characters: u64,
    controls: u64,
}

impl Iso2022JpValidator {
    fn new(characters: u64, controls: u64) -> Self {
        Self {
            decoder: ISO_2022_JP.new_decoder_without_bom_handling(),
            encoder: ISO_2022_JP.new_encoder(),
            originals: VecDeque::with_capacity(64 * 1024),
            decoded: vec![0; 32 * 1024].into_boxed_slice(),
            encoded: vec![0; 64 * 1024].into_boxed_slice(),
            characters,
            controls,
        }
    }

    fn feed(&mut self, input: &[u8], final_input: bool) -> bool {
        if self.originals.len() > 32 * 1024 {
            return false;
        }
        self.originals.extend(input);
        let mut consumed = 0;
        loop {
            let (result, read, written) = self.decoder.decode_to_utf8_without_replacement(
                &input[consumed..],
                &mut self.decoded,
                final_input,
            );
            consumed += read;
            if matches!(result, DecoderResult::Malformed(_, _)) {
                return false;
            }
            let text = std::str::from_utf8(&self.decoded[..written]).expect("decoder emits UTF-8");
            for ch in text.chars() {
                if ch == '\0' {
                    return false;
                }
                self.characters += 1;
                self.controls +=
                    u64::from(ch.is_control() && !matches!(ch, '\n' | '\r' | '\t' | '\u{000c}'));
            }

            let last = final_input && result == DecoderResult::InputEmpty;
            let mut encoded_at = 0;
            loop {
                let (result, read, written) = self.encoder.encode_from_utf8_without_replacement(
                    &text[encoded_at..],
                    &mut self.encoded,
                    last,
                );
                encoded_at += read;
                if compare_encoded(&mut self.originals, &self.encoded[..written]).is_err() {
                    return false;
                }
                match result {
                    EncoderResult::InputEmpty => break,
                    EncoderResult::OutputFull => {}
                    EncoderResult::Unmappable(_) => return false,
                }
            }

            if result == DecoderResult::InputEmpty {
                break;
            }
        }

        if final_input {
            self.originals.is_empty()
                && (self.controls == 0
                    || self.controls.saturating_mul(20) <= self.characters.max(1))
        } else {
            true
        }
    }
}

fn record_iso2022_jp_ascii_prefix(bytes: &[u8], characters: &mut u64, controls: &mut u64) -> bool {
    for &byte in bytes {
        if byte >= 0x80 || byte == 0 {
            return false;
        }
        *characters += 1;
        *controls += u64::from(
            char::from(byte).is_control() && !matches!(byte, b'\n' | b'\r' | b'\t' | 0x0c),
        );
    }
    true
}

async fn validate_detected_stream(
    file: &mut tokio::fs::File,
    encoding: &'static Encoding,
    bom_len: usize,
    max_bytes: u64,
    cancel: Option<&CancellationToken>,
) -> Result<(), TextFileError> {
    file.seek(std::io::SeekFrom::Start(bom_len as u64))
        .await
        .map_err(TextFileError::Io)?;
    decode_validated_reader(file, encoding, bom_len as u64, max_bytes, cancel, |_| {}).await
}

/// Shared validation for a file read or a borrowed candidate buffer. A sink
/// consumes each decoded block before scratch is reused; it never owns input.
async fn decode_validated_reader(
    reader: &mut (impl AsyncRead + Unpin),
    encoding: &'static Encoding,
    initial_bytes: u64,
    max_bytes: u64,
    cancel: Option<&CancellationToken>,
    mut decoded_sink: impl FnMut(&str),
) -> Result<(), TextFileError> {
    let mut decoder = encoding.new_decoder_without_bom_handling();
    let mut encoder = encoding.new_encoder();
    let mut input = vec![0; 32 * 1024].into_boxed_slice();
    let mut decoded = vec![0; 32 * 1024].into_boxed_slice();
    let mut encoded = vec![0; 64 * 1024].into_boxed_slice();
    let mut originals = VecDeque::<u8>::with_capacity(64 * 1024);
    let mut total = initial_bytes;
    let mut characters = 0u64;
    let mut controls = 0u64;
    let mut has_nul = false;
    let roundtrip_error = || {
        TextFileError::Decode(format!(
            "detected {} content did not round-trip cleanly",
            encoding.name()
        ))
    };
    loop {
        check_probe_cancel(cancel)?;
        let wanted = input.len().min(
            max_bytes
                .saturating_sub(total)
                .saturating_add(1)
                .min(usize::MAX as u64) as usize,
        );
        let count = reader
            .read(&mut input[..wanted])
            .await
            .map_err(TextFileError::Io)?;
        total = total.saturating_add(count as u64);
        if total > max_bytes {
            return Err(TextFileError::TooLarge(max_bytes));
        }
        // Decoders can retain only a few source bytes. A whole scratch block
        // with no canonical output is redundant stateful input, not a reason
        // to grow an unbounded comparison queue.
        if originals.len() > input.len() {
            return Err(roundtrip_error());
        }
        originals.extend(&input[..count]);
        let mut consumed = 0;
        loop {
            let (result, read, written) = decoder.decode_to_utf8_without_replacement(
                &input[consumed..count],
                &mut decoded,
                count == 0,
            );
            consumed += read;
            if matches!(result, DecoderResult::Malformed(_, _)) {
                return Err(TextFileError::Decode(format!(
                    "target file is not valid {} text",
                    encoding.name()
                )));
            }
            let text = std::str::from_utf8(&decoded[..written]).expect("decoder produces UTF-8");
            for ch in text.chars() {
                has_nul |= ch == '\0';
                characters += 1;
                controls +=
                    u64::from(ch.is_control() && !matches!(ch, '\n' | '\r' | '\t' | '\u{000c}'));
            }
            let last = count == 0 && result == DecoderResult::InputEmpty;
            if encoding == UTF_16LE || encoding == UTF_16BE {
                let mut length = 0;
                for unit in text.encode_utf16() {
                    let bytes = if encoding == UTF_16LE {
                        unit.to_le_bytes()
                    } else {
                        unit.to_be_bytes()
                    };
                    encoded[length..length + 2].copy_from_slice(&bytes);
                    length += 2;
                }
                compare_encoded(&mut originals, &encoded[..length])
                    .map_err(|_| roundtrip_error())?;
            } else {
                let mut at = 0;
                loop {
                    let (result, read, written) = encoder.encode_from_utf8_without_replacement(
                        &text[at..],
                        &mut encoded,
                        last,
                    );
                    at += read;
                    compare_encoded(&mut originals, &encoded[..written])
                        .map_err(|_| roundtrip_error())?;
                    match result {
                        EncoderResult::InputEmpty => break,
                        EncoderResult::OutputFull => {}
                        EncoderResult::Unmappable(_) => return Err(roundtrip_error()),
                    }
                }
            }
            decoded_sink(text);
            if result == DecoderResult::InputEmpty {
                break;
            }
        }
        if count == 0 {
            break;
        }
    }
    if !originals.is_empty() {
        return Err(roundtrip_error());
    }
    if has_nul || (controls > 0 && controls.saturating_mul(20) > characters.max(1)) {
        return Err(TextFileError::Binary(format!(
            "detected {} content does not look like text",
            encoding.name()
        )));
    }
    Ok(())
}

fn compare_encoded(originals: &mut VecDeque<u8>, encoded: &[u8]) -> Result<(), ()> {
    if encoded.len() > originals.len() {
        return Err(());
    }
    let (first, second) = originals.as_slices();
    let split = encoded.len().min(first.len());
    if encoded[..split] != first[..split] || encoded[split..] != second[..encoded.len() - split] {
        return Err(());
    }
    originals.drain(..encoded.len());
    Ok(())
}

fn detect_encoding(bytes: &[u8]) -> (&'static Encoding, usize) {
    if let Some((encoding, bom_len)) = Encoding::for_bom(bytes) {
        return (encoding, bom_len);
    }
    if let Some(encoding) = bomless_utf16_encoding(bytes, bytes.len() as u64) {
        return (encoding, 0);
    }

    let mut detector = EncodingDetector::new(Iso2022JpDetection::Allow);
    detector.feed(bytes, true);
    let guess = detector.guess(None, Utf8Detection::Allow);
    if guess == GBK {
        (GB18030, 0)
    } else {
        (guess, 0)
    }
}

fn text_has_exact_encoding_roundtrip(
    encoding: &'static Encoding,
    text: &str,
    original: &[u8],
) -> bool {
    let descriptor = TextEncoding::Detected {
        encoding,
        bom: Vec::new(),
    };
    let mut encoder = descriptor.encoder();
    let mut remaining = text;
    let mut compared = 0_usize;
    loop {
        let Ok((read, bytes)) = encoder.next(remaining, true) else {
            return false;
        };
        let Some(end) = compared.checked_add(bytes.len()) else {
            return false;
        };
        if original.get(compared..end) != Some(bytes) {
            return false;
        }
        compared = end;
        remaining = &remaining[read..];
        if remaining.is_empty() && bytes.is_empty() {
            break;
        }
    }
    remaining.is_empty() && compared == original.len()
}

fn has_iso2022_jp_jis_escape(bytes: &[u8]) -> bool {
    bytes.windows(3).any(|sequence| {
        sequence[0] == 0x1b && sequence[1] == b'$' && matches!(sequence[2], b'@' | b'B')
    })
}

pub(crate) fn may_be_iso2022_jp(bytes: &[u8]) -> bool {
    bytes.contains(&0x1b)
}

#[derive(Default)]
struct Iso2022JpProbe {
    tail: Vec<u8>,
    has_jis_escape: bool,
}

impl Iso2022JpProbe {
    fn feed(&mut self, bytes: &[u8]) {
        if self.has_jis_escape {
            return;
        }
        let mut combined = std::mem::take(&mut self.tail);
        combined.extend_from_slice(bytes);
        self.has_jis_escape = has_iso2022_jp_jis_escape(&combined);
        let keep = combined.len().min(2);
        self.tail
            .extend_from_slice(&combined[combined.len() - keep..]);
    }
}

fn bomless_utf16_encoding(bytes: &[u8], total: u64) -> Option<&'static Encoding> {
    if total < 4 || total % 2 != 0 || bytes.len() < 4 {
        return None;
    }
    let prefix = &bytes[..bytes.len().min(1024)];
    let pairs = prefix.len() / 2;
    if pairs == 0 {
        return None;
    }
    let even_nuls = prefix.iter().step_by(2).filter(|&&byte| byte == 0).count();
    let odd_nuls = prefix
        .iter()
        .skip(1)
        .step_by(2)
        .filter(|&&byte| byte == 0)
        .count();
    if odd_nuls * 4 >= pairs * 3 && even_nuls == 0 {
        Some(UTF_16LE)
    } else if even_nuls * 4 >= pairs * 3 && odd_nuls == 0 {
        Some(UTF_16BE)
    } else {
        None
    }
}

fn decode_without_replacement<'a>(
    encoding: &'static Encoding,
    bytes: &'a [u8],
) -> Result<Cow<'a, str>, TextFileError> {
    encoding
        .decode_without_bom_handling_and_without_replacement(bytes)
        .ok_or_else(|| {
            TextFileError::Decode(format!("target file is not valid {} text", encoding.name()))
        })
}

fn looks_like_text(text: &str) -> bool {
    if text.contains('\0') {
        return false;
    }

    let suspicious_controls = text
        .chars()
        .filter(|ch| ch.is_control() && !matches!(ch, '\n' | '\r' | '\t' | '\u{000C}'))
        .count();
    let char_count = text.chars().count();

    suspicious_controls == 0 || suspicious_controls * 20 <= char_count.max(1)
}

#[cfg(test)]
fn encode_text_for_encoding(
    encoding: &'static Encoding,
    text: &str,
) -> Result<Vec<u8>, TextFileError> {
    // encoding_rs handles the WHATWG legacy text encodings we care about
    // directly. UTF-16 is the exception: its Rust encode API intentionally
    // emits UTF-8 bytes, so preserve UTF-16LE/BE manually here.
    if encoding == UTF_16LE {
        return Ok(text
            .encode_utf16()
            .flat_map(|unit| unit.to_le_bytes())
            .collect());
    }

    if encoding == UTF_16BE {
        return Ok(text
            .encode_utf16()
            .flat_map(|unit| unit.to_be_bytes())
            .collect());
    }

    let (encoded, _, had_errors) = encoding.encode(text);
    if had_errors {
        return Err(TextFileError::Encode(format!(
            "updated text cannot be represented in detected {} encoding",
            encoding.name()
        )));
    }
    Ok(encoded.into_owned())
}

#[cfg(test)]
mod tests {
    use encoding_rs::{BIG5, EUC_KR, GB18030, GBK, ISO_2022_JP, SHIFT_JIS, UTF_16BE, UTF_16LE};
    use tokio::io::AsyncReadExt;

    use super::{
        TextEncoding, TextFile, TextFileError, TextWriter, encode_text_for_encoding,
        probe_file_encoding,
    };

    #[test]
    fn roundtrip_comparison_handles_a_wrapped_queue_and_keeps_a_failed_prefix() {
        let mut bytes = std::collections::VecDeque::with_capacity(8);
        bytes.extend(b"abcdefgh");
        assert_eq!(super::compare_encoded(&mut bytes, b"abcde"), Ok(()));
        bytes.extend(b"ijklm");
        assert_eq!(super::compare_encoded(&mut bytes, b"fgX"), Err(()));
        assert_eq!(super::compare_encoded(&mut bytes, b"fghijk"), Ok(()));
        assert_eq!(super::compare_encoded(&mut bytes, b"lmnop"), Err(()));
        assert_eq!(super::compare_encoded(&mut bytes, b"lm"), Ok(()));
        assert!(bytes.is_empty());
    }

    #[tokio::test]
    async fn patch_source_loader_matches_owned_decode_across_encodings_and_boundaries() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("patch-source");
        let mut cases = vec![
            Vec::new(),
            b"plain\ntext\r\n".to_vec(),
            b"\xef\xbb\xbfUTF-8 BOM\n".to_vec(),
            b"UTF-8 with NUL\0 retains its existing identity semantics\n".to_vec(),
            b"ASCII invalid ISO candidate\x1b$B\n".to_vec(),
            b"\x1b$B\0\x1b(B".to_vec(),
            format!("{}🙂\n", "x".repeat(32 * 1024 - 1)).into_bytes(),
        ];
        for (encoding, text) in [
            (SHIFT_JIS, "価格を更新します。\n"),
            (GBK, "简体中文文件。\n"),
            (BIG5, "繁體中文檔案。\n"),
            (EUC_KR, "한국어 파일입니다.\n"),
            (ISO_2022_JP, "日本語の文章です。\n"),
            (UTF_16LE, "UTF-16 little endian\n"),
            (UTF_16BE, "UTF-16 big endian\n"),
        ] {
            let text = text.repeat(4000);
            let mut bytes = if encoding == UTF_16LE {
                vec![0xff, 0xfe]
            } else if encoding == UTF_16BE {
                vec![0xfe, 0xff]
            } else {
                Vec::new()
            };
            bytes.extend(encode_text_for_encoding(encoding, &text).unwrap());
            cases.push(bytes);
        }
        for bytes in cases {
            tokio::fs::write(&path, &bytes).await.unwrap();
            let expected = TextFile::from_bytes(bytes.clone(), true).unwrap();
            for block_size in [17, 32 * 1024] {
                let mut file = tokio::fs::File::open(&path).await.unwrap();
                file.set_max_buf_size(block_size);
                let actual = TextFile::read_file(&mut file, true, bytes.len() as u64)
                    .await
                    .unwrap();
                assert_eq!(actual.text, expected.text);
                assert_eq!(actual.encode(&actual.text).unwrap(), bytes);
            }
        }
    }

    #[tokio::test]
    async fn patch_source_loader_rejects_invalid_input_and_both_read_limits() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("source");
        for (bytes, autodetect) in [
            (vec![0xff], false),
            (vec![0xff, 0xfe, 0x61], true),
            (vec![0xff, 0, 0xfe, 1, 0xfd, 2], true),
        ] {
            tokio::fs::write(&path, &bytes).await.unwrap();
            let mut file = tokio::fs::File::open(&path).await.unwrap();
            assert!(
                TextFile::read_file(&mut file, autodetect, 1024)
                    .await
                    .is_err()
            );
        }
        tokio::fs::write(&path, b"too large").await.unwrap();
        let mut file = tokio::fs::File::open(&path).await.unwrap();
        assert!(matches!(
            TextFile::read_file(&mut file, true, 4).await,
            Err(TextFileError::TooLarge(4))
        ));

        // Actual byte counts remain authoritative even without a useful size
        // hint, as required for a source that grows between metadata and read.
        let mut bytes = b"too large".as_slice();
        assert!(matches!(
            super::decode_validated_reader(
                &mut bytes,
                encoding_rs::WINDOWS_1252,
                0,
                4,
                None,
                |_| {},
            )
            .await,
            Err(TextFileError::TooLarge(4))
        ));
    }

    #[tokio::test]
    async fn file_probe_keeps_utf8_priority_and_rewinds_without_retaining_text() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("source");
        for text in [
            format!("{}🙂\n", "x".repeat(32 * 1024 - 1)),
            "\u{feff}text\n".into(),
        ] {
            tokio::fs::write(&path, text.as_bytes()).await.unwrap();
            let mut file = tokio::fs::File::open(&path).await.unwrap();
            let encoding = probe_file_encoding(&mut file, true, u64::MAX, None)
                .await
                .unwrap();
            assert!(matches!(encoding, TextEncoding::Utf8));
            let mut prefix = [0; 3];
            file.read_exact(&mut prefix).await.unwrap();
            assert_eq!(prefix, text.as_bytes()[..3]);
        }
    }

    #[tokio::test]
    async fn file_probe_validates_split_legacy_sequences_and_preserves_encoding() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("source");
        for (encoding, text) in [
            (SHIFT_JIS, "価格を更新します。\n".repeat(6000)),
            (GBK, "简体中文文件。\n".repeat(6000)),
            (BIG5, "繁體中文檔案。\n".repeat(6000)),
            (EUC_KR, "한국어 파일입니다.\n".repeat(6000)),
        ] {
            let bytes = encode_text_for_encoding(encoding, &text).unwrap();
            assert!(bytes.len() > 32 * 1024);
            tokio::fs::write(&path, &bytes).await.unwrap();
            let mut file = tokio::fs::File::open(&path).await.unwrap();
            // This also forces code points across physical reads, independent
            // of whether the filesystem would normally return a full block.
            file.set_max_buf_size(7);
            let detected = probe_file_encoding(&mut file, true, bytes.len() as u64, None)
                .await
                .unwrap();
            let expected = TextFile::from_bytes(bytes, true).unwrap();
            assert_eq!(
                detected.encode_content(&text).unwrap(),
                expected.encode(&text).unwrap()
            );
        }
    }

    #[tokio::test]
    async fn strict_probe_rejects_binary_truncated_limit_and_disabled_detection() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("source");
        for (bytes, autodetect, limit) in [
            (vec![0xff, 0, 0xfe, 1, 0xfd, 2], true, 128),
            (vec![0xff, 0xfe, b'x'], true, 128),
            (
                encode_text_for_encoding(SHIFT_JIS, "価格\n").unwrap(),
                false,
                128,
            ),
            (b"ordinary utf8".to_vec(), true, 4),
        ] {
            tokio::fs::write(&path, bytes).await.unwrap();
            let mut file = tokio::fs::File::open(&path).await.unwrap();
            assert!(
                probe_file_encoding(&mut file, autodetect, limit, None)
                    .await
                    .is_err()
            );
        }
        let cancel = tokio_util::sync::CancellationToken::new();
        cancel.cancel();
        let mut file = tokio::fs::File::open(&path).await.unwrap();
        assert!(
            matches!(probe_file_encoding(&mut file, true, 128, Some(&cancel)).await,
            Err(TextFileError::Io(error)) if error.kind() == std::io::ErrorKind::Interrupted)
        );
    }

    #[tokio::test]
    async fn roundtrip_validation_keeps_stateful_decoder_and_encoder_across_blocks() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("stateful");
        let text = "日本語の文章です。".repeat(20000);
        let bytes = encode_text_for_encoding(ISO_2022_JP, &text).unwrap();
        tokio::fs::write(&path, &bytes).await.unwrap();
        let mut file = tokio::fs::File::open(&path).await.unwrap();
        super::validate_detected_stream(&mut file, ISO_2022_JP, 0, bytes.len() as u64, None)
            .await
            .unwrap();
        let mut redundant = b"\x1b(B".to_vec();
        redundant.extend(bytes);
        tokio::fs::write(&path, redundant).await.unwrap();
        let mut file = tokio::fs::File::open(&path).await.unwrap();
        assert!(
            super::validate_detected_stream(&mut file, ISO_2022_JP, 0, u64::MAX, None)
                .await
                .is_err()
        );
    }

    #[test]
    fn autodetect_decodes_utf16le_with_bom_and_preserves_encoding() {
        let mut bytes = vec![0xFF, 0xFE];
        bytes.extend([b'h', 0, b'i', 0, b'\n', 0]);

        let file = TextFile::from_bytes(bytes.clone(), true).unwrap();

        assert_eq!(file.text, "hi\n");
        assert_eq!(file.encode("bye\n").unwrap(), {
            let mut expected = vec![0xFF, 0xFE];
            expected.extend([b'b', 0, b'y', 0, b'e', 0, b'\n', 0]);
            expected
        });
        assert_ne!(file.encode("bye\n").unwrap(), "bye\n".as_bytes());
    }

    #[test]
    fn iso2022_jp_escape_precedes_the_valid_utf8_identity_path() {
        let original = encoding_rs::ISO_2022_JP
            .encode("日本語です。\n")
            .0
            .into_owned();
        assert!(original.windows(3).any(|part| part == b"\x1b$B"));
        assert!(std::str::from_utf8(&original).is_ok());
        let file = TextFile::from_bytes(original.clone(), true).unwrap();
        assert_eq!(file.text, "日本語です。\n");
        assert!(matches!(
            &file.encoding,
            TextEncoding::Detected { encoding, bom } if *encoding == ISO_2022_JP && bom.is_empty()
        ));
        assert_eq!(file.encode("日本語です。\n").unwrap(), original);
        assert!(matches!(
            TextFile::from_bytes(original, false),
            Ok(TextFile {
                encoding: TextEncoding::Utf8,
                ..
            })
        ));

        let escape_only = b"ordinary UTF-8 with the ASCII escape \x1b(B marker";
        let utf8 = TextFile::from_bytes(escape_only.to_vec(), true).unwrap();
        assert!(matches!(utf8.encoding, TextEncoding::Utf8));
    }

    #[tokio::test]
    async fn streaming_probe_detects_iso2022_jp_across_chunk_boundaries() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("iso2022");
        let mut original = b"x".repeat(32 * 1024 - 1);
        original.extend(encoding_rs::ISO_2022_JP.encode("日本語。\n").0.iter());
        tokio::fs::write(&path, &original).await.unwrap();
        let mut file = tokio::fs::File::open(&path).await.unwrap();
        file.set_max_buf_size(7);
        let encoding = probe_file_encoding(&mut file, true, u64::MAX, None)
            .await
            .unwrap();
        assert!(
            matches!(encoding, TextEncoding::Detected { encoding, .. } if encoding == ISO_2022_JP)
        );
        let mut output = Vec::new();
        let mut writer = TextWriter::new(&mut output, &encoding, None).await.unwrap();
        writer.write(&"x".repeat(32 * 1024 - 1)).await.unwrap();
        writer.write("日本語。\n").await.unwrap();
        writer.finish().await.unwrap();
        assert_eq!(output, original);
    }

    #[test]
    fn gbk_and_gb18030_content_write_back_with_the_gb18030_codec() {
        let original = encoding_rs::GB18030
            .encode("简体中文🙂尾部\n")
            .0
            .into_owned();
        let file = TextFile::from_bytes(original.clone(), true).unwrap();
        assert_eq!(file.text, "简体中文🙂尾部\n");
        assert!(
            matches!(&file.encoding, TextEncoding::Detected { encoding, .. } if *encoding == GB18030)
        );
        let written = file.encode("简体中文🙂尾部€\n").unwrap();
        assert_eq!(
            encoding_rs::GB18030
                .decode_without_bom_handling_and_without_replacement(&written)
                .unwrap(),
            "简体中文🙂尾部€\n"
        );
        let gbk_bytes = encode_text_for_encoding(GBK, "简体中文尾部\n").unwrap();
        let gbk = TextFile::from_bytes(gbk_bytes, true).unwrap();
        assert!(
            matches!(&gbk.encoding, TextEncoding::Detected { encoding, .. } if *encoding == GB18030)
        );
        let updated = "简体中文尾部🙂\n";
        let written = gbk.encode(updated).unwrap();
        assert_eq!(
            encoding_rs::GB18030
                .decode_without_bom_handling_and_without_replacement(&written)
                .unwrap(),
            updated
        );
        assert_eq!(written, encode_text_for_encoding(GB18030, updated).unwrap());
    }

    #[tokio::test]
    async fn streaming_probe_widens_gbk_to_gb18030_for_writeback() {
        let root = tempfile::tempdir().unwrap();
        let path = root.path().join("gbk");
        let original_text = "简体中文尾部\n".repeat(4000);
        let original = encode_text_for_encoding(GBK, &original_text).unwrap();
        tokio::fs::write(&path, &original).await.unwrap();
        let mut file = tokio::fs::File::open(&path).await.unwrap();
        file.set_max_buf_size(1);
        let detected = probe_file_encoding(&mut file, true, original.len() as u64, None)
            .await
            .unwrap();
        assert!(
            matches!(&detected, TextEncoding::Detected { encoding, .. } if *encoding == GB18030)
        );
        let mut output = Vec::new();
        let mut writer = TextWriter::new(&mut output, &detected, None).await.unwrap();
        for _ in 0..4000 {
            writer.write("简体中文尾部\n").await.unwrap();
        }
        writer.write("🙂").await.unwrap();
        writer.finish().await.unwrap();
        let updated_text = format!("{original_text}🙂");
        assert_eq!(
            output,
            encode_text_for_encoding(GB18030, &updated_text).unwrap()
        );
    }

    #[test]
    fn bomless_utf16_uses_the_existing_high_nul_ratio_heuristic() {
        let original = "header: plain text\nbody: élan japonais 日本語\n";
        for encoding in [UTF_16LE, UTF_16BE] {
            let bytes = encode_text_for_encoding(encoding, original).unwrap();
            assert!(std::str::from_utf8(&bytes).is_err());
            let detected = TextFile::from_bytes(bytes.clone(), true).unwrap();
            assert_eq!(detected.text, original);
            assert!(
                matches!(&detected.encoding, TextEncoding::Detected { encoding: got, bom } if *got == encoding && bom.is_empty())
            );
            assert_eq!(detected.encode(original).unwrap(), bytes);
            assert!(TextFile::from_bytes(bytes, false).is_err());
        }

        // A BOM-less ASCII-only UTF-16 file is also valid UTF-8 containing
        // NULs, so the established UTF-8 priority remains unchanged.
        let ambiguous = encode_text_for_encoding(UTF_16LE, "plain ASCII\n").unwrap();
        let detected = TextFile::from_bytes(ambiguous, true).unwrap();
        assert!(matches!(detected.encoding, TextEncoding::Utf8));
    }

    #[test]
    fn autodetect_rejects_invalid_utf8_when_disabled() {
        let err = TextFile::from_bytes(vec![0xFF, 0xFE, 0xFD], false).unwrap_err();
        assert!(err.to_string().contains("invalid utf-8"));
    }

    #[test]
    fn autodetect_rejects_likely_binary_content() {
        let err = TextFile::from_bytes(vec![0xFF, 0x00, 0xFE, 0x01, 0xFD, 0x02], true).unwrap_err();
        assert!(err.to_string().contains("does not look like text"));
    }

    #[test]
    fn autodetect_round_trips_common_east_asian_encodings() {
        let cases = [
            (
                SHIFT_JIS,
                "価格を更新します。\n次の行です。\n",
                "価格を反映します。\n次の行です。\n",
            ),
            (
                GBK,
                "简体中文文件。\n第二行内容。\n",
                "简体中文配置。\n第二行内容。\n",
            ),
            (
                BIG5,
                "繁體中文檔案。\n第二行內容。\n",
                "繁體中文設定。\n第二行內容。\n",
            ),
            (
                EUC_KR,
                "한국어 파일입니다.\n둘째 줄입니다.\n",
                "한국어 설정입니다.\n둘째 줄입니다.\n",
            ),
        ];

        for (encoding, original_text, updated_text) in cases {
            let original_bytes = encode_text_for_encoding(encoding, original_text).unwrap();
            let file = TextFile::from_bytes(original_bytes, true).unwrap();

            assert_eq!(
                file.text,
                original_text,
                "failed to decode {}",
                encoding.name()
            );
            assert_eq!(
                file.encode(updated_text).unwrap(),
                encode_text_for_encoding(encoding, updated_text).unwrap(),
                "failed to preserve {}",
                encoding.name()
            );
        }
    }
    #[tokio::test]
    async fn result_writer_keeps_state_across_spans_and_flushes_once() {
        for encoding in [ISO_2022_JP, SHIFT_JIS, UTF_16LE, UTF_16BE] {
            let descriptor = TextEncoding::Detected {
                encoding,
                bom: vec![],
            };
            let text = "価格日本語ascii価格".repeat(5000);
            let mut bytes = Vec::new();
            let mut writer = super::TextWriter::new(&mut bytes, &descriptor, None)
                .await
                .unwrap();
            writer
                .write_pieces(text.split_inclusive('語'))
                .await
                .unwrap();
            writer.finish().await.unwrap();
            assert_eq!(
                bytes,
                encode_text_for_encoding(encoding, &text).unwrap(),
                "{}",
                encoding.name()
            );
        }
    }

    #[tokio::test]
    async fn result_writer_counts_bom_and_final_shift_bytes_under_the_existing_limit() {
        let descriptor = TextEncoding::Detected {
            encoding: UTF_16LE,
            bom: vec![0xff, 0xfe],
        };
        let mut bytes = Vec::new();
        let mut writer = super::TextWriter::new(&mut bytes, &descriptor, Some(4))
            .await
            .unwrap();
        writer.write("a").await.unwrap();
        assert!(matches!(
            writer.write("b").await,
            Err(TextFileError::TooLarge(4))
        ));
        writer.flush().await.unwrap();
        drop(writer);
        assert_eq!(bytes, [0xff, 0xfe, b'a', 0]);

        let descriptor = TextEncoding::Detected {
            encoding: ISO_2022_JP,
            bom: vec![],
        };
        let expected = encode_text_for_encoding(ISO_2022_JP, "価格").unwrap();
        let mut bytes = Vec::new();
        let mut writer =
            super::TextWriter::new(&mut bytes, &descriptor, Some(expected.len() as u64 - 1))
                .await
                .unwrap();
        writer.write("価格").await.unwrap();
        assert!(matches!(
            writer.finish().await,
            Err(TextFileError::TooLarge(_))
        ));
        assert!(bytes.len() < expected.len());
    }

    #[test]
    fn new_text_preflight_is_strict_without_materializing_the_encoded_result() {
        let descriptor = TextEncoding::Detected {
            encoding: SHIFT_JIS,
            bom: vec![],
        };
        descriptor.validate_new_texts(["価格", "日本語"]).unwrap();
        assert!(matches!(
            descriptor.validate_new_text("🙂"),
            Err(TextFileError::Encode(_))
        ));
    }
}
