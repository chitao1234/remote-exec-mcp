use std::collections::VecDeque;
use std::sync::OnceLock;
use std::time::Instant;

use super::{TerminalOutputFilter, TerminalOutputResult};

const WINPTY_OUTPUT_DEBOUNCE_MS: u64 = 150;
const WINPTY_OUTPUT_MAX_HOLD_MS: u64 = 500;
// These are the agent's actual console scrape/revisit bounds, not the requested
// PTY geometry: an application can resize its console window independently.
const REVISIT_ROWS: usize = 3000;
const MAX_CONSOLE_COLUMNS: usize = 2500;
const MAX_CSI_BYTES: usize = 256;

#[derive(Debug, Clone, Default)]
struct Cell {
    glyph: Option<char>,
    continuation: bool,
    width: u8,
}

#[derive(Debug, Default)]
struct Line {
    cells: Vec<Cell>,
    touched: bool,
    closed: bool,
    pending: Option<PendingRow>,
}

#[derive(Debug)]
struct PendingRow {
    first_changed: u64,
    last_changed: u64,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum RendererState {
    Ground,
    Escape,
    EscapeIntermediate,
    Csi,
    CsiDiscard,
    OscString,
    OscEscape,
    IgnoreString,
    IgnoreEscape,
}

#[derive(Debug)]
pub(super) struct WinptyOutputFilter {
    lines: VecDeque<Line>,
    base_row: u64,
    state: RendererState,
    csi_buffer: String,
    current_row: u64,
    current_col: usize,
    open_row: Option<(u64, String)>,
    // Emitted while parsing a large batch, before an old pending row is evicted.
    emitted: String,
    debounce_ms: u64,
    max_hold_ms: u64,
}

impl Default for WinptyOutputFilter {
    fn default() -> Self {
        Self::new(WINPTY_OUTPUT_DEBOUNCE_MS, WINPTY_OUTPUT_MAX_HOLD_MS)
    }
}

impl TerminalOutputFilter for WinptyOutputFilter {
    fn filter_chunk(&mut self, chunk: &str) -> TerminalOutputResult {
        self.filter_chunk_at(chunk, monotonic_ms())
    }

    fn next_flush_delay(&self) -> Option<std::time::Duration> {
        let now = monotonic_ms();
        self.lines
            .iter()
            .filter_map(|line| line.pending.as_ref())
            .map(|pending| {
                let debounce = pending.last_changed.saturating_add(self.debounce_ms);
                let due = if self.max_hold_ms > 0 {
                    debounce.min(pending.first_changed.saturating_add(self.max_hold_ms))
                } else {
                    debounce
                };
                std::time::Duration::from_millis(due.saturating_sub(now))
            })
            .min()
    }

    fn flush_due(&mut self) -> String {
        self.flush_due_at(monotonic_ms())
    }

    fn drain_pending(&mut self) -> String {
        self.state = RendererState::Ground;
        self.csi_buffer.clear();
        self.emit_selected(|line| line.touched || line.pending.is_some());
        self.open_row = None;
        std::mem::take(&mut self.emitted)
    }
}

impl WinptyOutputFilter {
    fn new(debounce_ms: u64, max_hold_ms: u64) -> Self {
        Self {
            lines: VecDeque::new(),
            base_row: 0,
            state: RendererState::Ground,
            csi_buffer: String::new(),
            current_row: 0,
            current_col: 0,
            open_row: None,
            emitted: String::new(),
            debounce_ms,
            max_hold_ms,
        }
    }

    fn filter_chunk_at(&mut self, chunk: &str, now_ms: u64) -> TerminalOutputResult {
        let mut response = String::new();
        for ch in chunk.chars() {
            self.process_char(ch, &mut response);
        }
        TerminalOutputResult {
            output: self.flush_due_at(now_ms),
            response,
        }
    }

    fn flush_due_at(&mut self, now_ms: u64) -> String {
        for line in &mut self.lines {
            if line.touched {
                let pending = line.pending.get_or_insert(PendingRow {
                    first_changed: now_ms,
                    last_changed: now_ms,
                });
                pending.last_changed = now_ms;
                line.touched = false;
            }
        }
        let debounce = self.debounce_ms;
        let hold = self.max_hold_ms;
        self.emit_selected(|line| {
            line.pending.as_ref().is_some_and(|pending| {
                debounce == 0
                    || now_ms.saturating_sub(pending.last_changed) >= debounce
                    || (hold > 0 && now_ms.saturating_sub(pending.first_changed) >= hold)
            })
        });
        std::mem::take(&mut self.emitted)
    }

