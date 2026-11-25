use std::path::PathBuf;

use super::lines::{LineRange, LineStats, Selection};

#[derive(Debug, Clone)]
pub enum ParseError {
    Header,
    Footer,
    EnvironmentId,
    Action,
    AddLine,
    HunkHeader,
    HunkLine,
    HunkNoChanges,
    EmptyUpdate,
    ActionAtPath(Box<ParseError>, PathBuf),
}

impl std::fmt::Display for ParseError {
    fn fmt(&self, formatter: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let message = match self {
            Self::Header => "invalid patch header",
            Self::Footer => "invalid patch footer",
            Self::EnvironmentId => "patch environment ID cannot be empty",
            Self::Action => "unsupported patch action",
            Self::AddLine => "add file lines must start with `+`",
            Self::HunkHeader => "invalid update hunk header",
            Self::HunkLine => "invalid update hunk line",
            Self::HunkNoChanges => "update hunk has no changes",
            Self::EmptyUpdate => "update file hunk is empty",
            Self::ActionAtPath(error, _) => return std::fmt::Display::fmt(error, formatter),
        };
        formatter.write_str(message)
    }
}

impl std::error::Error for ParseError {}

impl ParseError {
    pub(super) fn reason(&self) -> &'static str {
        match self {
            Self::Header => "invalid_header",
            Self::Footer => "invalid_footer",
            Self::EnvironmentId => "empty_environment_id",
            Self::Action => "invalid_action",
            Self::AddLine => "invalid_add_line",
            Self::HunkHeader => "invalid_hunk_header",
            Self::HunkLine => "invalid_hunk_line",
            Self::HunkNoChanges => "hunk_no_changes",
            Self::EmptyUpdate => "empty_update",
            Self::ActionAtPath(error, _) => error.reason(),
        }
    }

    pub(super) fn path(&self) -> Option<&std::path::Path> {
        match self {
            Self::ActionAtPath(_, path) => Some(path),
            _ => None,
        }
    }

    fn with_path(self, path: PathBuf) -> Self {
        Self::ActionAtPath(Box::new(self), path)
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum PatchAction<'a> {
    Add {
        path: PathBuf,
        lines: LineRange<'a>,
    },
    Delete {
        path: PathBuf,
    },
    Update {
        path: PathBuf,
        move_to: Option<PathBuf>,
        hunks: Vec<UpdateChunk<'a>>,
    },
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct UpdateChunk<'a> {
    pub change_context: Option<&'a str>,
    pub old_lines: LineRange<'a>,
    pub new_lines: LineRange<'a>,
    pub introduced: LineRange<'a>,
    pub is_end_of_file: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ParsedPatch<'a> {
    pub actions: Vec<PatchAction<'a>>,
    pub environment_id: Option<String>,
}

fn trim_patch_whitespace(line: &str) -> &str {
    line.trim()
}

fn strip_control_prefix<'a>(line: &'a str, prefix: &str) -> Option<&'a str> {
    trim_patch_whitespace(line)
        .strip_prefix(prefix)
        .map(str::trim)
}

fn is_structural_control_line(line: &str) -> bool {
    trim_patch_whitespace(line).starts_with("*** ")
}

fn parse_hunk_header(line: &str) -> Result<Option<&str>, ParseError> {
    let line = trim_patch_whitespace(line);
    if line == "@@" {
        return Ok(None);
    }
    if let Some(rest) = line.strip_prefix("@@ ") {
        return Ok(Some(rest));
    }
    Err(ParseError::HunkHeader)
}

pub fn parse_patch(input: &str) -> Result<ParsedPatch<'_>, ParseError> {
    PatchParser::new(input)?.parse_actions()
}

struct PatchParser<'a> {
    input: &'a str,
    remaining: std::str::Lines<'a>,
    current: Option<&'a str>,
    environment_id: Option<String>,
}

