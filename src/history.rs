use std::collections::VecDeque;

use crate::buffer::BufferData;

pub const MAX_UNDO: usize = 100;

#[derive(Clone)]
pub struct Snapshot {
    pub buf: BufferData,
    pub cursor_row: usize,
    pub cursor_col: usize,
    pub has_anchor: bool,
    pub anchor_row: usize,
    pub anchor_col: usize,
}

pub struct UndoHistory {
    stack: VecDeque<Snapshot>,
}

impl UndoHistory {
    pub fn new() -> Self {
        Self {
            stack: VecDeque::with_capacity(MAX_UNDO),
        }
    }

    pub fn push(&mut self, snap: Snapshot) {
        if self.stack.len() == MAX_UNDO {
            self.stack.pop_front();
        }
        self.stack.push_back(snap);
    }

    pub fn pop(&mut self) -> Option<Snapshot> {
        self.stack.pop_back()
    }
}