    fn process_char(&mut self, ch: char, response: &mut String) {
        // CAN/SUB cancel an incomplete sequence instead of becoming parameters.
        if matches!(ch, '\x18' | '\x1a') {
            self.state = RendererState::Ground;
            self.csi_buffer.clear();
            return;
        }
        match self.state {
            RendererState::Ground => {
                if ch == '\x1b' {
                    self.state = RendererState::Escape;
                } else if is_c0_control(ch) {
                    self.emit_control(ch);
                } else {
                    self.emit_printable_char(ch);
                }
            }
            RendererState::Escape => {
                if ch == '[' {
                    self.state = RendererState::Csi;
                    self.csi_buffer.clear();
                } else if ch == ']' {
                    self.state = RendererState::OscString;
                } else if matches!(ch, 'P' | 'X' | '^' | '_') {
                    self.state = RendererState::IgnoreString;
                } else if (' '..='/').contains(&ch) {
                    self.state = RendererState::EscapeIntermediate;
                } else if ch != '\x1b' {
                    self.state = RendererState::Ground;
                }
            }
            RendererState::EscapeIntermediate => {
                if ch == '\x1b' {
                    self.state = RendererState::Escape;
                } else if ('0'..='~').contains(&ch) {
                    self.state = RendererState::Ground;
                }
            }
            RendererState::Csi | RendererState::CsiDiscard => {
                if ch == '\x1b' {
                    self.state = RendererState::Escape;
                    self.csi_buffer.clear();
                } else if ('@'..='~').contains(&ch) {
                    if self.state == RendererState::Csi {
                        self.dispatch_csi(ch, response);
                    }
                    self.state = RendererState::Ground;
                    self.csi_buffer.clear();
                } else if (' '..='?').contains(&ch) && self.state == RendererState::Csi {
                    if self.csi_buffer.len() < MAX_CSI_BYTES {
                        self.csi_buffer.push(ch);
                    } else {
                        self.csi_buffer.clear();
                        self.state = RendererState::CsiDiscard;
                    }
                }
            }
            RendererState::OscString => {
                if ch == '\x07' {
                    self.state = RendererState::Ground;
                } else if ch == '\x1b' {
                    self.state = RendererState::OscEscape;
                }
            }
            RendererState::OscEscape => {
                if ch == '\\' || ch == '\x07' {
                    self.state = RendererState::Ground;
                } else if ch != '\x1b' {
                    self.state = RendererState::OscString;
                }
            }
            RendererState::IgnoreString => {
                if ch == '\x1b' {
                    self.state = RendererState::IgnoreEscape;
                }
            }
            RendererState::IgnoreEscape => {
                if ch == '\\' {
                    self.state = RendererState::Ground;
                } else if ch != '\x1b' {
                    self.state = RendererState::IgnoreString;
                }
            }
        }
    }

    fn emit_control(&mut self, ch: char) {
        match ch {
            '\r' => self.current_col = 0,
            '\n' => {
                if let Some((row, text)) = &mut self.open_row {
                    if *row == self.current_row {
                        text.clear();
                    }
                }
                let row = self.current_row;
                let line = self.ensure_line(row);
                line.closed = true;
                line.touched = true;
                self.current_row = self.current_row.saturating_add(1);
                self.current_col = 0;
            }
            '\t' => {
                let count = 8 - self.current_col % 8;
                for _ in 0..count {
                    self.emit_printable_char(' ');
                }
            }
            '\x08' => self.current_col = self.current_col.saturating_sub(1),
            _ => {}
        }
    }

    fn emit_printable_char(&mut self, ch: char) {
        let width = display_width_for_codepoint(ch as u32).max(1);
        let col = self.current_col;
        if col.saturating_add(width) > MAX_CONSOLE_COLUMNS {
            return;
        }
        let row = self.current_row;
        let line = self.ensure_line(row);
        clear_cells_range(line, col, col + width);
        line.cells
            .resize_with(line.cells.len().max(col + width), Cell::default);
        line.cells[col] = Cell {
            glyph: Some(ch),
            continuation: false,
            width: width as u8,
        };
        for offset in 1..width {
            line.cells[col + offset] = Cell {
                continuation: true,
                ..Cell::default()
            };
        }
        line.touched = true;
        self.current_col += width;
    }

