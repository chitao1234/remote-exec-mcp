//! Canonical text normalization for terminal and pipe output.

/// Normalize decoded UTF-8 output for the agent-facing text view.
///
/// Strips ANSI CSI/OSC/two-byte escapes, normalizes `CRLF` and lone `CR` to
/// `LF`, and drops C0/C1 controls except `LF` and tab. Unicode is preserved.
pub fn sanitize_text(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    let mut chars = input.chars().peekable();
    while let Some(ch) = chars.next() {
        match ch {
            '\r' => {
                if chars.peek() == Some(&'\n') {
                    chars.next();
                }
                out.push('\n');
            }
            '\u{1b}' => skip_escape(&mut chars),
            '\n' | '\t' => out.push(ch),
            ch if is_control(ch) => {}
            ch => out.push(ch),
        }
    }
    out
}

fn is_control(ch: char) -> bool {
    let value = ch as u32;
    value < 0x20 || (0x7f..=0x9f).contains(&value)
}

fn skip_escape<I: Iterator<Item = char>>(chars: &mut std::iter::Peekable<I>) {
    match chars.next() {
        Some('[') => {
            for ch in chars.by_ref() {
                if ('\u{40}'..='\u{7e}').contains(&ch) {
                    break;
                }
            }
        }
        Some(']') => {
            let mut previous = '\0';
            for ch in chars.by_ref() {
                if ch == '\u{7}' {
                    break;
                }
                if previous == '\u{1b}' && ch == '\\' {
                    break;
                }
                previous = ch;
            }
        }
        Some(_) => {}
        None => {}
    }
}

#[cfg(test)]
mod tests {
    use super::sanitize_text;

    #[test]
    fn strips_ansi_and_normalizes_newlines() {
        assert_eq!(sanitize_text("\u{1b}[31mred\u{1b}[0m"), "red");
        assert_eq!(sanitize_text("a\r\nb"), "a\nb");
        assert_eq!(sanitize_text("a\rb"), "a\nb");
        assert_eq!(sanitize_text("a\u{7}b"), "ab");
        assert_eq!(sanitize_text("a\tb"), "a\tb");
        assert_eq!(sanitize_text("\u{1b}]0;title\u{7}x"), "x");
        assert_eq!(sanitize_text("\u{1b}Mx"), "x");
        assert_eq!(sanitize_text("héllo — ok"), "héllo — ok");
    }
}
