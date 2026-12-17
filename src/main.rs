use std::env;
use std::fs;
use std::io::{self, Stdout, Write};
use std::process::{Command, Stdio};
use std::time::Duration;

use crossterm::event::{self, Event, KeyCode, KeyEvent, KeyEventKind, KeyModifiers};
use crossterm::execute;
use crossterm::terminal::{
    disable_raw_mode, enable_raw_mode, EnterAlternateScreen, LeaveAlternateScreen,
};
use ratatui::backend::CrosstermBackend;
use ratatui::layout::{Constraint, Direction, Layout, Position};
use ratatui::style::{Color, Modifier, Style};
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, Paragraph};
use ratatui::{Frame, Terminal};
use unicode_width::UnicodeWidthChar;

const MAX_UNDO: usize = 100;

#[derive(Clone)]
struct BufferData {
    lines: Vec<String>,
}

impl BufferData {
    fn new() -> Self {
        Self {
            lines: vec![String::new()],
        }
    }

    fn from_file(path: &str) -> io::Result<Self> {
        let content = fs::read_to_string(path)?;
        let mut lines: Vec<String> = content
            .split('\n')
            .map(|l| l.strip_suffix('\r').unwrap_or(l).to_string())
            .collect();
        if content.ends_with('\n') && lines.last().is_some_and(|s| s.is_empty()) {
            lines.pop();
        }
        if lines.is_empty() {
            lines.push(String::new());
        }
        Ok(Self { lines })
    }

    fn char_len(&self, row: usize) -> usize {
        self.lines.get(row).map_or(0, |s| s.chars().count())
    }

    fn char_to_byte_idx(&self, row: usize, char_idx: usize) -> usize {
        let Some(line) = self.lines.get(row) else {
            return 0;
        };
        if char_idx == 0 {
            return 0;
        }
        line.char_indices()
            .nth(char_idx)
            .map_or(line.len(), |(b, _)| b)
    }

    fn prefix_display_width(&self, row: usize, char_count: usize) -> usize {
        let Some(line) = self.lines.get(row) else {
            return 0;
        };
        line.chars()
            .take(char_count)
            .map(char_display_width)
            .sum()
    }
}

fn char_display_width(c: char) -> usize {
    if c == '\t' || c.is_control() {
        return 1;
    }
    c.width().filter(|&w| w > 0).unwrap_or(1)
}

fn calc_gutter_width(line_count: usize) -> usize {
    let mut digits = 1usize;
    let mut n = line_count.max(1);
    while n >= 10 {
        n /= 10;
        digits += 1;
    }
    let num_w = digits.max(4);
    num_w + 1
}

fn build_shell_command(cmd_str: &str) -> Command {
    #[cfg(windows)]
    {
        let mut cmd = Command::new("cmd");
        cmd.args(["/C", cmd_str]);
        cmd
    }
    #[cfg(not(windows))]
    {
        let mut cmd = Command::new("/bin/sh");
        cmd.args(["-c", cmd_str]);
        cmd
    }
}

#[derive(Clone)]
struct Snapshot {
    buf: BufferData,
    cursor_row: usize,
    cursor_col: usize,
    has_anchor: bool,
    anchor_row: usize,
    anchor_col: usize,
}

enum InputMode {
    Normal,
    CommandPrompt(String),
}

struct Editor {
    buf: BufferData,
    filepath: Option<String>,
    is_insert: bool, // false = CMD, true = INS
    cursor_row: usize,
    cursor_col: usize, // UTF-8文字数単位
    has_anchor: bool,
    anchor_row: usize,
    anchor_col: usize, // UTF-8文字数単位
    scroll_row: usize,
    scroll_col: usize, // 表示幅（セル）単位

    clipboard: Option<String>,
    undo_stack: Vec<Snapshot>,
    dirty: bool,
    status: String,
    mode: InputMode,
    should_quit: bool,
}

impl Editor {
    fn new(filepath: Option<String>) -> Self {
        let (buf, status) = match &filepath {
            Some(p) => match BufferData::from_file(p) {
                Ok(b) => (b, format!("Loaded {}", p)),
                Err(e) => (BufferData::new(), format!("Load failed ({}): {}", p, e)),
            },
            None => (BufferData::new(), "Ready.".to_string()),
        };

        Self {
            buf,
            filepath,
            is_insert: false,
            cursor_row: 0,
            cursor_col: 0,
            has_anchor: false,
            anchor_row: 0,
            anchor_col: 0,
            scroll_row: 0,
            scroll_col: 0,
            clipboard: None,
            undo_stack: Vec::new(),
            dirty: false,
            status,
            mode: InputMode::Normal,
            should_quit: false,
        }
    }

