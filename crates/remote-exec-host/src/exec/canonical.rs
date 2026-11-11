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
        }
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
