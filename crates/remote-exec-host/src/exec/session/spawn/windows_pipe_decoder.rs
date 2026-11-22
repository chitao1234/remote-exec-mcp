use std::sync::atomic::{AtomicBool, Ordering};
use windows_sys::Win32::Foundation::ERROR_INVALID_FLAGS;
use windows_sys::Win32::Globalization::{
    CPINFO, GetACP, GetCPInfo, GetOEMCP, MB_ERR_INVALID_CHARS, MultiByteToWideChar,
};
use windows_sys::Win32::System::Console::GetConsoleOutputCP;

use super::{CaptureDecoder, decode_utf8_lossy_stream_chunk};

pub(super) struct WindowsPipeDecoder {
    primary_code_page: u32,
    fallback_code_page: u32,
    pending: Vec<u8>,
}

impl CaptureDecoder for WindowsPipeDecoder {
    fn push(&mut self, bytes: &[u8]) -> Option<String> {
        WindowsPipeDecoder::push(self, bytes)
    }
    fn finish(&mut self) -> Option<String> {
        WindowsPipeDecoder::finish(self)
    }
}

impl WindowsPipeDecoder {
    pub(super) fn new() -> Self {
        unsafe { Self::with_code_pages(windows_pipe_primary_code_page(), GetACP()) }
    }

    fn with_code_pages(primary_code_page: u32, fallback_code_page: u32) -> Self {
        Self {
            primary_code_page,
            fallback_code_page,
            pending: Vec::new(),
        }
    }

    fn push(&mut self, bytes: &[u8]) -> Option<String> {
        self.decode_chunk(bytes, false)
    }

    fn finish(&mut self) -> Option<String> {
        self.decode_chunk(&[], true)
    }

    fn decode_chunk(&mut self, bytes: &[u8], flush: bool) -> Option<String> {
        self.pending.extend_from_slice(bytes);
        if self.pending.is_empty() {
            return None;
        }

        let mut raw = std::mem::take(&mut self.pending);
        if !flush {
            carry_incomplete_windows_code_page_suffix(
                self.primary_code_page,
                &mut raw,
                &mut self.pending,
            );
            if raw.is_empty() {
                return None;
            }
        }

        let output = match utf8_from_windows_code_page(self.primary_code_page, &raw) {
            Ok(output) => output,
            Err(primary_err) => {
                log_windows_console_ansi_fallback_once(&primary_err);
                match utf8_from_windows_code_page(self.fallback_code_page, &raw) {
                    Ok(output) => output,
                    Err(fallback_err) => {
                        log_windows_console_utf8_fallback_once(&fallback_err);
                        raw.extend_from_slice(&self.pending);
                        self.pending.clear();
                        return decode_utf8_lossy_stream_chunk(&mut self.pending, &raw, flush);
                    }
                }
            }
        };
        Some(output)
    }
}

fn windows_pipe_primary_code_page() -> u32 {
    let console_output_code_page = unsafe { GetConsoleOutputCP() };
    if console_output_code_page != 0 {
        console_output_code_page
    } else {
        unsafe { GetOEMCP() }
    }
}

fn carry_incomplete_windows_code_page_suffix(
    code_page: u32,
    raw: &mut Vec<u8>,
    carry: &mut Vec<u8>,
) {
    let Some(max_char_size) = windows_code_page_max_char_size(code_page) else {
        return;
    };

    if windows_code_page_decodes(code_page, raw) {
        return;
    }

    let max_suffix = raw.len().min(max_char_size - 1);
    for suffix_size in 1..=max_suffix {
        let prefix_size = raw.len() - suffix_size;
        if prefix_size == 0 || windows_code_page_decodes(code_page, &raw[..prefix_size]) {
            carry.extend_from_slice(&raw[prefix_size..]);
            raw.truncate(prefix_size);
            return;
        }
    }
}

fn windows_code_page_max_char_size(code_page: u32) -> Option<usize> {
    let mut info = CPINFO {
        MaxCharSize: 0,
        DefaultChar: [0; 2],
        LeadByte: [0; 12],
    };
    if unsafe { GetCPInfo(code_page, &mut info) } == 0 {
        return None;
    }
    let max_char_size = info.MaxCharSize as usize;
    (max_char_size > 1).then_some(max_char_size)
}