    fn set_status(&mut self, msg: impl Into<String>) {
        self.status = msg.into();
    }

    fn clamp_cursor(&mut self) {
        if self.buf.lines.is_empty() {
            self.buf = BufferData::new();
        }
        if self.cursor_row >= self.buf.lines.len() {
            self.cursor_row = self.buf.lines.len() - 1;
        }
        let clen = self.buf.char_len(self.cursor_row);
        if self.cursor_col > clen {
            self.cursor_col = clen;
        }
    }

    fn push_undo(&mut self) {
        if self.undo_stack.len() == MAX_UNDO {
            self.undo_stack.remove(0);
        }
        self.undo_stack.push(Snapshot {
            buf: self.buf.clone(),
            cursor_row: self.cursor_row,
            cursor_col: self.cursor_col,
            has_anchor: self.has_anchor,
            anchor_row: self.anchor_row,
            anchor_col: self.anchor_col,
        });
    }

    fn do_undo(&mut self) {
        let Some(snap) = self.undo_stack.pop() else {
            self.set_status("Nothing to undo.");
            return;
        };
        self.buf = snap.buf;
        self.cursor_row = snap.cursor_row;
        self.cursor_col = snap.cursor_col;
        self.has_anchor = snap.has_anchor;
        self.anchor_row = snap.anchor_row;
        self.anchor_col = snap.anchor_col;
        self.clamp_cursor();
        self.dirty = true;
        self.set_status("Undid last change.");
    }

    fn selection(&self) -> Option<(usize, usize, usize, usize)> {
        if !self.has_anchor {
            return None;
        }
        if self.anchor_row == self.cursor_row && self.anchor_col == self.cursor_col {
            return None;
        }
        if self.anchor_row < self.cursor_row
            || (self.anchor_row == self.cursor_row && self.anchor_col <= self.cursor_col)
        {
            Some((self.anchor_row, self.anchor_col, self.cursor_row, self.cursor_col))
        } else {
            Some((self.cursor_row, self.cursor_col, self.anchor_row, self.anchor_col))
        }
    }

    fn is_selected(&self, r: usize, c: usize) -> bool {
        let Some((r1, c1, r2, c2)) = self.selection() else {
            return false;
        };
        if r < r1 || r > r2 {
            return false;
        }
        if r1 == r2 {
            return c >= c1 && c < c2;
        }
        if r == r1 {
            return c >= c1;
        }
        if r == r2 {
            return c < c2;
        }
        true
    }

    fn extract_text(&self, r1: usize, c1: usize, r2: usize, c2: usize) -> String {
        let mut out = String::new();
        for r in r1..=r2 {
            let line = &self.buf.lines[r];
            let clen = line.chars().count();
            let start_c = if r == r1 { c1.min(clen) } else { 0 };
            let end_c = if r == r2 { c2.min(clen) } else { clen };
            let b_start = self.buf.char_to_byte_idx(r, start_c);
            let b_end = self.buf.char_to_byte_idx(r, end_c);
            if b_end > b_start {
                out.push_str(&line[b_start..b_end]);
            }
            if r < r2 {
                out.push('\n');
            }
        }
        out
    }

    fn target_text(&self) -> (String, usize, usize, usize, usize) {
        if let Some((r1, c1, r2, c2)) = self.selection() {
            let txt = self.extract_text(r1, c1, r2, c2);
            return (txt, r1, c1, r2, c2);
        }
        let r1 = 0usize;
        let c1 = 0usize;
        let r2 = self.buf.lines.len().saturating_sub(1);
        let c2 = self.buf.char_len(r2);
        let txt = self.extract_text(r1, c1, r2, c2);
        (txt, r1, c1, r2, c2)
    }

