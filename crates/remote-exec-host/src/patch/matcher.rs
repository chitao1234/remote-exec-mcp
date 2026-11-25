// Fingerprints only filter candidates; every accepted match is compared again.
// Two source cursors remove/add the rolling window ends without retaining a
// per-line index or ring. Deliberate hash collisions can still cost O(N*M).
const DIRECT_PATTERN_LINES: usize = 8;
const WINDOW_BASE: u64 = 0x9e37_79b1_85eb_ca87;

pub(super) struct Match<I> {
    pub(super) begin: I,
    pub(super) end: I,
    #[cfg(test)]
    pub(super) index: usize,
}

pub(super) fn seek_lines<'a, 'b, I, P>(
    lines: I,
    line_count: usize,
    pattern: P,
    pattern_count: usize,
    eof: bool,
) -> Option<Match<I>>
where
    I: Iterator<Item = &'a str> + Clone,
    P: Iterator<Item = &'b str> + Clone,
{
    seek_with_fingerprint(lines, line_count, pattern, pattern_count, eof, fingerprint)
}

fn seek_with_fingerprint<'a, 'b, I, P>(
    lines: I,
    line_count: usize,
    pattern: P,
    pattern_count: usize,
    eof: bool,
    hash_line: impl Fn(&str, u8) -> u64,
) -> Option<Match<I>>
where
    I: Iterator<Item = &'a str> + Clone,
    P: Iterator<Item = &'b str> + Clone,
{
    let max_start = line_count.checked_sub(pattern_count)?;
    if pattern_count == 0 {
        return Some(Match {
            begin: lines.clone(),
            end: lines,
            #[cfg(test)]
            index: 0,
        });
    }
    for mode in 0..4 {
        let mut head = lines.clone();
        let mut last = None;
        if pattern_count <= DIRECT_PATTERN_LINES || max_start == 0 {
            for _index in 0..=max_start {
                if let Some(end) = match_at(head.clone(), pattern.clone(), pattern_count, mode) {
                    let found = Match {
                        begin: head.clone(),
                        end,
                        #[cfg(test)]
                        index: _index,
                    };
                    if !eof {
                        return Some(found);
                    }
                    last = Some(found);
                }
                head.next();
            }
        } else {
            // The common frontier match needs no fingerprint preprocessing.
            if let Some(end) = match_at(head.clone(), pattern.clone(), pattern_count, mode) {
                let found = Match {
                    begin: head.clone(),
                    end,
                    #[cfg(test)]
                    index: 0,
                };
                if !eof {
                    return Some(found);
                }
                last = Some(found);
            }
            let mut pattern_hash = 0u64;
            let mut window_hash = 0u64;
            let mut power = 1u64;
            let mut tail = head.clone();
            for (index, expected) in pattern.clone().enumerate() {
                pattern_hash = pattern_hash
                    .wrapping_mul(WINDOW_BASE)
                    .wrapping_add(hash_line(expected, mode));
                window_hash = window_hash
                    .wrapping_mul(WINDOW_BASE)
                    .wrapping_add(hash_line(tail.next()?, mode));
                if index + 1 < pattern_count {
                    power = power.wrapping_mul(WINDOW_BASE);
                }
            }
            for _index in 1..=max_start {
                let removed = hash_line(head.next()?, mode);
                let added = hash_line(tail.next()?, mode);
                window_hash = window_hash
                    .wrapping_sub(removed.wrapping_mul(power))
                    .wrapping_mul(WINDOW_BASE)
                    .wrapping_add(added);
                if window_hash == pattern_hash {
                    if let Some(end) = match_at(head.clone(), pattern.clone(), pattern_count, mode)
                    {
                        let found = Match {
                            begin: head.clone(),
                            end,
                            #[cfg(test)]
                            index: _index,
                        };
                        if !eof {
                            return Some(found);
                        }
                        last = Some(found);
                    }
                }
            }
        }
        if last.is_some() {
            return last;
        }
    }
    None
}

fn match_at<'a, 'b, I, P>(mut lines: I, pattern: P, count: usize, mode: u8) -> Option<I>
where
    I: Iterator<Item = &'a str>,
    P: Iterator<Item = &'b str>,
{
    for expected in pattern.take(count) {
        if !matches(lines.next()?, expected, mode) {
            return None;
        }
    }
    Some(lines)
}