fn windows_code_page_decodes(code_page: u32, raw: &[u8]) -> bool {
    if raw.is_empty() {
        return true;
    }

    match wide_len_from_windows_code_page(code_page, MB_ERR_INVALID_CHARS, raw) {
        Ok(_) => true,
        Err(err) if err.raw_os_error() == Some(ERROR_INVALID_FLAGS as i32) => {
            wide_len_from_windows_code_page(code_page, 0, raw).is_ok()
        }
        Err(_) => false,
    }
}

static LOGGED_WINDOWS_CONSOLE_ANSI_FALLBACK: AtomicBool = AtomicBool::new(false);
static LOGGED_WINDOWS_CONSOLE_UTF8_FALLBACK: AtomicBool = AtomicBool::new(false);

fn log_windows_console_ansi_fallback_once(err: &std::io::Error) {
    if LOGGED_WINDOWS_CONSOLE_ANSI_FALLBACK
        .compare_exchange(false, true, Ordering::Relaxed, Ordering::Relaxed)
        .is_ok()
    {
        tracing::warn!(
            error = %err,
            "Windows pipe output OEM decode failed; falling back to ANSI code page"
        );
    }
}

fn log_windows_console_utf8_fallback_once(err: &std::io::Error) {
    if LOGGED_WINDOWS_CONSOLE_UTF8_FALLBACK
        .compare_exchange(false, true, Ordering::Relaxed, Ordering::Relaxed)
        .is_ok()
    {
        tracing::warn!(
            error = %err,
            "Windows pipe output ANSI decode failed; falling back to UTF-8 replacement decoding"
        );
    }
}

fn utf8_from_windows_code_page(code_page: u32, raw: &[u8]) -> std::io::Result<String> {
    if raw.is_empty() {
        return Ok(String::new());
    }

    match wide_from_windows_code_page(code_page, MB_ERR_INVALID_CHARS, raw) {
        Ok(wide) => Ok(String::from_utf16_lossy(&wide)),
        Err(err) if err.raw_os_error() == Some(ERROR_INVALID_FLAGS as i32) => {
            let wide = wide_from_windows_code_page(code_page, 0, raw)?;
            Ok(String::from_utf16_lossy(&wide))
        }
        Err(err) => Err(err),
    }
}

fn wide_from_windows_code_page(
    code_page: u32,
    flags: u32,
    raw: &[u8],
) -> std::io::Result<Vec<u16>> {
    let wide_len = wide_len_from_windows_code_page(code_page, flags, raw)?;
    let mut wide = vec![0u16; wide_len as usize];
    let written = unsafe {
        MultiByteToWideChar(
            code_page,
            flags,
            raw.as_ptr(),
            raw.len() as i32,
            wide.as_mut_ptr(),
            wide_len,
        )
    };
    if written <= 0 {
        return Err(std::io::Error::last_os_error());
    }
    wide.truncate(written as usize);
    Ok(wide)
}

fn wide_len_from_windows_code_page(code_page: u32, flags: u32, raw: &[u8]) -> std::io::Result<i32> {
    let raw_len = i32::try_from(raw.len()).map_err(|_| {
        std::io::Error::new(
            std::io::ErrorKind::InvalidInput,
            "Windows pipe output chunk is too large to decode",
        )
    })?;

    let wide_len = unsafe {
        MultiByteToWideChar(
            code_page,
            flags,
            raw.as_ptr(),
            raw_len,
            std::ptr::null_mut(),
            0,
        )
    };
    if wide_len <= 0 {
        return Err(std::io::Error::last_os_error());
    }
    Ok(wide_len)
}

#[cfg(test)]
mod tests {
    use super::*;
    use windows_sys::Win32::Globalization::{CP_UTF8, WideCharToMultiByte};

    fn code_page_available(code_page: u32) -> bool {
        utf8_from_windows_code_page(code_page, b"x").is_ok()
    }

    fn bytes_from_windows_code_page(code_page: u32, wide: &[u16]) -> Option<Vec<u8>> {
        if wide.is_empty() {
            return Some(Vec::new());
        }

        let wide_len = i32::try_from(wide.len()).ok()?;
        let raw_len = unsafe {
            WideCharToMultiByte(
                code_page,
                0,
                wide.as_ptr(),
                wide_len,
                std::ptr::null_mut(),
                0,
                std::ptr::null(),
                std::ptr::null_mut(),
            )
        };
        if raw_len <= 0 {
            return None;
        }

        let mut raw = vec![0u8; raw_len as usize];
        let written = unsafe {
            WideCharToMultiByte(
                code_page,
                0,
                wide.as_ptr(),
                wide_len,
                raw.as_mut_ptr(),
                raw_len,
                std::ptr::null(),
                std::ptr::null_mut(),
            )
        };
        if written <= 0 {
            return None;
        }
        raw.truncate(written as usize);
        Some(raw)
    }

