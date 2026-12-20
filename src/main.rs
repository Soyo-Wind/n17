mod buffer;
mod command;
mod editor;
mod history;
mod ui;

use std::env;
use std::io::{self, Stdout};
use std::time::Duration;

use crossterm::event::{self, Event, KeyCode, KeyEventKind, KeyModifiers};
use crossterm::execute;
use crossterm::terminal::{
    disable_raw_mode, enable_raw_mode, EnterAlternateScreen, LeaveAlternateScreen,
};
use ratatui::backend::CrosstermBackend;
use ratatui::Terminal;

use crate::editor::{Editor, InputMode};

fn main() -> io::Result<()> {
    let filepath = env::args().nth(1);
    let mut editor = Editor::new(filepath);

    enable_raw_mode()?;
    let mut stdout = io::stdout();
    execute!(stdout, EnterAlternateScreen)?;
    let backend = CrosstermBackend::new(stdout);
    let mut terminal = Terminal::new(backend)?;

    let res = run_loop(&mut terminal, &mut editor);

    disable_raw_mode()?;
    execute!(terminal.backend_mut(), LeaveAlternateScreen)?;
    terminal.show_cursor()?;

    res
}

fn run_loop(terminal: &mut Terminal<CrosstermBackend<Stdout>>, editor: &mut Editor) -> io::Result<()> {
    while !editor.should_quit {
        terminal.draw(|frame| ui::draw(frame, editor))?;

        if event::poll(Duration::from_millis(250))? {
            if let Event::Key(key) = event::read()? {
                if key.kind == KeyEventKind::Press {
                    handle_key(editor, key.code, key.modifiers);
                }
            }
        }
    }
    Ok(())
}

fn handle_key(editor: &mut Editor, code: KeyCode, modifiers: KeyModifiers) {
    match &mut editor.mode {
        InputMode::CommandPrompt(buf) => match code {
            KeyCode::Esc => editor.mode = InputMode::Normal,
            KeyCode::Backspace => {
                buf.pop();
            }
            KeyCode::Char(c) => buf.push(c),
            KeyCode::Enter => {
                let cmd = buf.clone();
                editor.mode = InputMode::Normal;
                command::execute_command(editor, &cmd);
                editor.set_status(format!("Command: {}", cmd));
            }
            _ => {}
        },
        InputMode::Normal => match (code, modifiers) {
            (KeyCode::Char('q'), KeyModifiers::CONTROL) => editor.should_quit = true,
            (KeyCode::Char(':'), _) if !editor.is_edit => {
                editor.mode = InputMode::CommandPrompt(String::new());
            }
            (KeyCode::Char('i'), _) if !editor.is_edit => {
                editor.is_edit = true;
                editor.set_status("EDIT mode");
            }
            (KeyCode::Esc, _) => {
                editor.is_edit = false;
                editor.has_anchor = false;
                editor.set_status("NORM mode");
            }
            _ => {}
        },
    }
}
