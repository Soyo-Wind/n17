use crate::buffer::BufferData;
use crate::history::{Snapshot, UndoHistory};

pub enum InputMode {
    Normal,
    CommandPrompt(String),
}

pub struct Editor {
    pub buf: BufferData,
    pub filepath: Option<String>,
    pub is_edit: bool,
    pub cursor_row: usize,
    pub cursor_col: usize,
    pub has_anchor: bool,
    pub anchor_row: usize,
    pub anchor_col: usize,
    pub scroll_row: usize,
    pub scroll_col: usize,
    pub clipboard: Option<String>,
    pub undo: UndoHistory,
    pub dirty: bool,
    pub status: String,
    pub mode: InputMode,
    pub should_quit: bool,
}

impl Editor {
    pub fn new(filepath: Option<String>) -> Self {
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
            is_edit: false,
            cursor_row: 0,
            cursor_col: 0,
            has_anchor: false,
            anchor_row: 0,
            anchor_col: 0,
            scroll_row: 0,
            scroll_col: 0,
            clipboard: None,
            undo: UndoHistory::new(),
            dirty: false,
            status,
            mode: InputMode::Normal,
            should_quit: false,
        }
    }

    pub fn set_status(&mut self, msg: impl Into<String>) {
        self.status = msg.into();
    }

    pub fn clamp_cursor(&mut self) {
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

    pub fn push_undo(&mut self) {
        self.undo.push(Snapshot {
            buf: self.buf.clone(),
            cursor_row: self.cursor_row,
            cursor_col: self.cursor_col,
            has_anchor: self.has_anchor,
            anchor_row: self.anchor_row,
            anchor_col: self.anchor_col,
        });
    }

    pub fn do_undo(&mut self) {
        let Some(snap) = self.undo.pop() else {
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

    pub fn selection(&self) -> Option<(usize, usize, usize, usize)> {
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

    pub fn is_selected(&self, r: usize, c: usize) -> bool {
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

    pub fn selected_text(&self) -> Option<String> {
        let (r1, c1, r2, c2) = self.selection()?;
        Some(self.extract_text(r1, c1, r2, c2))
    }

    pub fn apply_stdout_to_editor(
        &mut self,
        cmd_str: &str,
        stdout: &str,
        stderr: &str,
        code: i32,
        had_selection: bool,
    ) {
        self.push_undo();

        if had_selection {
            if let Some((r1, c1, r2, c2)) = self.selection() {
                self.replace_range(r1, c1, r2, c2, stdout);
            }
        } else {
            self.buf = BufferData::from_text(stdout);
            self.cursor_row = 0;
            self.cursor_col = 0;
            self.scroll_row = 0;
            self.scroll_col = 0;
            self.has_anchor = false;
            self.dirty = true;
        }

        let err_note = if stderr.trim().is_empty() {
            String::new()
        } else {
            format!(" | stderr: {}", stderr.trim())
        };
        self.set_status(format!("x;{} (exit {}){}", cmd_str, code, err_note));
    }
}