    #[test]
    fn windows_pipe_decoder_carries_split_dbcs_character() {
        if !code_page_available(936) {
            return;
        }

        let mut decoder = WindowsPipeDecoder::with_code_pages(936, 1252);

        assert_eq!(decoder.push(&[0xc4]), None);
        assert_eq!(decoder.push(&[0xe3]), Some("你".to_string()));
        assert_eq!(decoder.finish(), None);
    }

    #[test]
    fn windows_pipe_decoder_carries_split_utf8_when_console_code_page_is_utf8() {
        let mut decoder = WindowsPipeDecoder::with_code_pages(CP_UTF8, 1252);

        assert_eq!(decoder.push(&[0xe4, 0xbd]), None);
        assert_eq!(decoder.push(&[0xa0]), Some("你".to_string()));
        assert_eq!(decoder.finish(), None);

        let mut decoder = WindowsPipeDecoder::with_code_pages(CP_UTF8, 1252);

        assert_eq!(decoder.push(&[0xf0]), None);
        assert_eq!(decoder.push(&[0x9f, 0x98]), None);
        assert_eq!(decoder.push(&[0x80]), Some("😀".to_string()));
        assert_eq!(decoder.finish(), None);
    }

    #[test]
    fn windows_pipe_decoder_prefers_utf8_when_console_code_page_is_utf8() {
        let mut decoder = WindowsPipeDecoder::with_code_pages(CP_UTF8, 936);

        assert_eq!(
            decoder.push("正在下载\n".as_bytes()),
            Some("正在下载\n".to_string())
        );
        assert_eq!(
            decoder.push("▒▒▒▒\n".as_bytes()),
            Some("▒▒▒▒\n".to_string())
        );
        assert_eq!(decoder.finish(), None);
    }

    #[test]
    fn windows_pipe_decoder_carries_split_four_byte_code_page_sequence() {
        if !code_page_available(54936) {
            return;
        }

        let Some(raw) = bytes_from_windows_code_page(54936, &[0xd83d, 0xde00]) else {
            return;
        };
        if raw.len() != 4 {
            return;
        }

        let mut decoder = WindowsPipeDecoder::with_code_pages(54936, 1252);

        assert_eq!(decoder.push(&raw[..2]), None);
        assert_eq!(decoder.push(&raw[2..3]), None);
        assert_eq!(decoder.push(&raw[3..]), Some("😀".to_string()));
        assert_eq!(decoder.finish(), None);
    }

    #[test]
    fn windows_pipe_decoder_falls_back_to_ansi_code_page() {
        if !code_page_available(1252) {
            return;
        }

        let mut decoder = WindowsPipeDecoder::with_code_pages(99999, 1252);

        assert_eq!(decoder.push(b"caf\xe9"), Some("café".to_string()));
        assert_eq!(decoder.finish(), None);
    }

    #[test]
    fn windows_pipe_decoder_falls_back_to_utf8_with_replacement() {
        let mut decoder = WindowsPipeDecoder::with_code_pages(99999, 99998);

        assert_eq!(
            decoder.push(b"caf\xc3\xa9 ok\xff"),
            Some("café ok\u{fffd}".to_string())
        );
        assert_eq!(decoder.finish(), None);
    }

    #[test]
    fn windows_pipe_decoder_finishes_a_truncated_utf8_sequence_once() {
        let mut decoder = WindowsPipeDecoder::with_code_pages(65001, 65001);
        assert_eq!(decoder.push(b"ok\xe4\xbd"), Some("ok".into()));
        assert_eq!(decoder.finish(), Some("\u{fffd}".into()));
        assert_eq!(decoder.finish(), None);
    }

    #[test]
    fn windows_pipe_decoder_carries_split_utf8_during_utf8_fallback() {
        let mut decoder = WindowsPipeDecoder::with_code_pages(99999, 99998);

        assert_eq!(decoder.push(&[0xe4, 0xbd]), None);
        assert_eq!(decoder.push(&[0xa0]), Some("你".to_string()));
        assert_eq!(decoder.finish(), None);
    }
}
