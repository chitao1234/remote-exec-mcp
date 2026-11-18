//! Borrowed line ranges into the one source document or patch request.
//! A range carries a cursor and count, never one allocation per source line.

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
                return if std::mem::take(&mut self.sentinel) {
                    Some("")
                } else {
                    None
                };
            }
            let (line, rest) = match self.remaining.split_once('\n') {
                Some((line, rest)) => (line, rest),
                None => (self.remaining, ""),
            };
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

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LineRange<'a> {
    cursor: LineCursor<'a>,
    count: usize,
}

impl<'a> LineRange<'a> {
    pub fn new(text: &'a str, selection: Selection) -> Self {
        let cursor = LineCursor {
            remaining: text,
            selection,
            sentinel: selection == Selection::Source && text.ends_with('\n'),
        };
        let count = cursor.clone().count();
        Self { cursor, count }
    }

    pub fn len(&self) -> usize {
        self.count
    }

    pub fn is_empty(&self) -> bool {
        self.count == 0
    }

    pub fn iter(&self) -> impl Iterator<Item = &'a str> + Clone + use<'a> {
        self.cursor.clone().take(self.count)
    }

    pub fn slice(&self, start: usize, count: usize) -> Self {
        assert!(start <= self.count && count <= self.count - start);
        let mut cursor = self.cursor.clone();
        for _ in 0..start {
            cursor.next();
        }
        Self { cursor, count }
    }

    pub fn has_sentinel(&self) -> bool {
        self.iter().last().is_some_and(str::is_empty)
    }
}

#[derive(Debug)]
pub(super) struct LineSequence<'a> {
    ranges: Vec<LineRange<'a>>,
    count: usize,
}

impl<'a> LineSequence<'a> {
    pub(super) fn new(range: LineRange<'a>) -> Self {
        let count = range.len();
        Self {
            ranges: if count == 0 { Vec::new() } else { vec![range] },
            count,
        }
    }

    pub(super) fn len(&self) -> usize {
        self.count
    }

    pub(super) fn iter(&self) -> impl Iterator<Item = &'a str> + Clone {
        self.ranges.iter().flat_map(LineRange::iter)
    }

    pub(super) fn has_sentinel(&self) -> bool {
        self.ranges.last().is_some_and(LineRange::has_sentinel)
    }

    pub(super) fn replace(&mut self, start: usize, removed: usize, inserted: LineRange<'a>) {
        assert!(start <= self.count && removed <= self.count - start);
        let mut ranges = Vec::with_capacity(self.ranges.len() + 2);
        self.append_slice(&mut ranges, 0, start);
        let added = inserted.len();
        if !inserted.is_empty() {
            ranges.push(inserted);
        }
        self.append_slice(&mut ranges, start + removed, self.count);
        self.ranges = ranges;
        self.count = self.count - removed + added;
    }

    fn append_slice(&self, output: &mut Vec<LineRange<'a>>, begin: usize, end: usize) {
        let mut offset = 0;
        for range in &self.ranges {
            let from = begin.max(offset);
            let through = end.min(offset + range.len());
            if from < through {
                output.push(range.slice(from - offset, through - from));
            }
            offset += range.len();
            if offset >= end {
                break;
            }
        }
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
        self.pieces(ending)
            .try_fold(0u64, |length, piece| length.checked_add(piece.len() as u64))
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
}
