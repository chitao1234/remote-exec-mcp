use super::{
    lines::{LineRange, LineSequence, Selection},
    matcher,
    parser::UpdateChunk,
};
use crate::error::PatchError;

pub(super) fn apply_sequence<'a>(
    current: &'a str,
    hunks: &[UpdateChunk<'a>],
) -> Result<LineSequence<'a>, PatchError> {
    let mut lines = LineSequence::new(LineRange::new(current, Selection::Source));
    let mut search_start = 0;
    for (hunk_index, hunk) in hunks.iter().enumerate() {
        let start = match hunk.change_context {
            Some(context) => matcher::seek_lines(
                lines.iter(),
                lines.len(),
                std::iter::once(context),
                1,
                search_start,
                false,
            )
            .ok_or_else(|| PatchError::hunk_mismatch("context_not_found", hunk_index + 1))?,
            None => search_start.min(lines.len()),
        };
        let mut old = hunk.old_lines.clone();
        let mut new = hunk.new_lines.clone();
        let found = if old.is_empty() {
            None
        } else {
            seek(&lines, &old, start, hunk.is_end_of_file)
        };
        let found = match found {
            Some(found) => Some(found),
            None if !old.is_empty()
                && hunk.is_end_of_file
                && old.len() > 1
                && old.has_sentinel() =>
            {
                old = old.slice(0, old.len() - 1);
                if new.has_sentinel() {
                    new = new.slice(0, new.len() - 1);
                }
                seek(&lines, &old, start, true)
            }
            None => None,
        };
        let index = if old.is_empty() {
            if hunk.change_context.is_some() && !hunk.is_end_of_file {
                start
            } else {
                lines.len() - usize::from(lines.has_sentinel())
            }
        } else {
            found.ok_or_else(|| PatchError::hunk_mismatch("hunk_not_found", hunk_index + 1))?
        };
        let next = index
            + new.len()
            + usize::from(old.is_empty() && hunk.change_context.is_some() && !hunk.is_end_of_file);
        lines.replace(index, old.len(), new);
        search_start = next.min(lines.len());
    }
    Ok(lines)
}

fn seek(
    lines: &LineSequence<'_>,
    pattern: &LineRange<'_>,
    start: usize,
    eof: bool,
) -> Option<usize> {
    if !eof {
        return matcher::seek_lines(
            lines.iter(),
            lines.len(),
            pattern.iter(),
            pattern.len(),
            start,
            false,
        );
    }
    let content_len = lines.len() - usize::from(lines.has_sentinel());
    let candidates = [
        Some(content_len),
        (lines.has_sentinel() && pattern.len() > 1 && pattern.has_sentinel())
            .then_some(lines.len()),
    ];
    for count in candidates.into_iter().flatten() {
        let Some(index) = count
            .checked_sub(pattern.len())
            .filter(|index| start <= *index)
        else {
            continue;
        };
        if matcher::seek_lines(
            lines.iter().take(count),
            count,
            pattern.iter(),
            pattern.len(),
            index,
            true,
        ) == Some(index)
        {
            return Some(index);
        }
    }
    None
}

#[cfg(test)]
mod tests {
    use super::apply_sequence;
    use crate::patch::lines::{LineRange, Selection};
    use crate::patch::parser::UpdateChunk;