    fn replace_range(
        &mut self,
        r1: usize,
        mut c1: usize,
        r2: usize,
        mut c2: usize,
        replacement: &str,
    ) {
        let cl1 = self.buf.char_len(r1);
        let cl2 = self.buf.char_len(r2);
        c1 = c1.min(cl1);
        c2 = c2.min(cl2);

        let b1 = self.buf.char_to_byte_idx(r1, c1);
        let b2 = self.buf.char_to_byte_idx(r2, c2);

        let prefix = self.buf.lines[r1][..b1].to_string();
        let suffix = self.buf.lines[r2][b2..].to_string();

        let normalized = replacement.replace("\r\n", "\n");
        let rep_lines: Vec<&str> = normalized.split('\n').collect();
        if rep_lines.len() == 1 {
            let one = format!("{}{}{}", prefix, rep_lines[0], suffix);
            self.cursor_col = prefix.chars().count() + rep_lines[0].chars().count();
            self.cursor_row = r1;
            self.buf.lines[r1] = one;
        } else {
            let first_joined = format!("{}{}", prefix, rep_lines[0]);
            let last_joined = format!("{}{}", rep_lines[rep_lines.len() - 1], suffix);
            let last_col = rep_lines[rep_lines.len() - 1].chars().count();

            self.buf.lines[r1] = first_joined;
            for r in (r1 + 1..=r2).rev() {
                self.buf.lines.remove(r);
            }
            let mut inserted: Vec<String> = rep_lines[1..rep_lines.len() - 1]
                .iter()
                .map(|s| s.to_string())
                .collect();
            inserted.push(last_joined);

            for (offset, s) in inserted.into_iter().enumerate() {
                self.buf.lines.insert(r1 + 1 + offset, s);
            }

            self.cursor_row = r1 + rep_lines.len() - 1;
            self.cursor_col = last_col;
        }

        self.has_anchor = false;
        self.dirty = true;
        self.clamp_cursor();
    }

    fn delete_selection_if_any(&mut self) -> bool {
        let Some((r1, c1, r2, c2)) = self.selection() else {
            return false;
        };
        self.push_undo();
        self.replace_range(r1, c1, r2, c2, "");
        true
    }

    fn move_cursor(&mut self, dr: isize, dc: isize, selecting: bool) {
        if selecting {
            if !self.has_anchor {
                self.has_anchor = true;
                self.anchor_row = self.cursor_row;
                self.anchor_col = self.cursor_col;
            }
        } else {
            self.has_anchor = false;
        }

        if dr != 0 {
            let max_r = self.buf.lines.len().saturating_sub(1) as isize;
            let next_r = (self.cursor_row as isize + dr).clamp(0, max_r) as usize;
            self.cursor_row = next_r;
            let clen = self.buf.char_len(self.cursor_row);
            if self.cursor_col > clen {
                self.cursor_col = clen;
            }
        } else if dc != 0 {
            let clen = self.buf.char_len(self.cursor_row);
            let ncol = self.cursor_col as isize + dc;
            if ncol < 0 {
                if self.cursor_row > 0 {
                    self.cursor_row -= 1;
                    self.cursor_col = self.buf.char_len(self.cursor_row);
                } else {
                    self.cursor_col = 0;
                }
            } else if ncol as usize > clen {
                if self.cursor_row + 1 < self.buf.lines.len() {
                    self.cursor_row += 1;
                    self.cursor_col = 0;
                } else {
                    self.cursor_col = clen;
                }
            } else {
                self.cursor_col = ncol as usize;
            }
        }
    }

    fn insert_char(&mut self, ch: char) {
        if !self.delete_selection_if_any() {
            self.push_undo();
        }
        let b_pos = self.buf.char_to_byte_idx(self.cursor_row, self.cursor_col);
        self.buf.lines[self.cursor_row].insert(b_pos, ch);
        self.cursor_col += 1;
        self.dirty = true;
    }

    fn insert_newline(&mut self) {
        if !self.delete_selection_if_any() {
            self.push_undo();
        }
        let b_pos = self.buf.char_to_byte_idx(self.cursor_row, self.cursor_col);
        let right = self.buf.lines[self.cursor_row][b_pos..].to_string();
        self.buf.lines[self.cursor_row].truncate(b_pos);
        self.buf.lines.insert(self.cursor_row + 1, right);
        self.cursor_row += 1;
        self.cursor_col = 0;
        self.dirty = true;
    }