fn matches(left: &str, right: &str, mode: u8) -> bool {
    match mode {
        0 => left == right,
        1 => left.trim_end() == right.trim_end(),
        2 => left.trim() == right.trim(),
        _ => left
            .trim()
            .chars()
            .map(normalize_char)
            .eq(right.trim().chars().map(normalize_char)),
    }
}

fn fingerprint(line: &str, mode: u8) -> u64 {
    let line = match mode {
        0 => line,
        1 => line.trim_end(),
        _ => line.trim(),
    };
    let mut hash = 0xcbf2_9ce4_8422_2325u64;
    if mode == 3 {
        for value in line.chars().map(normalize_char) {
            hash = (hash ^ u64::from(u32::from(value))).wrapping_mul(0x100_0000_01b3);
        }
    } else {
        for byte in line.bytes() {
            hash = (hash ^ u64::from(byte)).wrapping_mul(0x100_0000_01b3);
        }
    }
    hash
}

#[cfg(test)]
fn seek_sequence(lines: &[String], pattern: &[String], start: usize, eof: bool) -> Option<usize> {
    if start > lines.len() {
        return if pattern.is_empty() {
            Some(lines.len())
        } else {
            None
        };
    }
    seek_lines(
        lines[start..].iter().map(String::as_str),
        lines.len() - start,
        pattern.iter().map(String::as_str),
        pattern.len(),
        eof,
    )
    .map(|found| start + found.index)
}

fn normalize_char(ch: char) -> char {
    match ch {
        '\u{00a0}' | '\u{2000}'..='\u{200a}' | '\u{202f}' | '\u{205f}' | '\u{3000}' => ' ',
        '\u{2010}' | '\u{2011}' | '\u{2012}' | '\u{2013}' | '\u{2014}' | '\u{2212}' => '-',
        '\u{2018}' | '\u{2019}' | '\u{201b}' | '\u{2032}' => '\'',
        '\u{201c}' | '\u{201d}' | '\u{201f}' | '\u{2033}' => '"',
        _ => ch,
    }
}

#[cfg(test)]
mod tests {
    use super::seek_sequence;

    fn strings(values: &[&str]) -> Vec<String> {
        values.iter().map(|value| (*value).to_string()).collect()
    }

    #[test]
    fn matches_exact_sequence() {
        let lines = strings(&["alpha", "beta", "gamma"]);
        let pattern = strings(&["beta", "gamma"]);

        assert_eq!(seek_sequence(&lines, &pattern, 0, false), Some(1));
    }

    #[test]
    fn matches_ignoring_trailing_whitespace() {
        let lines = strings(&["alpha  ", "beta\t"]);
        let pattern = strings(&["alpha", "beta"]);

        assert_eq!(seek_sequence(&lines, &pattern, 0, false), Some(0));
    }

    #[test]
    fn matches_after_full_trim() {
        let lines = strings(&["  alpha  ", "\tbeta\t", "omega"]);
        let pattern = strings(&["alpha", "beta"]);

        assert_eq!(seek_sequence(&lines, &pattern, 0, false), Some(0));
    }

    #[test]
    fn matches_after_unicode_normalization() {
        let lines = strings(&["alpha — “beta\u{00a0}gamma”"]);
        let pattern = strings(&["alpha - \"beta gamma\""]);

        assert_eq!(seek_sequence(&lines, &pattern, 0, false), Some(0));
    }

    #[test]
    fn prefers_match_nearest_eof() {
        let lines = strings(&["match", "middle", "match", "tail"]);
        let pattern = strings(&["match"]);

        assert_eq!(seek_sequence(&lines, &pattern, 0, true), Some(2));
    }

    #[test]
    fn returns_none_when_pattern_is_longer_than_lines() {
        let lines = strings(&["alpha"]);
        let pattern = strings(&["alpha", "beta"]);

        assert_eq!(seek_sequence(&lines, &pattern, 0, false), None);
    }

    #[test]
    fn returns_clamped_start_for_empty_pattern() {
        let lines = strings(&["alpha", "beta"]);
        let pattern = strings(&[]);

        assert_eq!(seek_sequence(&lines, &pattern, 99, false), Some(2));
    }