    type Chunk<'a> = (Option<&'a str>, Vec<String>, Vec<String>, bool);
    fn chunk<'a>(context: Option<&'a str>, old: &[&str], new: &[&str], eof: bool) -> Chunk<'a> {
        (
            context,
            old.iter().map(|s| (*s).to_owned()).collect(),
            new.iter().map(|s| (*s).to_owned()).collect(),
            eof,
        )
    }
    fn apply_hunks(
        current: &str,
        chunks: &[Chunk<'_>],
        ending: &str,
    ) -> Result<String, crate::error::PatchError> {
        let bodies = chunks
            .iter()
            .map(|(_, old, new, _)| {
                let encode = |lines: &[String]| {
                    let mut body = String::new();
                    for line in lines {
                        body.push('+');
                        body.push_str(line);
                        body.push('\n');
                    }
                    body
                };
                (encode(old), encode(new))
            })
            .collect::<Vec<_>>();
        let hunks = chunks
            .iter()
            .zip(&bodies)
            .map(|((context, _, _, eof), (old, new))| UpdateChunk {
                change_context: *context,
                old_lines: LineRange::new(old, Selection::Added),
                new_lines: LineRange::new(new, Selection::Added),
                introduced: LineRange::new(new, Selection::Added),
                is_end_of_file: *eof,
            })
            .collect::<Vec<_>>();
        Ok(apply_sequence(current, &hunks)?
            .iter()
            .collect::<Vec<_>>()
            .join(ending))
    }

    #[test]
    fn pure_addition_chunks_append_at_end_like_codex() {
        let current = "alpha\nbeta\n";
        let hunks = vec![chunk(None, &[], &["gamma"], false)];

        assert_eq!(
            apply_hunks(current, &hunks, "\n").unwrap(),
            "alpha\nbeta\ngamma\n"
        );
    }

    #[test]
    fn eof_match_retries_without_trailing_empty_sentinel() {
        let current = "alpha\nbeta";
        let hunks = vec![chunk(None, &["beta", ""], &["beta", "gamma", ""], true)];

        assert_eq!(
            apply_hunks(current, &hunks, "\n").unwrap(),
            "alpha\nbeta\ngamma"
        );
    }

    #[test]
    fn eof_retry_does_not_match_non_terminal_occurrence() {
        let current = "beta\nomega\ntail";
        let hunks = vec![chunk(None, &["beta", ""], &["beta", "gamma", ""], true)];

        let err = apply_hunks(current, &hunks, "\n").unwrap_err();

        let error: crate::HostRpcError = err.into();
        assert_eq!(error.details.to_json()["reason"], "hunk_not_found");
    }

    #[test]
    fn eof_hunk_matches_last_real_line_in_newline_terminated_file() {
        let current = "before\nmiddle\nbefore\n";
        let hunks = vec![chunk(None, &["before"], &["after"], true)];

        assert_eq!(
            apply_hunks(current, &hunks, "\n").unwrap(),
            "before\nmiddle\nafter\n"
        );
    }

    #[test]
    fn eof_hunk_replaces_blank_last_real_line_in_newline_terminated_file() {
        let current = "alpha\n\n";
        let hunks = vec![chunk(None, &[""], &["omega"], true)];

        assert_eq!(
            apply_hunks(current, &hunks, "\n").unwrap(),
            "alpha\nomega\n"
        );
    }

    #[test]
    fn change_context_matches_with_trailing_whitespace() {
        let current = "alpha\nmarker  \ntail\n";
        let hunks = vec![chunk(Some("marker"), &[], &["inserted"], false)];

        assert_eq!(
            apply_hunks(current, &hunks, "\n").unwrap(),
            "alpha\ninserted\nmarker  \ntail\n"
        );
    }

    #[test]
    fn crlf_input_round_trips_as_crlf() {
        let current = "alpha\r\nbeta\r\n";
        let hunks = vec![chunk(None, &["alpha"], &["omega"], false)];

        assert_eq!(
            apply_hunks(current, &hunks, "\r\n").unwrap(),
            "omega\r\nbeta\r\n"
        );
    }

    #[test]
    fn singleton_empty_eof_hunk_does_not_retry_as_pure_insertion() {
        let current = "alpha";
        let hunks = vec![chunk(None, &[""], &["omega"], true)];

        let err = apply_hunks(current, &hunks, "\n").unwrap_err();

        let error: crate::HostRpcError = err.into();
        assert_eq!(error.details.to_json()["reason"], "hunk_not_found");
    }
}