    fn dispatch_csi(&mut self, action: char, response: &mut String) {
        let Some(parsed) = parse_csi_params(
            self.csi_buffer
                .strip_prefix('?')
                .unwrap_or(&self.csi_buffer),
        ) else {
            return;
        };
        let first = parsed.first().copied().filter(|v| *v != 0).unwrap_or(1);
        match action {
            'A' => {
                self.current_row = self
                    .current_row
                    .saturating_sub(first as u64)
                    .max(self.base_row)
            }
            // The agent cannot address more than its console scrape buffer.
            // Ignore impossible coordinates rather than allocating blank history.
            'B' if first <= REVISIT_ROWS => {
                self.current_row = self.current_row.saturating_add(first as u64)
            }
            'C' => {
                self.current_col = self
                    .current_col
                    .saturating_add(first)
                    .min(MAX_CONSOLE_COLUMNS)
            }
            'D' => self.current_col = self.current_col.saturating_sub(first),
            'G' if first <= MAX_CONSOLE_COLUMNS => self.current_col = first - 1,
            'H' | 'f' => {
                let row = first - 1;
                let col = parsed.get(1).copied().filter(|v| *v != 0).unwrap_or(1) - 1;
                if row < REVISIT_ROWS && col < MAX_CONSOLE_COLUMNS {
                    self.current_row = (row as u64).max(self.base_row);
                    self.current_col = col;
                }
            }
            'J' => self.clear_screen(parsed.first().copied().unwrap_or(0)),
            'K' => self.clear_line(parsed.first().copied().unwrap_or(0)),
            'n' => match parsed.first().copied() {
                Some(5) => response.push_str("\x1b[0n"),
                Some(6) => response.push_str("\x1b[1;1R"),
                _ => {}
            },
            _ => {}
        }
    }

    fn clear_line(&mut self, mode: usize) {
        let Some(index) = self
            .current_row
            .checked_sub(self.base_row)
            .and_then(|v| usize::try_from(v).ok())
        else {
            return;
        };
        let Some(line) = self.lines.get_mut(index) else {
            return;
        };
        match mode {
            2 => line.cells.clear(),
            1 => clear_cells_range(line, 0, self.current_col.saturating_add(1)),
            _ => clear_cells_range(line, self.current_col, line.cells.len()),
        }
        line.touched = true;
    }

    fn clear_screen(&mut self, mode: usize) {
        if mode == 2 {
            // Reset starts a new virtual coordinate epoch. Preserve already
            // accepted pending output before releasing the old renderer state.
            self.emit_selected(|line| line.touched || line.pending.is_some());
            self.lines.clear();
            self.base_row = 0;
            self.current_row = 0;
            self.current_col = 0;
            self.open_row = None;
            return;
        }
        self.clear_line(if mode == 1 { 1 } else { 0 });
        for (index, line) in self.lines.iter_mut().enumerate() {
            let row = self.base_row + index as u64;
            if (mode == 0 && row > self.current_row) || (mode == 1 && row < self.current_row) {
                line.cells.clear();
                line.touched = true;
            }
        }
    }

    fn ensure_line(&mut self, row: u64) -> &mut Line {
        if row >= self.base_row.saturating_add(REVISIT_ROWS as u64) {
            let base = row - (REVISIT_ROWS as u64 - 1);
            while self.base_row < base && !self.lines.is_empty() {
                if self.lines[0].touched || self.lines[0].pending.is_some() {
                    self.emit_row(0);
                }
                self.lines.pop_front();
                self.base_row += 1;
            }
            self.base_row = base;
        }
        let index = (row - self.base_row) as usize;
        self.lines
            .resize_with(self.lines.len().max(index + 1), Line::default);
        &mut self.lines[index]
    }

    fn emit_selected(&mut self, select: impl Fn(&Line) -> bool) {
        for index in 0..self.lines.len() {
            if select(&self.lines[index]) {
                self.emit_row(index);
            }
        }
    }