    fn do_backspace(&mut self) {
        if self.delete_selection_if_any() {
            return;
        }
        if self.cursor_col > 0 {
            self.push_undo();
            let b_start = self.buf.char_to_byte_idx(self.cursor_row, self.cursor_col - 1);
            let b_end = self.buf.char_to_byte_idx(self.cursor_row, self.cursor_col);
            self.buf.lines[self.cursor_row].replace_range(b_start..b_end, "");
            self.cursor_col -= 1;
            self.dirty = true;
        } else if self.cursor_row > 0 {
            self.push_undo();
            let curr = self.buf.lines.remove(self.cursor_row);
            self.cursor_row -= 1;
            let prev_clen = self.buf.char_len(self.cursor_row);
            self.buf.lines[self.cursor_row].push_str(&curr);
            self.cursor_col = prev_clen;
            self.dirty = true;
        }
    }

    fn do_delete_forward(&mut self) {
        if self.delete_selection_if_any() {
            self.set_status("Deleted selection.");
            return;
        }
        let clen = self.buf.char_len(self.cursor_row);
        if self.cursor_col < clen {
            self.push_undo();
            let b_start = self.buf.char_to_byte_idx(self.cursor_row, self.cursor_col);
            let b_end = self.buf.char_to_byte_idx(self.cursor_row, self.cursor_col + 1);
            self.buf.lines[self.cursor_row].replace_range(b_start..b_end, "");
            self.dirty = true;
        } else if self.cursor_row + 1 < self.buf.lines.len() {
            self.push_undo();
            let next = self.buf.lines.remove(self.cursor_row + 1);
            self.buf.lines[self.cursor_row].push_str(&next);
            self.dirty = true;
        }
    }

    fn save_file(&mut self, arg: Option<&str>) -> bool {
        let target = match arg {
            Some(p) if !p.is_empty() => p.to_string(),
            _ => match &self.filepath {
                Some(p) => p.clone(),
                None => {
                    self.set_status("No filename. Use ';save <path>'.");
                    return false;
                }
            },
        };

        let mut content = String::new();
        for line in &self.buf.lines {
            content.push_str(line);
            content.push('\n');
        }

        if let Err(e) = fs::write(&target, content) {
            self.set_status(format!("Save failed: {}", e));
            return false;
        }

        self.filepath = Some(target.clone());
        self.dirty = false;
        self.set_status(format!("Saved to {}", target));
        true
    }

    fn run_external(&mut self, kind: char, cmd_raw: &str) -> bool {
        let cmd_str = cmd_raw.trim();
        if cmd_str.is_empty() {
            self.set_status(format!("Empty command for ;{};", kind));
            return false;
        }

        let (stdin_data, r1, c1, r2, c2) = self.target_text();

        let _ = disable_raw_mode();
        let _ = execute!(io::stdout(), LeaveAlternateScreen);

        let mut child = match build_shell_command(cmd_str)
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
        {
            Ok(c) => c,
            Err(e) => {
                let _ = execute!(io::stdout(), EnterAlternateScreen);
                let _ = enable_raw_mode();
                self.set_status(format!("spawn failed: {}", e));
                return false;
            }
        };

        if let Some(mut child_in) = child.stdin.take() {
            let _ = child_in.write_all(stdin_data.as_bytes());
        }

        let output = child.wait_with_output();

        let _ = execute!(io::stdout(), EnterAlternateScreen);
        let _ = enable_raw_mode();

        let Ok(out) = output else {
            self.set_status(format!(";{0}; failed to wait on child", kind));
            return false;
        };

        let stdout_str = String::from_utf8_lossy(&out.stdout).to_string();
        let stderr_str = String::from_utf8_lossy(&out.stderr).to_string();

        if !out.status.success() {
            let code = out.status.code().unwrap_or(1);
            let combined = if stdout_str.trim().is_empty() {
                stderr_str
            } else {
                stdout_str
            };
            let first_line = combined.lines().next().unwrap_or("error");
            self.set_status(format!(";{}; failed ({}): {}", kind, code, first_line));
            return false;
        }

        if kind == 'x' {
            let first_line = stdout_str.lines().next().unwrap_or("(no output)");
            self.set_status(format!(";x; ok: {}", first_line));
        } else if kind == 'r' {
            self.push_undo();
            let trimmed = stdout_str
                .strip_suffix("\r\n")
                .or_else(|| stdout_str.strip_suffix('\n'))
                .unwrap_or(&stdout_str);
            self.replace_range(r1, c1, r2, c2, trimmed);
            self.set_status(format!(";r; replaced with '{}'", cmd_str));
        }

        true
    }

