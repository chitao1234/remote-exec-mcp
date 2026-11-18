//! Canonical text normalization for non-tty output.

/// Stateful ANSI/control filter applied to decoded non-tty output.
#[derive(Debug, Default)]
pub(crate) struct TextSanitizer {
    state: State,
    pending_cr: bool,
}

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
enum State {
    #[default]
    Ground,
    Escape,
    Csi,
    Osc,
    OscEscape,
}

impl TextSanitizer {
    pub(crate) fn new() -> Self {
        Self::default()
    }

    pub(crate) fn push(&mut self, chunk: &str) -> String {
        let mut output = String::with_capacity(chunk.len());
        for ch in chunk.chars() {
            self.push_char(ch, &mut output);
        }
        output
    }

    /// Ordinary decoded pipe output already has its final representation. Keep
    /// that allocation unless pending parser state or a character needs work.
    pub(crate) fn push_owned(&mut self, chunk: String) -> String {
        if self.state == State::Ground
            && !self.pending_cr
            && !chunk.chars().any(|ch| {
                (ch < '\u{20}' && ch != '\n' && ch != '\t') || ('\u{7f}'..='\u{9f}').contains(&ch)
            })
        {
            chunk
        } else {
            self.push(&chunk)
        }
    }

    pub(crate) fn finish(&mut self) -> String {
        let mut output = String::new();
        if self.pending_cr {
            output.push('\n');
            self.pending_cr = false;
        }
        self.state = State::Ground;
        output
    }

    fn push_char(&mut self, ch: char, output: &mut String) {
        if self.state == State::Ground && ch != '\r' && ch != '\n' && self.pending_cr {
            output.push('\n');
            self.pending_cr = false;
        }

        match self.state {
            State::Ground => match ch {
                '\u{1b}' => self.state = State::Escape,
                '\r' => self.pending_cr = true,
                '\n' => {
                    self.pending_cr = false;
                    output.push('\n');
                }
                '\t' => output.push('\t'),
                ch if ch < '\u{20}' || ('\u{7f}'..='\u{9f}').contains(&ch) => {}
                ch => output.push(ch),
            },
            State::Escape => match ch {
                '[' => self.state = State::Csi,
                ']' => self.state = State::Osc,
                '\u{1b}' => self.state = State::Escape,
                _ => self.state = State::Ground,
            },
            State::Csi => {
                if ('\u{40}'..='\u{7e}').contains(&ch) {
                    self.state = State::Ground;
                }
            }
            State::Osc => match ch {
                '\u{07}' => self.state = State::Ground,
                '\u{1b}' => self.state = State::OscEscape,
                _ => {}
            },
            State::OscEscape => {
                if ch == '\\' {
                    self.state = State::Ground;
                } else {
                    self.state = State::Osc;
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::TextSanitizer;
    use serde::Deserialize;

    #[derive(Deserialize)]
    struct Case {
        name: String,
        input: String,
        expected: String,
    }

    #[derive(Deserialize)]
    struct Contracts {
        cases: Vec<Case>,
    }

    #[test]
    fn shared_canonicalization_cases_match() {
        let contracts: Contracts = serde_json::from_str(include_str!(
            "../../../../tests/contracts/output_canonicalization.json"
        ))
        .expect("canonicalization fixtures parse");
        for case in contracts.cases {
            let mut sanitizer = TextSanitizer::new();
            let mut output = sanitizer.push(&case.input);
            output.push_str(&sanitizer.finish());
            assert_eq!(output, case.expected, "case `{}`", case.name);

            // Exercise every legal two-chunk boundary, including a CR or an
            // unfinished escape whose next chunk contains ordinary text.
            for split in (0..=case.input.len()).filter(|&split| case.input.is_char_boundary(split))
            {
                let mut sanitizer = TextSanitizer::new();
                let mut output = sanitizer.push_owned(case.input[..split].into());
                output.push_str(&sanitizer.push_owned(case.input[split..].into()));
                output.push_str(&sanitizer.finish());
                assert_eq!(
                    output, case.expected,
                    "case `{}` split at {split}",
                    case.name
                );
            }
        }
    }

    #[test]
    fn ordinary_owned_text_retains_its_allocation() {
        let input = String::from("ordinary héllo 中🙂\nwith\ttabs\n");
        let original = input.as_ptr();
        let mut sanitizer = TextSanitizer::new();
        let output = sanitizer.push_owned(input);
        assert_eq!(output.as_ptr(), original);
        assert_eq!(output, "ordinary héllo 中🙂\nwith\ttabs\n");
        assert!(sanitizer.finish().is_empty());
    }

    #[test]
    fn owned_chunks_apply_pending_state_and_filter_unicode_controls() {
        let mut sanitizer = TextSanitizer::new();
        assert_eq!(sanitizer.push_owned("before\r".into()), "before");
        assert_eq!(sanitizer.push_owned("after".into()), "\nafter");
        assert_eq!(sanitizer.push_owned("\x1b]title".into()), "");
        assert_eq!(sanitizer.push_owned("still title\x1b".into()), "");
        assert_eq!(
            sanitizer.push_owned("\\visible\u{7f}\u{85}\u{9f}".into()),
            "visible"
        );
        let text = String::from("normal again\n");
        let pointer = text.as_ptr();
        let output = sanitizer.push_owned(text);
        assert_eq!(output.as_ptr(), pointer);
    }

    #[test]
    fn escapes_can_span_chunks() {
        let mut sanitizer = TextSanitizer::new();
        let mut output = sanitizer.push("before\x1b[");
        output.push_str(&sanitizer.push("31mafter"));
        output.push_str(&sanitizer.finish());
        assert_eq!(output, "beforeafter");
    }
}