    fn emit_row(&mut self, index: usize) {
        let line = &mut self.lines[index];
        let mut current = String::new();
        for cell in &line.cells {
            if let Some(ch) = cell.glyph {
                current.push(ch);
            }
        }
        current.truncate(current.trim_end_matches(' ').len());
        let row = self.base_row + index as u64;
        if line.closed {
            if let Some((open, text)) = &self.open_row {
                self.emitted.push('\n');
                if *open != row || *text != current {
                    self.emitted.push_str(&current);
                    self.emitted.push('\n');
                }
            } else {
                self.emitted.push_str(&current);
                self.emitted.push('\n');
            }
            self.open_row = None;
        } else if line_has_nonspace_char(&current) {
            if let Some((open, text)) = &mut self.open_row {
                if *open == row {
                    if *text != current {
                        self.emitted.push('\n');
                        self.emitted.push_str(&current);
                        *text = current;
                    }
                } else {
                    self.emitted.push('\n');
                    self.emitted.push_str(&current);
                    self.open_row = Some((row, current));
                }
            } else {
                self.emitted.push_str(&current);
                self.open_row = Some((row, current));
            }
        } else if self.open_row.as_ref().is_some_and(|(open, _)| *open == row) {
            self.emitted.push('\n');
            self.open_row = None;
        }
        line.touched = false;
        line.closed = false;
        line.pending = None;
    }
}

fn monotonic_ms() -> u64 {
    static START: OnceLock<Instant> = OnceLock::new();
    START.get_or_init(Instant::now).elapsed().as_millis() as u64
}

fn is_c0_control(ch: char) -> bool {
    matches!(ch, '\0'..='\x1f' | '\x7f')
}

fn parse_csi_params(raw: &str) -> Option<Vec<usize>> {
    if raw.is_empty() {
        return Some(Vec::new());
    }
    raw.split(';')
        .map(|token| {
            token
                .bytes()
                .try_fold(0u32, |value, byte| {
                    byte.is_ascii_digit().then_some(())?;
                    value.checked_mul(10)?.checked_add(u32::from(byte - b'0'))
                })
                .map(|value| value as usize)
        })
        .collect()
}

fn is_combining_codepoint(codepoint: u32) -> bool {
    (0x0300..=0x036f).contains(&codepoint)
        || (0x1ab0..=0x1aff).contains(&codepoint)
        || (0x1dc0..=0x1dff).contains(&codepoint)
        || (0x20d0..=0x20ff).contains(&codepoint)
        || (0xfe20..=0xfe2f).contains(&codepoint)
}

fn is_wide_codepoint(codepoint: u32) -> bool {
    if codepoint >= 0x1100
        && (codepoint <= 0x115f
            || codepoint == 0x2329
            || codepoint == 0x232a
            || ((0x2e80..=0xa4cf).contains(&codepoint) && codepoint != 0x303f)
            || (0xac00..=0xd7a3).contains(&codepoint)
            || (0xf900..=0xfaff).contains(&codepoint)
            || (0xfe10..=0xfe19).contains(&codepoint)
            || (0xfe30..=0xfe6f).contains(&codepoint)
            || (0xff00..=0xff60).contains(&codepoint)
            || (0xffe0..=0xffe6).contains(&codepoint))
    {
        return true;
    }

    (0x1f300..=0x1faff).contains(&codepoint)
}

fn display_width_for_codepoint(codepoint: u32) -> usize {
    if codepoint == 0 {
        1
    } else if is_combining_codepoint(codepoint) {
        0
    } else if is_wide_codepoint(codepoint) {
        2
    } else {
        1
    }
}

fn line_has_nonspace_char(text: &str) -> bool {
    text.bytes().any(|byte| byte != b' ')
}

fn clear_cells_range(line: &mut Line, start_col: usize, end_col: usize) {
    let mut start = start_col;
    let mut end = end_col.min(line.cells.len());
    if start >= end {
        return;
    }
    while start > 0 && line.cells[start].continuation {
        start -= 1;
    }
    let mut col = start;
    while col < end {
        end = end
            .max(col + usize::from(line.cells[col].width))
            .min(line.cells.len());
        col += 1;
    }
    line.cells[start..end].fill(Cell::default());
}

#[cfg(test)]
mod tests {
    use crate::exec::session::pty_filter::TerminalOutputFilter;