    fn exec_single(&mut self, raw_cmd: &str) -> i32 {
        let cmd = raw_cmd.trim();
        if cmd.is_empty() {
            return 0;
        }

        if let Some(rest) = cmd.strip_prefix("x;") {
            return if self.run_external('x', rest) { 0 } else { 1 };
        }
        if let Some(rest) = cmd.strip_prefix("r;") {
            return if self.run_external('r', rest) { 0 } else { 1 };
        }

        let (head, arg) = match cmd.find(|c: char| c.is_whitespace()) {
            Some(idx) => (&cmd[..idx], Some(cmd[idx..].trim())),
            None => (cmd, None),
        };

        match head {
            "save" => {
                if self.save_file(arg) {
                    0
                } else {
                    1
                }
            }
            "quit" | "quit!" => {
                if self.dirty && head != "quit!" {
                    self.set_status("Unsaved changes! Use ';quit!' to discard or ';save' first.");
                    1
                } else {
                    2
                }
            }
            "copy" => {
                let Some((r1, c1, r2, c2)) = self.selection() else {
                    self.set_status("Nothing selected to copy.");
                    return 1;
                };
                let extracted = self.extract_text(r1, c1, r2, c2);
                let count = extracted.chars().count();
                self.clipboard = Some(extracted);
                self.set_status(format!("Copied {} chars.", count));
                0
            }
            "paste" => {
                let Some(clip) = self.clipboard.clone() else {
                    self.set_status("Clipboard is empty.");
                    return 1;
                };
                if clip.is_empty() {
                    self.set_status("Clipboard is empty.");
                    return 1;
                }
                if let Some((r1, c1, r2, c2)) = self.selection() {
                    self.push_undo();
                    self.replace_range(r1, c1, r2, c2, &clip);
                } else {
                    self.push_undo();
                    self.replace_range(
                        self.cursor_row,
                        self.cursor_col,
                        self.cursor_row,
                        self.cursor_col,
                        &clip,
                    );
                }
                self.set_status("Pasted.");
                0
            }
            "del" => {
                self.do_delete_forward();
                0
            }
            "undo" => {
                self.do_undo();
                0
            }
            _ => {
                self.set_status(format!("Unknown command: {}", head));
                1
            }
        }
    }

    fn execute_command_line(&mut self, raw: &str) {
        let cmds = split_commands(raw);
        for c in cmds {
            let code = self.exec_single(&c);
            if code == 2 {
                self.should_quit = true;
                break;
            }
        }
    }

    fn handle_key(&mut self, key: KeyEvent) {
        if key.kind != KeyEventKind::Press {
            return;
        }

        if key.modifiers.contains(KeyModifiers::CONTROL) && key.code == KeyCode::Char('c') {
            match self.mode {
                InputMode::CommandPrompt(_) => {
                    self.mode = InputMode::Normal;
                    self.set_status("Command canceled (^C).");
                }
                InputMode::Normal => {
                    self.set_status("Use ';quit' or ';quit!' to exit.");
                }
            }
            return;
        }

        match &mut self.mode {
            InputMode::CommandPrompt(buf) => match key.code {
                KeyCode::Esc => {
                    self.mode = InputMode::Normal;
                    self.set_status("Command canceled.");
                }
                KeyCode::Enter => {
                    let cmd = buf.clone();
                    self.mode = InputMode::Normal;
                    self.execute_command_line(&cmd);
                }
                KeyCode::Backspace => {
                    buf.pop();
                }
                KeyCode::Char(c) => {
                    if !key.modifiers.contains(KeyModifiers::CONTROL)
                        && !key.modifiers.contains(KeyModifiers::ALT)
                    {
                        buf.push(c);
                    }
                }
                _ => {}
            },
            InputMode::Normal => {
                let selecting = key.modifiers.contains(KeyModifiers::SHIFT);
                match key.code {
                    KeyCode::Char(';')
                        if !self.is_insert && !key.modifiers.contains(KeyModifiers::CONTROL) =>
                    {
                        self.mode = InputMode::CommandPrompt(String::new());
                    }
                    KeyCode::Esc => {
                        if self.is_insert {
                            self.is_insert = false;
                            self.set_status("CMD mode");
                        } else {
                            self.has_anchor = false;
                        }
                    }
                    KeyCode::Char('i') if !self.is_insert && !selecting => {
                        self.is_insert = true;
                        self.set_status("INS mode");
                    }
                    KeyCode::Up => self.move_cursor(-1, 0, selecting),
                    KeyCode::Down => self.move_cursor(1, 0, selecting),
                    KeyCode::Left => self.move_cursor(0, -1, selecting),
                    KeyCode::Right => self.move_cursor(0, 1, selecting),
                    KeyCode::Enter if self.is_insert => self.insert_newline(),
                    KeyCode::Backspace if self.is_insert => self.do_backspace(),
                    KeyCode::Delete if self.is_insert => self.do_delete_forward(),
                    KeyCode::Char(c) if self.is_insert => {
                        if !key.modifiers.contains(KeyModifiers::CONTROL)
                            && !key.modifiers.contains(KeyModifiers::ALT)
                        {
                            self.insert_char(c);
                        }
                    }
                    _ => {}
                }
            }
        }
    }

