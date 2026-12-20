use ratatui::layout::{Alignment, Constraint, Direction, Layout, Position, Rect};
use ratatui::style::{Color, Modifier, Style};
use ratatui::text::{Line, Span};
use ratatui::widgets::Paragraph;
use ratatui::Frame;
use unicode_width::UnicodeWidthStr;

use crate::buffer::{calc_gutter_width, char_display_width};
use crate::editor::{Editor, InputMode};

pub fn draw(frame: &mut Frame, editor: &Editor) {
    let areas = Layout::default()
        .direction(Direction::Vertical)
        .constraints([
            Constraint::Length(1),
            Constraint::Min(1),
            Constraint::Length(1),
        ])
        .split(frame.area());

    draw_status(frame, editor, areas[0]);
    draw_editor(frame, editor, areas[1]);
    draw_command(frame, editor, areas[2]);
}

fn format_location(editor: &Editor) -> String {
    let file = editor.filepath.as_deref().unwrap_or("[No Name]");
    let cur = format!("{}:{}", editor.cursor_row + 1, editor.cursor_col + 1);
    if let Some((r1, c1, r2, c2)) = editor.selection() {
        format!(
            "{}  {} [{}:{}..{}:{}]",
            file,
            cur,
            r1 + 1,
            c1 + 1,
            r2 + 1,
            c2 + 1
        )
    } else {
        format!("{}  {}", file, cur)
    }
}

fn draw_status(frame: &mut Frame, editor: &Editor, area: Rect) {
    let mode = if editor.is_edit { "EDIT" } else { "NORM" };
    let dirty = if editor.dirty { "*" } else { "" };
    let left = format!(" {}{} ", mode, dirty);
    let center = "YYYY-MM-DD HH:MM:SS".to_string(); // 必要に応じて chrono/time に置換
    let right = format!(" {} ", format_location(editor));

    let left_w = (left.width() as u16).min(area.width / 3);
    let right_w = (right.width() as u16).min(area.width / 2);

    let cols = Layout::default()
        .direction(Direction::Horizontal)
        .constraints([
            Constraint::Length(left_w),
            Constraint::Min(0),
            Constraint::Length(right_w),
        ])
        .split(area);

    let bar_style = Style::default().bg(Color::DarkGray).fg(Color::White);
    let mode_style = if editor.is_edit {
        Style::default()
            .bg(Color::Green)
            .fg(Color::Black)
            .add_modifier(Modifier::BOLD)
    } else {
        Style::default()
            .bg(Color::Blue)
            .fg(Color::White)
            .add_modifier(Modifier::BOLD)
    };

    frame.render_widget(Paragraph::new(left).style(mode_style), cols[0]);
    frame.render_widget(
        Paragraph::new(center)
            .style(bar_style)
            .alignment(Alignment::Center),
        cols[1],
    );
    frame.render_widget(
        Paragraph::new(right)
            .style(bar_style)
            .alignment(Alignment::Right),
        cols[2],
    );
}

fn draw_editor(frame: &mut Frame, editor: &Editor, area: Rect) {
    let gutter_w = calc_gutter_width(editor.buf.lines.len()) as u16;
    let visible_rows = area.height as usize;

    let mut lines: Vec<Line> = Vec::with_capacity(visible_rows);
    for offset in 0..visible_rows {
        let r = editor.scroll_row + offset;
        if r >= editor.buf.lines.len() {
            lines.push(Line::from(vec![Span::styled(
                format!("{:>width$} ", "~", width = gutter_w as usize - 1),
                Style::default().fg(Color::DarkGray),
            )]));
            continue;
        }

        let gutter = format!("{:>width$} ", r + 1, width = gutter_w as usize - 1);
        let mut spans = vec![Span::styled(gutter, Style::default().fg(Color::DarkGray))];

        let mut disp_x = 0usize;
        for (c, ch) in editor.buf.lines[r].chars().enumerate() {
            let w = char_display_width(ch);
            if disp_x + w > editor.scroll_col {
                let mut style = Style::default();
                if editor.is_selected(r, c) {
                    style = style.bg(Color::LightBlue).fg(Color::Black);
                }
                let text = if ch == '\t' {
                    " ".to_string()
                } else {
                    ch.to_string()
                };
                spans.push(Span::styled(text, style));
            }
            disp_x += w;
        }
        lines.push(Line::from(spans));
    }

    frame.render_widget(Paragraph::new(lines), area);

    if matches!(editor.mode, InputMode::Normal) && editor.is_edit {
        let cur_disp = editor
            .buf
            .prefix_display_width(editor.cursor_row, editor.cursor_col)
            .saturating_sub(editor.scroll_col) as u16;
        let cur_y = area.y + editor.cursor_row.saturating_sub(editor.scroll_row) as u16;
        let cur_x = area.x + gutter_w + cur_disp;
        if cur_x < area.x + area.width && cur_y < area.y + area.height {
            frame.set_cursor_position(Position::new(cur_x, cur_y));
        }
    }
}

fn draw_command(frame: &mut Frame, editor: &Editor, area: Rect) {
    match &editor.mode {
        InputMode::CommandPrompt(cmd) => {
            let line = Line::from(vec![
                Span::styled(
                    ":",
                    Style::default()
                        .fg(Color::Yellow)
                        .add_modifier(Modifier::BOLD),
                ),
                Span::raw(cmd.as_str()),
            ]);
            frame.render_widget(Paragraph::new(line), area);
            let cx = area.x + 1 + cmd.width() as u16;
            frame.set_cursor_position(Position::new(cx.min(area.x + area.width - 1), area.y));
        }
        InputMode::Normal => {
            frame.render_widget(
                Paragraph::new(editor.status.as_str()).style(Style::default().fg(Color::Gray)),
                area,
            );
        }
    }
}