    #[test]
    fn returns_none_when_start_is_past_last_possible_match() {
        let lines = strings(&["alpha", "beta", "gamma"]);
        let pattern = strings(&["beta", "gamma"]);

        assert_eq!(seek_sequence(&lines, &pattern, 2, false), None);
    }
    fn reference(lines: &[String], pattern: &[String], start: usize, eof: bool) -> Option<usize> {
        if pattern.is_empty() {
            return Some(start.min(lines.len()));
        }
        let max = lines.len().checked_sub(pattern.len())?;
        if start > max {
            return None;
        }
        for mode in 0..4 {
            let mut found = None;
            for index in start..=max {
                if lines[index..]
                    .iter()
                    .zip(pattern)
                    .all(|(left, right)| super::matches(left, right, mode))
                {
                    if !eof {
                        return Some(index);
                    }
                    found = Some(index);
                }
            }
            if found.is_some() {
                return found;
            }
        }
        None
    }

    #[test]
    fn rolling_search_matches_reference_with_global_mode_priority() {
        let alphabet = ["a", "a ", " a", "b", "—", "-", "", "  "];
        let mut random = 17u64;
        let mut sample = |max: usize| {
            random = random.wrapping_mul(6364136223846793005).wrapping_add(1);
            (random >> 32) as usize % max
        };
        for case in 0..400 {
            let length = 10 + sample(80);
            let count = sample(18);
            let mut lines = (0..length)
                .map(|_| alphabet[sample(alphabet.len())].to_string())
                .collect::<Vec<_>>();
            let pattern = (0..count)
                .map(|_| alphabet[sample(alphabet.len())].to_string())
                .collect::<Vec<_>>();
            if count <= length && case % 3 == 0 {
                let at = sample(length - count + 1);
                lines[at..at + count].clone_from_slice(&pattern);
            }
            let start = sample(length + 2);
            for eof in [false, true] {
                assert_eq!(
                    seek_sequence(&lines, &pattern, start, eof),
                    reference(&lines, &pattern, start, eof),
                    "case={case} start={start} eof={eof}"
                );
            }
        }
        let lines = strings(&["needle ", "padding", "needle"]);
        assert_eq!(
            seek_sequence(&lines, &strings(&["needle"]), 0, false),
            Some(2)
        );
        let mut lines = vec!["a ".to_string(); 20];
        lines[12..].fill("a".to_string());
        assert_eq!(
            seek_sequence(&lines, &vec!["a".to_string(); 8], 0, false),
            Some(12)
        );
    }

    #[test]
    fn fingerprints_are_only_filters_even_when_every_hash_collides() {
        let mut lines = vec!["a".to_string(); 70];
        lines[50] = "b".to_string();
        let mut pattern = vec!["a".to_string(); 12];
        pattern[11] = "b".to_string();
        let found = super::seek_with_fingerprint(
            lines.iter().map(String::as_str),
            lines.len(),
            pattern.iter().map(String::as_str),
            pattern.len(),
            false,
            |_, _| 0,
        )
        .unwrap();
        assert_eq!(found.index, 39);
        pattern[11] = "c".to_string();
        assert!(
            super::seek_with_fingerprint(
                lines.iter().map(String::as_str),
                lines.len(),
                pattern.iter().map(String::as_str),
                pattern.len(),
                false,
                |_, _| 0
            )
            .is_none()
        );
    }

    #[test]
    fn missing_repeated_prefix_does_linear_iterator_work() {
        use std::{cell::Cell, rc::Rc};
        #[derive(Clone)]
        struct Counted<'a> {
            lines: std::slice::Iter<'a, String>,
            reads: Rc<Cell<usize>>,
        }
        impl<'a> Iterator for Counted<'a> {
            type Item = &'a str;
            fn next(&mut self) -> Option<Self::Item> {
                let line = self.lines.next()?;
                self.reads.set(self.reads.get() + 1);
                Some(line)
            }
        }
        for (source_count, pattern_count) in [(2048, 256), (4096, 512), (8192, 1024)] {
            let source = vec!["a".to_string(); source_count];
            let mut pattern = vec!["a".to_string(); pattern_count];
            pattern[pattern_count - 1] = "b".to_string();
            let reads = Rc::new(Cell::new(0));
            let lines = Counted {
                lines: source.iter(),
                reads: reads.clone(),
            };
            assert!(
                super::seek_lines(
                    lines,
                    source_count,
                    pattern.iter().map(String::as_str),
                    pattern_count,
                    false
                )
                .is_none()
            );
            assert!(
                reads.get() <= 12 * source_count,
                "N={source_count} M={pattern_count} reads={}",
                reads.get()
            );
        }
    }
}