    use super::WinptyOutputFilter;

    #[test]
    fn shared_winpty_rendering_contracts() {
        let fixtures: serde_json::Value = serde_json::from_str(include_str!(
            "../../../../../../tests/contracts/winpty_output_filter.json"
        ))
        .unwrap();
        for case in fixtures["cases"].as_array().unwrap() {
            let input = case["input"].as_str().unwrap();
            for split in (0..=input.len()).filter(|&split| input.is_char_boundary(split)) {
                let mut filter = WinptyOutputFilter::default();
                let mut actual = filter.filter_chunk_at(&input[..split], 1000).output;
                actual.push_str(&filter.filter_chunk_at(&input[split..], 1000).output);
                actual.push_str(&filter.drain_pending());
                assert_eq!(
                    actual,
                    case["expected"].as_str().unwrap(),
                    "{} split={split}",
                    case["name"]
                );
            }
        }
    }

    #[test]
    fn long_batch_releases_history_after_publishing_pending_rows() {
        for debounce in [0, 100] {
            let mut filter = WinptyOutputFilter::new(debounce, 500);
            use std::fmt::Write as _;
            let mut input = String::new();
            for row in 0..super::REVISIT_ROWS * 3 + 7 {
                write!(input, "row-{row}\r\n").unwrap();
            }
            let mut actual = filter.filter_chunk_at(&input, 1000).output;
            actual.push_str(&filter.drain_pending());
            assert_eq!(actual, input.replace("\r\n", "\n"));
            assert_eq!(filter.lines.len(), super::REVISIT_ROWS);
            assert!(
                filter
                    .lines
                    .iter()
                    .map(|line| line.cells.len())
                    .sum::<usize>()
                    < 30000
            );
            assert_eq!(
                filter
                    .filter_chunk_at("\x1b[1A\rnew\x1b[K\r\n", 2000)
                    .output
                    + &filter.drain_pending(),
                "new\n"
            );
        }
    }

    #[test]
    fn long_stream_remains_bounded_and_keeps_output_order() {
        let mut filter = WinptyOutputFilter::new(100, 500);
        let mut actual = String::new();
        let mut expected = String::new();
        for row in 0..super::REVISIT_ROWS * 3 {
            actual.push_str(&filter.filter_chunk_at("x\r\n", row as u64).output);
            expected.push_str("x\n");
            assert!(filter.lines.len() <= super::REVISIT_ROWS);
        }
        actual.push_str(&filter.drain_pending());
        assert_eq!(actual, expected);
    }

    #[test]
    fn overlong_csi_is_discarded_until_its_final_byte() {
        let mut filter = WinptyOutputFilter::default();
        assert_eq!(filter.filter_chunk_at("before\x1b[", 1000).output, "");
        for _ in 0..1000 {
            assert_eq!(filter.filter_chunk_at(&"9".repeat(97), 1000).output, "");
            assert!(filter.csi_buffer.len() <= super::MAX_CSI_BYTES);
        }
        assert_eq!(filter.filter_chunk_at("Gafter\r\n", 1000).output, "");
        assert_eq!(filter.drain_pending(), "beforeafter\n");
        assert!(
            filter
                .lines
                .iter()
                .all(|line| line.cells.len() <= super::MAX_CONSOLE_COLUMNS)
        );
    }

    #[test]
    fn winpty_output_filter_strips_control_sequences() {
        let mut filter = WinptyOutputFilter::default();
        let result = filter.filter_chunk("\x1b[0m\x1b[0Khello\x1b[0K\x1b[?25l\r\n\x1b[0K\x1b[?25h");

        assert_eq!(result.output, "");
        assert_eq!(result.response, "");
        assert_eq!(filter.drain_pending(), "hello\n");
    }

    #[test]
    fn winpty_output_filter_replies_to_device_status_report() {
        let mut filter = WinptyOutputFilter::default();
        let result = filter.filter_chunk("before\x1b[5nafter");

        assert_eq!(result.output, "");
        assert_eq!(result.response, "\x1b[0n");
        assert_eq!(filter.drain_pending(), "beforeafter");
    }

