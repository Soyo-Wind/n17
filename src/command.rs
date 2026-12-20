use std::io::{self, Write};
use std::process::{Command, Stdio};

use crate::editor::Editor;

pub fn build_shell_command(cmd_str: &str) -> Command {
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

pub fn run_shell_stdout(cmd_str: &str, stdin_text: Option<&str>) -> io::Result<(String, String, i32)> {
    let mut cmd = build_shell_command(cmd_str);
    cmd.stdout(Stdio::piped()).stderr(Stdio::piped());
    if stdin_text.is_some() {
        cmd.stdin(Stdio::piped());
    }

    let mut child = cmd.spawn()?;
    if let (Some(input), Some(mut stdin)) = (stdin_text, child.stdin.take()) {
        let _ = stdin.write_all(input.as_bytes());
    }

    let output = child.wait_with_output()?;
    let stdout = String::from_utf8_lossy(&output.stdout).into_owned();
    let stderr = String::from_utf8_lossy(&output.stderr).into_owned();
    let code = output.status.code().unwrap_or(-1);
    Ok((stdout, stderr, code))
}

pub fn execute_command(editor: &mut Editor, raw: &str) {
    let input = raw.trim();
    if input.is_empty() {
        return;
    }

    let Some(cmd_str) = input.strip_prefix("x;").map(str::trim) else {
        editor.set_status(format!("Unknown command: {}", input));
        return;
    };

    if cmd_str.is_empty() {
        editor.set_status("Empty command after x;");
        return;
    }

    let stdin_data = editor.selected_text();
    match run_shell_stdout(cmd_str, stdin_data.as_deref()) {
        Ok((stdout, stderr, code)) => {
            editor.apply_stdout_to_editor(cmd_str, &stdout, &stderr, code, stdin_data.is_some());
        }
        Err(e) => editor.set_status(format!("exec failed: {}", e)),
    }
}