    fn draw(&mut self, frame: &mut Frame) {
        let area = frame.area();
        let h = area.height as usize;
        let w = area.width as usize;
        if h < 3 || w < 4 {
            return;
        }

        let chunks = Layout::default()
            .direction(Direction::Vertical)
            .constraints([
                Constraint::Min(1),
                Constraint::Length(1),
                Constraint::Length(1),
            ])
            .split(area);

        let text_area = chunks[0];
        let status_area = chunks[1];
        let prompt_area = chunks[2];

        let text_h = text_area.height as usize;
        let mut gutter_w = calc_gutter_width(self.buf.lines.len());
        if gutter_w >= w.saturating_sub(1) {
            gutter_w = w.saturating_sub(2).max(1);
        }
        let num_field_w = gutter_w.saturating_sub(1).max(1);
        let body_w = w.saturating_sub(gutter_w).max(1);

        if self.cursor_row < self.scroll_row {
            self.scroll_row = self.cursor_row;
        }
        if self.cursor_row >= self.scroll_row + text_h {
            self.scroll_row = self.cursor_row + 1 - text_h;
        }

        let cur_vis_col = self.buf.prefix_display_width(self.cursor_row, self.cursor_col);
        if cur_vis_col < self.scroll_col {
            self.scroll_col = cur_vis_col;
        }
        if cur_vis_col >= self.scroll_col + body_w {
            self.scroll_col = cur_vis_col + 1 - body_w;
        }

        let mut lines: Vec<Line<'static>> = Vec::with_capacity(text_h);
        for vr in 0..text_h {
            let dr = self.scroll_row + vr;
            if dr >= self.buf.lines.len() {
                lines.push(Line::from(vec![Span::styled(
                    format!("{:>width$} ", "~", width = num_field_w),
                    Style::default().fg(Color::DarkGray),
                )]));
                continue;
            }

            let mut spans: Vec<Span<'static>> = Vec::new();
            spans.push(Span::styled(
                format!("{:>width$} ", dr + 1, width = num_field_w),
                Style::default().fg(Color::DarkGray),
            ));

            let line = &self.buf.lines[dr];
            let mut cell_x = 0usize;
            let mut drawn_cells = 0usize;

            for (char_idx, ch) in line.chars().enumerate() {
                if drawn_cells >= body_w {
                    break;
                }
                let cw = char_display_width(ch);
                let char_start_cell = cell_x;
                let char_end_cell = cell_x + cw;
                cell_x = char_end_cell;

                if char_end_cell <= self.scroll_col {
                    continue;
                }
                if drawn_cells + cw > body_w {
                    break;
                }

                let selected = self.is_selected(dr, char_idx);
                let mut style = Style::default();
                if selected {
                    style = style.add_modifier(Modifier::REVERSED);
                }

                if char_start_cell < self.scroll_col {
                    spans.push(Span::styled(" ".to_string(), style));
                    drawn_cells += 1;
                    continue;
                }

                let glyph = if ch.is_control() {
                    '?'.to_string()
                } else {
                    ch.to_string()
                };
                spans.push(Span::styled(glyph, style));
                drawn_cells += cw;
            }

            lines.push(Line::from(spans));
        }

        frame.render_widget(Paragraph::new(lines).block(Block::default()), text_area);

        let mode_str = if self.is_insert { "INS" } else { "CMD" };
        let path_str = self.filepath.as_deref().unwrap_or("[No Name]");
        let dirty_str = if self.dirty { "*" } else { "" };
        let status_full = format!(
            "[{}] {}{} ({}:{}) | {}",
            mode_str,
            path_str,
            dirty_str,
            self.cursor_row + 1,
            self.cursor_col + 1,
            self.status
        );
        let status_clipped = truncate_to_width(&status_full, w);
        frame.render_widget(
            Paragraph::new(Line::from(Span::styled(
                status_clipped,
                Style::default().add_modifier(Modifier::REVERSED),
            ))),
            status_area,
        );

        match &self.mode {
            InputMode::CommandPrompt(cmd_buf) => {
                let prompt_line = format!(";{}", cmd_buf);
                let prompt_clipped = truncate_to_width(&prompt_line, w);
                frame.render_widget(Paragraph::new(prompt_clipped), prompt_area);

                let cur_x = prompt_line
                    .chars()
                    .map(char_display_width)
                    .sum::<usize>()
                    .min(w.saturating_sub(1)) as u16;
                frame.set_cursor_position(Position::new(prompt_area.x + cur_x, prompt_area.y));
            }
            InputMode::Normal => {
                let sy = (self.cursor_row.saturating_sub(self.scroll_row))
                    .min(text_h.saturating_sub(1)) as u16;
                let sx = (gutter_w + cur_vis_col.saturating_sub(self.scroll_col))
                    .min(w.saturating_sub(1)) as u16;
                frame.set_cursor_position(Position::new(text_area.x + sx, text_area.y + sy));
            }
        }
    }
}

