//! Borrowed line ranges into the one source document or patch request.
//! Positions retain physical cursors, so matching and splitting do not re-read
//! an already traversed source prefix. There is no allocation per source line.

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Selection {
    Source,
    Added,
    Old,
    New,
}

#[derive(Debug, Clone, PartialEq, Eq)]
struct LineCursor<'a> {
    remaining: &'a str,
    selection: Selection,
    sentinel: bool,
}

impl<'a> Iterator for LineCursor<'a> {
    type Item = &'a str;

    fn next(&mut self) -> Option<Self::Item> {
        loop {
            if self.remaining.is_empty() {
                return std::mem::take(&mut self.sentinel).then_some("");
            }
            let (line, rest) = self
                .remaining
                .split_once('\n')
                .unwrap_or((self.remaining, ""));
            self.remaining = rest;
            let line = line.strip_suffix('\r').unwrap_or(line);
            let selected = match self.selection {
                Selection::Source => Some(line),
                Selection::Added => line.strip_prefix('+'),
                Selection::Old | Selection::New if line.is_empty() => Some(line),
                Selection::Old => line.strip_prefix([' ', '-']),
                Selection::New => line.strip_prefix([' ', '+']),
            };
            if selected.is_some() {
                return selected;
            }
        }
    }
}

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub(super) struct LineStats {
    count: usize,
    bytes: u64,
    last_empty: bool,
}

impl LineStats {
    pub(super) fn push(&mut self, line: &str) {
        self.count += 1;
        self.bytes += line.len() as u64;
        self.last_empty = line.is_empty();
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LineRange<'a> {
    cursor: LineCursor<'a>,
    stats: LineStats,
}

impl<'a> LineRange<'a> {
    pub fn new(text: &'a str, selection: Selection) -> Self {
        let mut range = Self::with_stats(text, selection, LineStats::default());
        for line in range.cursor.clone() {
            range.stats.push(line);
        }
        range
    }

    pub(super) fn with_stats(text: &'a str, selection: Selection, stats: LineStats) -> Self {
        Self {
            cursor: LineCursor {
                remaining: text,
                selection,
                sentinel: selection == Selection::Source && text.ends_with('\n'),
            },
            stats,
        }
    }

    pub fn len(&self) -> usize {
        self.stats.count
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    pub fn iter(&self) -> impl Iterator<Item = &'a str> + Clone + use<'a> {
        self.cursor.clone().take(self.len())
    }

    pub fn slice(&self, start: usize, count: usize) -> Self {
        assert!(start <= self.len() && count <= self.len() - start);
        if start == 0 && count == self.len() {
            return self.clone();
        }
        let mut cursor = self.cursor.clone();
        for _ in 0..start {
            cursor.next();
        }
        let mut stats = LineStats::default();
        for line in cursor.clone().take(count) {
            stats.push(line);
        }
        Self { cursor, stats }
    }

    pub fn has_sentinel(&self) -> bool {
        self.stats.count != 0 && self.stats.last_empty
    }
}

/// Value-only snapshot of a boundary in the current range vector. A splice
/// invalidates old positions; it returns the rebased next frontier instead.
#[derive(Debug, Clone)]
pub(super) struct Position<'a> {
    range: usize,
    cursor: LineCursor<'a>,
    in_range: LineStats,
    index: usize,
    bytes: u64,
    previous_empty: bool,
}

impl Position<'_> {
    pub(super) fn index(&self) -> usize {
        self.index
    }
}

#[derive(Clone)]
pub(super) struct SequenceCursor<'s, 'a> {
    ranges: &'s [LineRange<'a>],
    position: Position<'a>,
}

impl<'a> SequenceCursor<'_, 'a> {
    pub(super) fn position(&self) -> Position<'a> {
        self.position.clone()
    }
}

impl<'a> Iterator for SequenceCursor<'_, 'a> {
    type Item = &'a str;

    fn next(&mut self) -> Option<Self::Item> {
        let range = self.ranges.get(self.position.range)?;
        let line = self
            .position
            .cursor
            .next()
            .expect("range count matches cursor");
        self.position.in_range.push(line);
        self.position.index += 1;
        self.position.bytes += line.len() as u64;
        self.position.previous_empty = line.is_empty();
        if self.position.in_range.count == range.len() {
            self.position.range += 1;
            self.position.in_range = LineStats::default();
            if let Some(next) = self.ranges.get(self.position.range) {
                self.position.cursor = next.cursor.clone();
            }
        }
        Some(line)
    }
}

#[derive(Debug)]
pub(super) struct LineSequence<'a> {
    ranges: Vec<LineRange<'a>>,
    scratch: Vec<LineRange<'a>>,
    count: usize,
    bytes: u64,
}

impl<'a> LineSequence<'a> {
    pub(super) fn new(range: LineRange<'a>) -> Self {
        let count = range.len();
        let bytes = range.stats.bytes;
        Self {
            ranges: if count == 0 { Vec::new() } else { vec![range] },
            scratch: Vec::new(),
            count,
            bytes,
        }
    }

    pub(super) fn len(&self) -> usize {
        self.count
    }

    pub(super) fn iter(&self) -> SequenceCursor<'_, 'a> {
        self.cursor_at(0)
    }

    pub(super) fn cursor_from(&self, position: Position<'a>) -> SequenceCursor<'_, 'a> {
        SequenceCursor {
            ranges: &self.ranges,
            position,
        }
    }

