use remote_exec_proto::generated::contract::PatchFailureReason;

use super::{
    lines::{LineRange, LineSequence, Position, Selection},
    matcher,
    parser::UpdateChunk,
};
use crate::error::PatchError;

pub(super) fn apply_sequence<'a>(
    current: &'a str,
    hunks: &[UpdateChunk<'a>],
) -> Result<LineSequence<'a>, PatchError> {
    let mut lines = LineSequence::new(LineRange::new(current, Selection::Source));
    let mut frontier = lines.iter().position();
    for (hunk_index, hunk) in hunks.iter().enumerate() {
        let start = match hunk.change_context {
            Some(context) => matcher::seek_lines(
                lines.cursor_from(frontier.clone()),
                lines.len() - frontier.index(),
                std::iter::once(context),
                1,
                false,
            )
            .ok_or_else(|| {
                PatchError::hunk_mismatch(PatchFailureReason::ContextNotFound, hunk_index + 1)
            })?
            .begin
            .position(),
            None => frontier.clone(),
        };
        let mut old = hunk.old_lines.clone();
        let mut new = hunk.new_lines.clone();
        let found = if old.is_empty() {
            None
        } else {
            seek(&lines, &old, start.clone(), hunk.is_end_of_file)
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
                seek(&lines, &old, start.clone(), true)
            }
            None => None,
        };
        let (begin, end) = if old.is_empty() {
            let begin = if hunk.change_context.is_some() && !hunk.is_end_of_file {
                start
            } else {
                // Pure append may move before the last logical empty row,
                // including an empty row introduced by a preceding hunk.
                lines
                    .cursor_at(lines.len() - usize::from(lines.has_sentinel()))
                    .position()
            };
            (begin.clone(), begin)
        } else {
            found.ok_or_else(|| {
                PatchError::hunk_mismatch(PatchFailureReason::HunkNotFound, hunk_index + 1)
            })?
        };
        frontier = lines.replace_span(begin, end, new);
        if old.is_empty() && hunk.change_context.is_some() && !hunk.is_end_of_file {
            let mut next = lines.cursor_from(frontier);
            next.next();
            frontier = next.position();
        }
    }
    Ok(lines)
}

