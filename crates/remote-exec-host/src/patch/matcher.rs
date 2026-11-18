pub(super) fn seek_lines<'a, 'b>(
    lines: impl Iterator<Item = &'a str> + Clone,
    line_count: usize,
    pattern: impl Iterator<Item = &'b str> + Clone,
    pattern_count: usize,
    start: usize,
    eof: bool,
) -> Option<usize> {
    if pattern_count == 0 {
        return Some(start.min(line_count));
    }
    let max_start = line_count.checked_sub(pattern_count)?;
    let start = start.min(line_count);
    if start > max_start {
        return None;
    }
    for mode in 0..4 {
        let mut scan = lines.clone().skip(start);
        let mut last = None;
        for index in start..=max_start {
            if scan
                .clone()
                .zip(pattern.clone())
                .all(|(left, right)| matches(left, right, mode))
            {
                if !eof {
                    return Some(index);
                }
                last = Some(index);
            }
            scan.next();
        }
        if last.is_some() {
            return last;
        }
    }
    None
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

#[cfg(test)]
fn seek_sequence(lines: &[String], pattern: &[String], start: usize, eof: bool) -> Option<usize> {
    seek_lines(
        lines.iter().map(String::as_str),
        lines.len(),
        pattern.iter().map(String::as_str),
        pattern.len(),
        start,
        eof,
    )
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
}