fn truncate_to_width(s: &str, max_w: usize) -> String {
    let mut out = String::new();
    let mut used = 0usize;
    for ch in s.chars() {
        let cw = char_display_width(ch);
        if used + cw > max_w {
            break;
        }
        out.push(ch);
        used += cw;
    }
    while used < max_w {
        out.push(' ');
        used += 1;
    }
    out
}

fn trim_ws(s: &str) -> &str {
    s.trim()
}

fn starts_with_cmd_head(s: &str) -> bool {
    let trimmed = trim_ws(s);
    let heads = ["save", "quit!", "quit", "copy", "paste", "del", "undo", "x;", "r;"];
    for h in heads {
        if let Some(rest) = trimmed.strip_prefix(h) {
            match rest.chars().next() {
                None => return true,
                Some(c) if c.is_whitespace() || c == ';' => return true,
                _ => {}
            }
        }
    }
    false
}

fn split_commands(raw: &str) -> Vec<String> {
    let mut cmds = Vec::new();
    let mut buf = String::new();
    let mut in_s = false;
    let mut in_d = false;
    let mut esc = false;

    let chars: Vec<char> = raw.chars().collect();
    for (i, &c) in chars.iter().enumerate() {
        if esc {
            buf.push(c);
            esc = false;
            continue;
        }
        if c == '\\' {
            buf.push(c);
            esc = true;
            continue;
        }
        if c == '\'' && !in_d {
            in_s = !in_s;
            buf.push(c);
            continue;
        }
        if c == '"' && !in_s {
            in_d = !in_d;
            buf.push(c);
            continue;
        }
        if c == ';' && !in_s && !in_d {
            let trimmed = trim_ws(&buf);
            let rest_str: String = chars[i + 1..].iter().collect();
            if (trimmed.starts_with("x;") || trimmed.starts_with("r;"))
                && !starts_with_cmd_head(&rest_str)
            {
                buf.push(c);
                continue;
            }
            if !trimmed.is_empty() {
                cmds.push(trimmed.to_string());
            }
            buf.clear();
            continue;
        }
        buf.push(c);
    }

    let trimmed = trim_ws(&buf);
    if !trimmed.is_empty() {
        cmds.push(trimmed.to_string());
    }
    cmds
}

fn run_app(
    terminal: &mut Terminal<CrosstermBackend<Stdout>>,
    filepath: Option<String>,
) -> io::Result<()> {
    let mut editor = Editor::new(filepath);

    loop {
        terminal.draw(|f| editor.draw(f))?;

        if editor.should_quit {
            break;
        }

        if event::poll(Duration::from_millis(250))? {
            if let Event::Key(key) = event::read()? {
                editor.handle_key(key);
            }
        }
    }
    Ok(())
}

fn main() -> io::Result<()> {
    let filepath = env::args().nth(1);

    enable_raw_mode()?;
    let mut stdout = io::stdout();
    execute!(stdout, EnterAlternateScreen)?;
    let backend = CrosstermBackend::new(stdout);
    let mut terminal = Terminal::new(backend)?;

    let res = run_app(&mut terminal, filepath);

    let _ = disable_raw_mode();
    let _ = execute!(terminal.backend_mut(), LeaveAlternateScreen);
    let _ = terminal.show_cursor();

    res
}
