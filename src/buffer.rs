use std::fs;
use std::io;
use unicode_width::UnicodeWidthChar;

#[derive(Clone)]
pub struct BufferData {
    pub lines: Vec<String>,
}

impl BufferData {
    pub fn new() -> Self {
        Self {
            lines: vec![String::new()],
        }
    }

    pub fn from_file(path: &str) -> io::Result<Self> {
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

    pub fn from_text(content: &str) -> Self {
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
        Self { lines }
    }

    pub fn char_len(&self, row: usize) -> usize {
        self.lines.get(row).map_or(0, |s| s.chars().count())
    }

    pub fn char_to_byte_idx(&self, row: usize, char_idx: usize) -> usize {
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

    pub fn prefix_display_width(&self, row: usize, char_count: usize) -> usize {
        let Some(line) = self.lines.get(row) else {
            return 0;
        };
        line.chars()
            .take(char_count)
            .map(char_display_width)
            .sum()
    }
}

pub fn char_display_width(c: char) -> usize {
    if c == '\t' || c.is_control() {
        return 1;
    }
    c.width().filter(|&w| w > 0).unwrap_or(1)
}

pub fn calc_gutter_width(line_count: usize) -> usize {
    let mut digits = 1usize;
    let mut n = line_count.max(1);
    while n >= 10 {
        n /= 10;
        digits += 1;
    }
    digits.max(4) + 1
}