impl<'a> PatchParser<'a> {
    fn new(input: &'a str) -> Result<Self, ParseError> {
        let mut remaining = input.lines();
        if remaining.next().map(trim_patch_whitespace) != Some("*** Begin Patch") {
            return Err(ParseError::Header);
        }
        if input.lines().last().map(trim_patch_whitespace) != Some("*** End Patch") {
            return Err(ParseError::Footer);
        }
        let current = remaining.next();
        Ok(Self {
            input,
            remaining,
            current,
            environment_id: None,
        })
    }

    fn parse_actions(&mut self) -> Result<ParsedPatch<'a>, ParseError> {
        self.parse_environment_id()?;
        let mut actions = Vec::new();
        while !self.at_body_end() {
            actions.push(self.parse_action()?);
        }

        Ok(ParsedPatch {
            actions,
            environment_id: self.environment_id.take(),
        })
    }

    fn parse_environment_id(&mut self) -> Result<(), ParseError> {
        if self.at_body_end() {
            return Ok(());
        }

        let Some(environment_id) = strip_control_prefix(self.current(), "*** Environment ID:")
        else {
            return Ok(());
        };
        if environment_id.is_empty() {
            return Err(ParseError::EnvironmentId);
        }
        self.environment_id = Some(environment_id.to_string());
        self.advance();
        Ok(())
    }

    fn parse_action(&mut self) -> Result<PatchAction<'a>, ParseError> {
        let line = self.current();
        if let Some(path) = strip_control_prefix(line, "*** Add File: ") {
            let path = PathBuf::from(path);
            return self
                .parse_add_file(path.clone())
                .map_err(|error| error.with_path(path));
        }

        if let Some(path) = strip_control_prefix(line, "*** Delete File: ") {
            return Ok(self.parse_delete_file(path.into()));
        }

        if let Some(path) = strip_control_prefix(line, "*** Update File: ") {
            let path = PathBuf::from(path);
            return self
                .parse_update_file(path.clone())
                .map_err(|error| error.with_path(path));
        }

        Err(ParseError::Action)
    }

    fn parse_add_file(&mut self, path: PathBuf) -> Result<PatchAction<'a>, ParseError> {
        self.advance();
        let begin = self.position();
        let mut stats = LineStats::default();
        while !self.at_body_end() && !is_structural_control_line(self.current()) {
            let raw = self.current();
            stats.push(raw.strip_prefix('+').ok_or(ParseError::AddLine)?);
            self.advance();
        }

        let lines =
            LineRange::with_stats(&self.input[begin..self.position()], Selection::Added, stats);
        Ok(PatchAction::Add { path, lines })
    }

    fn parse_delete_file(&mut self, path: PathBuf) -> PatchAction<'a> {
        self.advance();
        PatchAction::Delete { path }
    }

    fn parse_update_file(&mut self, path: PathBuf) -> Result<PatchAction<'a>, ParseError> {
        self.advance();
        let move_to = self.parse_move_to();
        let mut hunks = Vec::new();
        while !self.at_body_end() && !is_structural_control_line(self.current()) {
            let chunk = self.parse_update_chunk(hunks.is_empty())?;
            let is_end_of_file = chunk.is_end_of_file;
            hunks.push(chunk);
            if is_end_of_file {
                self.consume_blank_lines_after_end_of_file();
            }
        }
        if hunks.is_empty() {
            return Err(ParseError::EmptyUpdate);
        }

        Ok(PatchAction::Update {
            path,
            move_to,
            hunks,
        })
    }

    fn parse_move_to(&mut self) -> Option<PathBuf> {
        if self.at_body_end() {
            return None;
        }

        let destination = strip_control_prefix(self.current(), "*** Move to: ")?;
        let destination = PathBuf::from(destination);
        self.advance();
        Some(destination)
    }

    fn parse_update_chunk(&mut self, is_first_hunk: bool) -> Result<UpdateChunk<'a>, ParseError> {
        let change_context = self.parse_update_chunk_header(is_first_hunk)?;
        let begin = self.position();
        let mut old = LineStats::default();
        let mut new = LineStats::default();
        let mut added = LineStats::default();
        while self.current_line_is_update_chunk_body() {
            let line = self.current();
            if line.is_empty() {
                old.push("");
                new.push("");
            } else {
                if !line.starts_with([' ', '-', '+']) {
                    return Err(ParseError::HunkLine);
                }
                let content = &line[1..];
                match line.as_bytes()[0] {
                    b' ' => {
                        old.push(content);
                        new.push(content);
                    }
                    b'-' => old.push(content),
                    b'+' => {
                        new.push(content);
                        added.push(content);
                    }
                    _ => return Err(ParseError::HunkLine),
                }
            }
            self.advance();
        }

        let body = &self.input[begin..self.position()];
        let old_lines = LineRange::with_stats(body, Selection::Old, old);
        let new_lines = LineRange::with_stats(body, Selection::New, new);
        let introduced = LineRange::with_stats(body, Selection::Added, added);
        let is_end_of_file = self.consume_end_of_file_marker();
        if old_lines.is_empty() && new_lines.is_empty() {
            return Err(ParseError::HunkNoChanges);
        }

        Ok(UpdateChunk {
            change_context,
            old_lines,
            new_lines,
            introduced,
            is_end_of_file,
        })
    }

    fn parse_update_chunk_header(
        &mut self,
        is_first_hunk: bool,
    ) -> Result<Option<&'a str>, ParseError> {
        let line = self.current();
        if trim_patch_whitespace(line).starts_with("@@") {
            let header = parse_hunk_header(line)?;
            self.advance();
            return Ok(header);
        }

        if is_first_hunk {
            return Ok(None);
        }

        Err(ParseError::HunkHeader)
    }

    fn current_line_is_update_chunk_body(&self) -> bool {
        !self.at_body_end()
            && !trim_patch_whitespace(self.current()).starts_with("@@")
            && trim_patch_whitespace(self.current()) != "*** End of File"
            && !is_structural_control_line(self.current())
    }

    fn consume_blank_lines_after_end_of_file(&mut self) {
        while !self.at_body_end() && trim_patch_whitespace(self.current()).is_empty() {
            self.advance();
        }
    }

    fn consume_end_of_file_marker(&mut self) -> bool {
        if !self.at_body_end() && trim_patch_whitespace(self.current()) == "*** End of File" {
            self.advance();
            true
        } else {
            false
        }
    }

    fn at_body_end(&self) -> bool {
        self.current.is_none() || self.remaining.clone().next().is_none()
    }

    fn current(&self) -> &'a str {
        self.current.expect("patch parser current line")
    }

    fn position(&self) -> usize {
        self.current.map_or(self.input.len(), |line| {
            line.as_ptr() as usize - self.input.as_ptr() as usize
        })
    }

    fn advance(&mut self) {
        self.current = self.remaining.next();
    }
}