    pub(super) fn cursor_at(&self, index: usize) -> SequenceCursor<'_, 'a> {
        assert!(index <= self.count);
        let mut position = Position {
            range: 0,
            cursor: LineCursor {
                remaining: "",
                selection: Selection::Source,
                sentinel: false,
            },
            in_range: LineStats::default(),
            index: 0,
            bytes: 0,
            previous_empty: false,
        };
        for range in &self.ranges {
            if position.index + range.len() > index {
                position.cursor = range.cursor.clone();
                let mut cursor = self.cursor_from(position);
                for _ in cursor.position.index..index {
                    cursor.next();
                }
                return cursor;
            }
            position.range += 1;
            position.index += range.len();
            position.bytes += range.stats.bytes;
            position.previous_empty = range.stats.last_empty;
        }
        self.cursor_from(position)
    }

    pub(super) fn has_sentinel(&self) -> bool {
        self.ranges.last().is_some_and(LineRange::has_sentinel)
    }

    pub(super) fn replace_span(
        &mut self,
        begin: Position<'a>,
        end: Position<'a>,
        inserted: LineRange<'a>,
    ) -> Position<'a> {
        assert!(begin.index <= end.index && end.index <= self.count);
        let removed_bytes = end.bytes - begin.bytes;
        self.scratch.clear();
        self.scratch.reserve(self.ranges.len() + 2);
        self.scratch.extend_from_slice(&self.ranges[..begin.range]);
        if begin.in_range.count != 0 {
            let mut prefix = self.ranges[begin.range].clone();
            prefix.stats = begin.in_range;
            self.scratch.push(prefix);
        }
        let added = inserted.stats;
        if !inserted.is_empty() {
            self.scratch.push(inserted);
        }
        let frontier_range = self.scratch.len();
        if let Some(range) = self.ranges.get(end.range) {
            let mut suffix = range.clone();
            suffix.cursor = end.cursor;
            suffix.stats.count -= end.in_range.count;
            suffix.stats.bytes -= end.in_range.bytes;
            self.scratch.push(suffix);
            self.scratch
                .extend_from_slice(&self.ranges[end.range + 1..]);
        }
        std::mem::swap(&mut self.ranges, &mut self.scratch);
        self.count = self.count - (end.index - begin.index) + added.count;
        self.bytes = self.bytes - removed_bytes + added.bytes;
        Position {
            range: frontier_range,
            cursor: self.ranges.get(frontier_range).map_or_else(
                || LineCursor {
                    remaining: "",
                    selection: Selection::Source,
                    sentinel: false,
                },
                |range| range.cursor.clone(),
            ),
            in_range: LineStats::default(),
            index: begin.index + added.count,
            bytes: begin.bytes + added.bytes,
            previous_empty: if added.count == 0 {
                begin.previous_empty
            } else {
                added.last_empty
            },
        }
    }

    #[cfg(test)]
    pub(super) fn replace(&mut self, start: usize, removed: usize, inserted: LineRange<'a>) {
        let begin = self.cursor_at(start).position();
        let end = self.cursor_at(start + removed).position();
        self.replace_span(begin, end, inserted);
    }

    /// Logical join plus the patch tool's existing final-newline rule.
    pub(super) fn pieces<'b>(&'b self, ending: &'a str) -> impl Iterator<Item = &'a str> + 'b {
        let last_is_empty = self.count > 1 && self.has_sentinel();
        self.iter()
            .enumerate()
            .flat_map(move |(index, line)| {
                [
                    Some(line),
                    (index + 1 < self.count || (!last_is_empty && index + 1 == self.count))
                        .then_some(ending),
                ]
                .into_iter()
                .flatten()
            })
            .chain((self.count == 0).then_some(ending))
    }

    pub(super) fn utf8_len(&self, ending: &'a str) -> Option<u64> {
        let separators = if self.count == 0 {
            1
        } else {
            self.count - usize::from(self.count > 1 && self.has_sentinel())
        };
        self.bytes
            .checked_add((separators as u64).checked_mul(ending.len() as u64)?)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn short_source_lines_use_ranges_and_preserve_empty_output_newline() {
        let source = "a\n".repeat(500_000);
        let mut lines = LineSequence::new(LineRange::new(&source, Selection::Source));
        lines.replace(1, 1, LineRange::new("+longer\n+line\n", Selection::Added));
        assert_eq!(lines.ranges.len(), 3);
        assert_eq!(lines.len(), 500_002);
        assert_eq!(
            lines.iter().take(4).collect::<Vec<_>>(),
            ["a", "longer", "line", "a"]
        );
        assert_eq!(lines.utf8_len("\n"), Some(source.len() as u64 + 10));
        for text in ["", "\r"] {
            let empty = LineSequence::new(LineRange::new(text, Selection::Source));
            assert_eq!(empty.pieces("\n").collect::<String>(), "\n");
        }
    }

    #[test]
    fn position_splits_keep_metadata_and_terminal_empty_rows() {
        for text in ["", "a", "a\n", "\n", "\r", "a\r\nb\n\n"] {
            let count = LineRange::new(text, Selection::Source).len();
            for begin in 0..=count {
                for end in begin..=count {
                    let mut lines = LineSequence::new(LineRange::new(text, Selection::Source));
                    let mut expected = lines.iter().collect::<Vec<_>>();
                    expected.splice(begin..end, ["new", ""]);
                    let next = lines.replace_span(
                        lines.cursor_at(begin).position(),
                        lines.cursor_at(end).position(),
                        LineRange::new("+new\n+\n", Selection::Added),
                    );
                    assert_eq!(next.index(), begin + 2);
                    assert_eq!(lines.iter().collect::<Vec<_>>(), expected);
                    assert_eq!(
                        lines.utf8_len("\r\n"),
                        Some(lines.pieces("\r\n").map(|piece| piece.len() as u64).sum())
                    );
                }
            }
        }
    }
}