    #[test]
    fn winpty_output_filter_replies_to_cursor_position_report() {
        let mut filter = WinptyOutputFilter::default();
        let result = filter.filter_chunk("before\x1b[6nafter");

        assert_eq!(result.output, "");
        assert_eq!(result.response, "\x1b[1;1R");
        assert_eq!(filter.drain_pending(), "beforeafter");
    }

    #[test]
    fn winpty_output_filter_strips_osc_title_sequences() {
        let mut filter = WinptyOutputFilter::new(0, 0);
        let result = filter.filter_chunk("\x1b]0;C:\\Windows\\system32\\cmd.exe\x07hello \r\n");

        assert_eq!(result.output, "hello\n");
        assert_eq!(result.response, "");
        assert_eq!(filter.drain_pending(), "");
    }

    #[test]
    fn winpty_output_filter_handles_split_escape_sequences() {
        let mut filter = WinptyOutputFilter::new(0, 0);

        assert_eq!(filter.filter_chunk("before\x1b[").output, "before");
        assert_eq!(filter.filter_chunk("0Kafter").output, "\nbeforeafter");
        assert_eq!(filter.drain_pending(), "");
    }

    #[test]
    fn winpty_output_filter_applies_backspace_to_utf8_codepoints() {
        let mut filter = WinptyOutputFilter::new(0, 0);

        assert_eq!(
            filter.filter_chunk("\u{4f60}\u{597d}\x08!\r\n").output,
            "\u{4f60}!\n"
        );
    }

    #[test]
    fn winpty_output_filter_preserves_blank_lines() {
        let mut filter = WinptyOutputFilter::new(0, 0);

        assert_eq!(
            filter.filter_chunk("one\r\n\r\ntwo\r\n").output,
            "one\n\ntwo\n"
        );
        assert_eq!(filter.drain_pending(), "");
    }

    #[test]
    fn winpty_output_filter_keeps_closed_rows_separate() {
        let mut filter = WinptyOutputFilter::new(0, 0);
        let first = "a".repeat(80);
        let input = format!("{first}\r\nsecond\r\n");

        assert_eq!(
            filter.filter_chunk(&input).output,
            format!("{first}\nsecond\n")
        );
        assert_eq!(filter.drain_pending(), "");
    }

    #[test]
    fn winpty_output_filter_debounces_touched_rows() {
        let mut filter = WinptyOutputFilter::new(100, 500);

        assert_eq!(filter.filter_chunk_at("hello", 1000).output, "");
        assert_eq!(filter.flush_due_at(1099), "");
        assert_eq!(filter.flush_due_at(1100), "hello");
        assert_eq!(filter.drain_pending(), "");
    }

    #[test]
    fn winpty_output_filter_debounce_uses_latest_repaint() {
        let mut filter = WinptyOutputFilter::new(100, 500);

        assert_eq!(
            filter
                .filter_chunk_at("prompt>echo hello\x1b[116Ghell\r\no", 1000)
                .output,
            ""
        );
        assert_eq!(filter.flush_due_at(1050), "");
        assert_eq!(
            filter
                .filter_chunk_at("\r\x1b[1Aprompt>echo hello\x1b[0K\r\nhello", 1050)
                .output,
            ""
        );
        assert_eq!(filter.flush_due_at(1149), "");

        assert_eq!(filter.flush_due_at(1150), "prompt>echo hello\nhello");
    }

    #[test]
    fn winpty_output_filter_debounce_drain_flushes_immediately() {
        let mut filter = WinptyOutputFilter::new(1000, 2000);

        assert_eq!(filter.filter_chunk_at("prompt:", 1000).output, "");
        assert_eq!(filter.drain_pending(), "prompt:");
    }

    #[test]
    fn winpty_output_filter_does_not_finalize_partial_rows_on_flush_due() {
        let mut filter = WinptyOutputFilter::default();

        assert_eq!(
            filter
                .filter_chunk_at("prompt>echo hello\x1b[116Ghell\r\no", 1000)
                .output,
            ""
        );
        assert_eq!(filter.flush_due_at(1100), "");
        assert_eq!(
            filter
                .filter_chunk_at("\r\x1b[1Aprompt>echo hello\x1b[0K\r\nhello\r\n", 1150)
                .output,
            ""
        );
        assert_eq!(filter.drain_pending(), "prompt>echo hello\nhello\n");
    }
}