#[cfg(test)]
mod tests {
    use super::{PatchAction, parse_patch};

    #[test]
    fn parses_horizontal_and_unicode_control_whitespace_and_moves() {
        let parsed = parse_patch(concat!(
            " \t*** Begin Patch\t\n",
            "\u{2003}*** Environment ID: builder-a\u{2002}\n",
            "\t*** Update File: old.txt  \n",
            "  *** Move to: new.txt\t\n",
            " \t@@ marker\t\n-old\n+new\n",
            "\t*** End of File \n",
            "\u{202f}*** End Patch\u{1680}\n",
        ))
        .unwrap();
        assert_eq!(parsed.environment_id.as_deref(), Some("builder-a"));
        let PatchAction::Update {
            path,
            move_to,
            hunks,
        } = &parsed.actions[0]
        else {
            panic!()
        };
        assert_eq!(path.to_str(), Some("old.txt"));
        assert_eq!(move_to.as_deref().unwrap().to_str(), Some("new.txt"));
        assert_eq!(hunks[0].change_context, Some("marker"));
        assert!(hunks[0].is_end_of_file);
        assert_eq!(hunks[0].old_lines.iter().collect::<Vec<_>>(), ["old"]);
        assert_eq!(hunks[0].new_lines.iter().collect::<Vec<_>>(), ["new"]);
    }