fn seek<'a>(
    lines: &LineSequence<'a>,
    pattern: &LineRange<'_>,
    start: Position<'a>,
    eof: bool,
) -> Option<(Position<'a>, Position<'a>)> {
    if !eof {
        let found = matcher::seek_lines(
            lines.cursor_from(start.clone()),
            lines.len() - start.index(),
            pattern.iter(),
            pattern.len(),
            false,
        )?;
        return Some((found.begin.position(), found.end.position()));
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
            .filter(|index| start.index() <= *index)
        else {
            continue;
        };
        // EOF is an anchored comparison, not a search for an earlier match.
        if let Some(found) = matcher::seek_lines(
            lines.cursor_at(index),
            pattern.len(),
            pattern.iter(),
            pattern.len(),
            false,
        ) {
            return Some((found.begin.position(), found.end.position()));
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
        assert_eq!(error.details.to_mcp_json()["reason"], "hunk_not_found");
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
        assert_eq!(error.details.to_mcp_json()["reason"], "hunk_not_found");
    }
    #[test]
    fn pure_append_can_reexpose_a_previously_inserted_terminal_empty_row() {
        let chunks = vec![
            chunk(None, &[], &["a", ""], false),
            chunk(None, &[], &["b"], false),
            chunk(None, &[""], &["last"], false),
        ];
        assert_eq!(apply_hunks("x", &chunks, "\n").unwrap(), "x\na\nb\nlast");
    }

    #[test]
    fn successive_hunks_keep_frontier_in_the_surviving_suffix() {
        use std::fmt::Write;

        let mut source = String::new();
        let mut expected = String::new();
        for index in 0..200 {
            writeln!(source, "line-{index}").unwrap();
            writeln!(expected, "new-{index}").unwrap();
        }
        let chunks = (0..200)
            .map(|index| {
                chunk(
                    None,
                    &[&format!("line-{index}")],
                    &[&format!("new-{index}")],
                    false,
                )
            })
            .collect::<Vec<_>>();
        assert_eq!(apply_hunks(&source, &chunks, "\n").unwrap(), expected);
    }

    fn vector_apply(current: &str, chunks: &[Chunk<'_>]) -> Option<String> {
        use super::matcher;
        let mut lines = LineRange::new(current, Selection::Source)
            .iter()
            .map(str::to_string)
            .collect::<Vec<_>>();
        let mut frontier = 0;
        for (context, old, new, eof) in chunks {
            let start = match context {
                Some(context) => {
                    frontier
                        + matcher::seek_lines(
                            lines[frontier..].iter().map(String::as_str),
                            lines.len() - frontier,
                            std::iter::once(*context),
                            1,
                            false,
                        )?
                        .index
                }
                None => frontier.min(lines.len()),
            };
            let mut old = old.clone();
            let mut new = new.clone();
            let seek = |pattern: &[String]| {
                if !eof {
                    return matcher::seek_lines(
                        lines[start..].iter().map(String::as_str),
                        lines.len() - start,
                        pattern.iter().map(String::as_str),
                        pattern.len(),
                        false,
                    )
                    .map(|found| start + found.index);
                }
                let sentinel = lines.last().is_some_and(String::is_empty);
                for count in [
                    Some(lines.len() - usize::from(sentinel)),
                    (sentinel && pattern.len() > 1 && pattern.last().is_some_and(String::is_empty))
                        .then_some(lines.len()),
                ]
                .into_iter()
                .flatten()
                {
                    let Some(index) = count
                        .checked_sub(pattern.len())
                        .filter(|index| *index >= start)
                    else {
                        continue;
                    };
                    if matcher::seek_lines(
                        lines[index..].iter().map(String::as_str),
                        pattern.len(),
                        pattern.iter().map(String::as_str),
                        pattern.len(),
                        false,
                    )
                    .is_some()
                    {
                        return Some(index);
                    }
                }
                None
            };
            let found = if old.is_empty() { None } else { seek(&old) };
            let found = if found.is_none()
                && !old.is_empty()
                && *eof
                && old.len() > 1
                && old.last().is_some_and(String::is_empty)
            {
                old.pop();
                if new.last().is_some_and(String::is_empty) {
                    new.pop();
                }
                seek(&old)
            } else {
                found
            };
            let index = if old.is_empty() {
                if context.is_some() && !eof {
                    start
                } else {
                    lines.len() - usize::from(lines.last().is_some_and(String::is_empty))
                }
            } else {
                found?
            };
            frontier =
                (index + new.len() + usize::from(old.is_empty() && context.is_some() && !eof))
                    .min(lines.len() - old.len() + new.len());
            lines.splice(index..index + old.len(), new);
        }
        Some(lines.join("\n"))
    }

    #[test]
    fn positioned_edits_match_vector_semantics_for_multiple_hunks() {
        let alphabet = ["a", "b", "a ", "", "—", "-"];
        let mut random = 23u64;
        let mut sample = |max: usize| {
            random = random.wrapping_mul(6364136223846793005).wrapping_add(1);
            (random >> 32) as usize % max
        };
        for case in 0..600 {
            let source = (0..sample(15))
                .map(|_| alphabet[sample(alphabet.len())])
                .collect::<Vec<_>>()
                .join("\n");
            let chunks = (0..1 + sample(8))
                .map(|_| {
                    let context = (sample(4) == 0).then(|| alphabet[sample(alphabet.len())]);
                    let old = (0..sample(4))
                        .map(|_| alphabet[sample(alphabet.len())].to_string())
                        .collect();
                    let new = (0..sample(4))
                        .map(|_| alphabet[sample(alphabet.len())].to_string())
                        .collect();
                    (context, old, new, sample(5) == 0)
                })
                .collect::<Vec<_>>();
            assert_eq!(
                apply_hunks(&source, &chunks, "\n").ok(),
                vector_apply(&source, &chunks),
                "case={case}, source={source:?}, chunks={chunks:?}"
            );
        }
    }
}