    #[test]
    fn first_update_chunk_can_omit_header_and_borrows_context_once() {
        let input = "*** Begin Patch\n*** Update File: demo.txt\n before\n\n-after\n+changed\n*** End Patch\n";
        let parsed = parse_patch(input).unwrap();
        let PatchAction::Update { hunks, .. } = &parsed.actions[0] else {
            panic!()
        };
        let hunk = &hunks[0];
        assert_eq!(
            hunk.old_lines.iter().collect::<Vec<_>>(),
            ["before", "", "after"]
        );
        assert_eq!(
            hunk.new_lines.iter().collect::<Vec<_>>(),
            ["before", "", "changed"]
        );
        assert_eq!(hunk.introduced.iter().collect::<Vec<_>>(), ["changed"]);
        let before = hunk.old_lines.iter().next().unwrap();
        assert!(before.as_ptr() >= input.as_ptr());
        assert!(before.as_ptr() < input.as_ptr().wrapping_add(input.len()));
        assert_eq!(
            before.as_ptr(),
            hunk.new_lines.iter().next().unwrap().as_ptr()
        );
    }

    #[test]
    fn accepts_blank_separator_after_end_of_file() {
        let parsed = parse_patch("*** Begin Patch\n*** Update File: demo.txt\n@@\n old\n+after\n*** End of File\n\n@@\n+final\n*** End Patch\n").unwrap();
        let PatchAction::Update { hunks, .. } = &parsed.actions[0] else {
            panic!()
        };
        assert_eq!(hunks.len(), 2);
        assert!(hunks[0].is_end_of_file);
        assert!(hunks[1].old_lines.is_empty());
        assert_eq!(hunks[1].introduced.iter().collect::<Vec<_>>(), ["final"]);
    }

    #[test]
    fn add_content_and_empty_envelope() {
        assert!(
            parse_patch("*** Begin Patch\n*** End Patch\n")
                .unwrap()
                .actions
                .is_empty()
        );
        let parsed =
            parse_patch("*** Begin Patch\n*** Add File: a\n+demo\n+\n*** End Patch\n").unwrap();
        let PatchAction::Add { lines, .. } = &parsed.actions[0] else {
            panic!()
        };
        assert_eq!(lines.iter().collect::<Vec<_>>(), ["demo", ""]);
    }

    #[test]
    fn rejects_empty_update_environment_and_early_footer() {
        for input in [
            "*** Begin Patch\n*** Update File: demo\n*** End Patch\n",
            "*** Begin Patch\n*** Environment ID: \n*** End Patch\n",
            "*** Begin Patch\n*** End Patch\n*** Add File: later\n+x\n*** End Patch\n",
        ] {
            assert!(parse_patch(input).is_err(), "{input}");
        }
    }

    #[test]
    fn parse_errors_keep_the_current_action_path_when_available() {
        let error = parse_patch(
            "*** Begin Patch\n*** Add File: generated.txt\nmissing-prefix\n*** End Patch\n",
        )
        .unwrap_err();
        assert_eq!(error.reason(), "invalid_add_line");
        assert_eq!(
            error.path().and_then(std::path::Path::to_str),
            Some("generated.txt")
        );

        let error =
            parse_patch("*** Begin Patch\n*** Update File: source.txt\n@@bad\n*** End Patch\n")
                .unwrap_err();
        assert_eq!(error.reason(), "invalid_hunk_header");
        assert_eq!(
            error.path().and_then(std::path::Path::to_str),
            Some("source.txt")
        );
    }
}
