import curses
import os
import subprocess
import sys

CTRL_C = 3

class Editor:
    def __init__(self, filepath=None):
        self.filepath = filepath
        if filepath and os.path.exists(filepath):
            with open(filepath, "r", encoding="utf-8") as f:
                content = f.read()
            self.lines = content.splitlines() if content else [""]
            if not self.lines:
                self.lines = [""]
        else:
            self.lines = [""]

        self.mode = "CMD"  # "CMD" or "INS"
        self.cursor_row = 0
        self.cursor_col = 0
        self.anchor = None  # (row, col) or None
        self.scroll_row = 0
        self.scroll_col = 0

        self.clipboard = ""
        self.undo_stack = []
        self.dirty = False
        self.status_msg = "Ready. Press 'i' for INS, ';' for command, ^C to return CMD."

    def push_undo(self):
        snapshot = ([line for line in self.lines], self.cursor_row, self.cursor_col, self.anchor)
        self.undo_stack.append(snapshot)
        if len(self.undo_stack) > 100:
            self.undo_stack.pop(0)

    def undo(self):
        if not self.undo_stack:
            self.status_msg = "Nothing to undo."
            return
        self.lines, self.cursor_row, self.cursor_col, self.anchor = self.undo_stack.pop()
        self.clamp_cursor()
        self.dirty = True
        self.status_msg = "Undid last change."

    def clamp_cursor(self):
        if not self.lines:
            self.lines = [""]
        self.cursor_row = max(0, min(self.cursor_row, len(self.lines) - 1))
        self.cursor_col = max(0, min(self.cursor_col, len(self.lines[self.cursor_row])))

    def get_selection_bounds(self):
        if not self.anchor:
            return None
        r1, c1 = self.anchor
        r2, c2 = self.cursor_row, self.cursor_col
        if (r1, c1) == (r2, c2):
            return None
        if (r1, c1) <= (r2, c2):
            return (r1, c1), (r2, c2)
        return (r2, c2), (r1, c1)

    def get_selected_text(self):
        bounds = self.get_selection_bounds()
        if not bounds:
            return ""
        (r1, c1), (r2, c2) = bounds
        if r1 == r2:
            return self.lines[r1][c1:c2]
        parts = [self.lines[r1][c1:]]
        for r in range(r1 + 1, r2):
            parts.append(self.lines[r])
        parts.append(self.lines[r2][:c2])
        return "\n".join(parts)

    def get_target_text_and_range(self):
        """選択範囲があればそれ、なければバッファ全体を返す。"""
        bounds = self.get_selection_bounds()
        if bounds:
            return self.get_selected_text(), bounds
        last_r = len(self.lines) - 1
        last_c = len(self.lines[last_r])
        return "\n".join(self.lines), ((0, 0), (last_r, last_c))

    def replace_range(self, bounds, new_text):
        (r1, c1), (r2, c2) = bounds
        prefix = self.lines[r1][:c1]
        suffix = self.lines[r2][c2:]
        new_lines = new_text.split("\n") if new_text != "" else [""]
        new_lines[0] = prefix + new_lines[0]
        new_lines[-1] = new_lines[-1] + suffix
        self.lines[r1 : r2 + 1] = new_lines
        self.anchor = None
        self.cursor_row = min(r1 + len(new_lines) - 1, len(self.lines) - 1)
        self.cursor_col = min(
            len(suffix) if len(new_lines) == 1 else len(new_lines[-1]),
            len(self.lines[self.cursor_row]),
        )
        self.clamp_cursor()
        self.dirty = True

    def delete_selection(self):
        bounds = self.get_selection_bounds()
        if not bounds:
            return False
        self.push_undo()
        self.replace_range(bounds, "")
        return True

    def move_cursor(self, dr, dc, selecting=False):
        if selecting:
            if self.anchor is None:
                self.anchor = (self.cursor_row, self.cursor_col)
        else:
            self.anchor = None

        if dr != 0:
            self.cursor_row = max(0, min(len(self.lines) - 1, self.cursor_row + dr))
            self.cursor_col = min(self.cursor_col, len(self.lines[self.cursor_row]))
        elif dc != 0:
            new_col = self.cursor_col + dc
            if new_col < 0:
                if self.cursor_row > 0:
                    self.cursor_row -= 1
                    self.cursor_col = len(self.lines[self.cursor_row])
                else:
                    self.cursor_col = 0
            elif new_col > len(self.lines[self.cursor_row]):
                if self.cursor_row < len(self.lines) - 1:
                    self.cursor_row += 1
                    self.cursor_col = 0
                else:
                    self.cursor_col = len(self.lines[self.cursor_row])
            else:
                self.cursor_col = new_col

    def insert_char(self, ch):
        if self.get_selection_bounds():
            self.delete_selection()
        else:
            self.push_undo()
        line = self.lines[self.cursor_row]
        self.lines[self.cursor_row] = line[: self.cursor_col] + ch + line[self.cursor_col :]
        self.cursor_col += 1
        self.dirty = True

    def insert_newline(self):
        if self.get_selection_bounds():
            self.delete_selection()
        else:
            self.push_undo()
        line = self.lines[self.cursor_row]
        left = line[: self.cursor_col]
        right = line[self.cursor_col :]
        self.lines[self.cursor_row] = left
        self.lines.insert(self.cursor_row + 1, right)
        self.cursor_row += 1
        self.cursor_col = 0
        self.dirty = True

    def backspace(self):
        if self.delete_selection():
            return
        if self.cursor_col > 0:
            self.push_undo()
            line = self.lines[self.cursor_row]
            self.lines[self.cursor_row] = line[: self.cursor_col - 1] + line[self.cursor_col :]
            self.cursor_col -= 1
            self.dirty = True
        elif self.cursor_row > 0:
            self.push_undo()
            prev_line = self.lines[self.cursor_row - 1]
            curr_line = self.lines[self.cursor_row]
            self.cursor_col = len(prev_line)
            self.lines[self.cursor_row - 1] = prev_line + curr_line
            del self.lines[self.cursor_row]
            self.cursor_row -= 1
            self.dirty = True

    def prompt_command(self, stdscr):
        h, w = stdscr.getmaxyx()
        buf = ""
        curses.curs_set(1)
        while True:
            stdscr.move(h - 1, 0)
            stdscr.clrtoeol()
            prompt = ";" + buf
            stdscr.addstr(h - 1, 0, prompt[: w - 1])
            stdscr.move(h - 1, min(len(prompt), w - 2))
            stdscr.refresh()

            ch = stdscr.getch()
            if ch == CTRL_C:
                self.status_msg = "Command canceled (^C)."
                return None
            elif ch in (10, 13, curses.KEY_ENTER):
                return buf
            elif ch in (curses.KEY_BACKSPACE, 127, 8):
                buf = buf[:-1]
            elif 32 <= ch <= 126:
                buf += chr(ch)

    def run_external_command(self, stdscr, kind, cmd_str):
        cmd_str = cmd_str.strip()
        if not cmd_str:
            self.status_msg = f"Empty external command for ;{kind};"
            return

        stdin_data, bounds = self.get_target_text_and_range()
        try:
            proc = subprocess.run(
                cmd_str,
                shell=True,
                input=stdin_data,
                text=True,
                capture_output=True,
                timeout=15,
            )
        except Exception as e:
            self.status_msg = f";{kind}; error: {e}"
            return

        if proc.returncode != 0:
            err = (proc.stderr or proc.stdout or "").strip().splitlines()
            first_err = err[0] if err else f"exit code {proc.returncode}"
            self.status_msg = f";{kind}; failed ({proc.returncode}): {first_err}"
            return

        if kind == "x":
            out_lines = (proc.stdout or "").splitlines()
            if out_lines:
                self.show_output_modal(stdscr, f";x; {cmd_str}", out_lines)
            self.status_msg = ";x; finished (exit 0)."
        elif kind == "r":
            self.push_undo()
            stdout_text = proc.stdout or ""
            if stdout_text.endswith("\n"):
                stdout_text = stdout_text[:-1]
            self.replace_range(bounds, stdout_text)
            self.status_msg = f";r; replaced with '{cmd_str}' output."

    def show_output_modal(self, stdscr, title, out_lines):
        h, w = stdscr.getmaxyx()
        win_h = max(5, min(h - 4, len(out_lines) + 4))
        win_w = max(20, min(w - 4, 80))
        top = (h - win_h) // 2
        left = (w - win_w) // 2
        win = curses.newwin(win_h, win_w, top, left)
        win.box()
        win.addstr(0, 2, title[: win_w - 4])
        for idx, line in enumerate(out_lines[: win_h - 3]):
            win.addstr(idx + 1, 2, line[: win_w - 4])
        win.addstr(win_h - 1, 2, "Press any key to close"[: win_w - 4])
        win.refresh()
        win.getch()

    @staticmethod
    def split_commands(raw_cmd):
        """
        ';' でコマンドを分割する。
        - 'x;' / 'r;' プレフィックスの後ろのシェルコマンド内（引用符やパイプ等）の ';' は保持する
          ※ ただし ';x;cmd;save' のように後ろに既知の内部コマンド（save/quit/quit!/copy/paste/del/undo）や
            別の 'x;' / 'r;' が続く場合はそこで分割できるようにする
        - クォート（'...' / "..."）内の ';' は分割しない
        """
        known_heads = ("save", "quit", "quit!", "copy", "paste", "del", "undo", "x;", "r;")
        parts = []
        buf = []
        in_single = False
        in_double = False
        escaped = False
        i = 0
        n = len(raw_cmd)

        while i < n:
            ch = raw_cmd[i]
            if escaped:
                buf.append(ch)
                escaped = False
                i += 1
                continue
            if ch == "\\":
                buf.append(ch)
                escaped = True
                i += 1
                continue
            if ch == "'" and not in_double:
                in_single = not in_single
                buf.append(ch)
                i += 1
                continue
            if ch == '"' and not in_single:
                in_double = not in_double
                buf.append(ch)
                i += 1
                continue

            if ch == ";" and not in_single and not in_double:
                current = "".join(buf).strip()
                # すでに 'x;' または 'r;' で始まっている場合、残りの先頭が既知のコマンドなら分割する
                if current.startswith(("x;", "r;")):
                    rest = raw_cmd[i + 1 :].lstrip()
                    if any(
                        rest == h or rest.startswith(h + " ") or rest.startswith(h + ";")
                        for h in known_heads
                    ):
                        if current:
                            parts.append(current)
                        buf = []
                        i += 1
                        continue
                    buf.append(ch)
                    i += 1
                    continue

                if current:
                    parts.append(current)
                buf = []
                i += 1
                continue

            buf.append(ch)
            i += 1

        tail = "".join(buf).strip()
        if tail:
            parts.append(tail)
        return parts

    def execute_command(self, stdscr, raw_cmd):
        commands = self.split_commands(raw_cmd)
        if not commands:
            return True

        for cmd in commands:
            keep_running, ok = self._execute_single_command(stdscr, cmd)
            if not keep_running:
                return False
            if not ok:
                break
        return True

        parts = cmd.split()
        name = parts[0]
        args = parts[1:]

        if name == "save":
            target = args[0] if args else self.filepath
            if not target:
                self.status_msg = "No filename. Use ';save <path>'."
                return True
            try:
                with open(target, "w", encoding="utf-8") as f:
                    f.write("\n".join(self.lines) + ("\n" if self.lines else ""))
                self.filepath = target
                self.dirty = False
                self.status_msg = f"Saved to {target}"
            except Exception as e:
                self.status_msg = f"Save failed: {e}"
            return True

        if name in ("quit", "quit!"):
            if self.dirty and name != "quit!":
                self.status_msg = "Unsaved changes! Use ';quit!' to discard or ';save' first."
                return True
            return False

        if name == "copy":
            text = self.get_selected_text()
            if not text:
                self.status_msg = "Nothing selected to copy."
            else:
                self.clipboard = text
                self.status_msg = f"Copied {len(text)} chars."
            return True

        if name == "paste":
            if not self.clipboard:
                self.status_msg = "Clipboard is empty."
                return True
            self.push_undo()
            bounds = self.get_selection_bounds()
            if bounds:
                self.replace_range(bounds, self.clipboard)
            else:
                line = self.lines[self.cursor_row]
                paste_lines = self.clipboard.split("\n")
                left = line[: self.cursor_col]
                right = line[self.cursor_col :]
                paste_lines[0] = left + paste_lines[0]
                paste_lines[-1] = paste_lines[-1] + right
                self.lines[self.cursor_row : self.cursor_row + 1] = paste_lines
                self.cursor_row += len(paste_lines) - 1
                self.cursor_col = len(paste_lines[-1]) - len(right)
                self.dirty = True
            self.status_msg = "Pasted."
            return True

        if name == "del":
            if self.get_selection_bounds():
                self.delete_selection()
                self.status_msg = "Deleted selection."
            else:
                self.push_undo()
                line = self.lines[self.cursor_row]
                if self.cursor_col < len(line):
                    self.lines[self.cursor_row] = line[: self.cursor_col] + line[self.cursor_col + 1 :]
                    self.dirty = True
                elif self.cursor_row + 1 < len(self.lines):
                    self.lines[self.cursor_row] = line + self.lines[self.cursor_row + 1]
                    del self.lines[self.cursor_row + 1]
                    self.dirty = True
                self.status_msg = "Deleted."
            return True

        if name == "undo":
            self.undo()
            return True

        self.status_msg = f"Unknown command: ';{cmd}'"
        return True

    def is_selected(self, r, c):
        bounds = self.get_selection_bounds()
        if not bounds:
            return False
        (r1, c1), (r2, c2) = bounds
        if r < r1 or r > r2:
            return False
        if r1 == r2:
            return c1 <= c < c2
        if r == r1:
            return c >= c1
        if r == r2:
            return c < c2
        return True

    def draw(self, stdscr):
        stdscr.erase()
        h, w = stdscr.getmaxyx()
        if h < 4 or w < 10:
            stdscr.addstr(0, 0, "Terminal too small")
            stdscr.refresh()
            return

        text_h = h - 2
        gutter_w = max(4, len(str(len(self.lines))) + 2)
        body_w = max(1, w - gutter_w)

        if self.cursor_row < self.scroll_row:
            self.scroll_row = self.cursor_row
        elif self.cursor_row >= self.scroll_row + text_h:
            self.scroll_row = self.cursor_row - text_h + 1

        if self.cursor_col < self.scroll_col:
            self.scroll_col = self.cursor_col
        elif self.cursor_col >= self.scroll_col + body_w:
            self.scroll_col = self.cursor_col - body_w + 1

        for view_r in range(text_h):
            doc_r = self.scroll_row + view_r
            if doc_r >= len(self.lines):
                stdscr.addstr(view_r, 0, "~".rjust(gutter_w - 1))
                continue
            line_num = f"{doc_r + 1}".rjust(gutter_w - 2) + " "
            stdscr.addstr(view_r, 0, line_num[:gutter_w])

            line = self.lines[doc_r]
            visible = line[self.scroll_col : self.scroll_col + body_w]
            for idx, ch in enumerate(visible):
                doc_c = self.scroll_col + idx
                attr = curses.A_REVERSE if self.is_selected(doc_r, doc_c) else curses.A_NORMAL
                stdscr.addch(view_r, gutter_w + idx, ch, attr)

        mark = "*" if self.dirty else ""
        fname = self.filepath or "[No Name]"
        pos = f"{self.cursor_row + 1}:{self.cursor_col + 1}"
        status = f"[{self.mode}] {fname}{mark} ({pos}) | {self.status_msg}"
        stdscr.addstr(h - 2, 0, status[: w - 1].ljust(w - 1), curses.A_REVERSE)
        stdscr.addstr(h - 1, 0, ""[: w - 1])

        scr_y = self.cursor_row - self.scroll_row
        scr_x = gutter_w + (self.cursor_col - self.scroll_col)
        if 0 <= scr_y < text_h and 0 <= scr_x < w:
            stdscr.move(scr_y, scr_x)
        curses.curs_set(1)
        stdscr.refresh()

    def run(self, stdscr):
        curses.raw()
        stdscr.keypad(True)

        while True:
            self.clamp_cursor()
            self.draw(stdscr)
            ch = stdscr.getch()

            if ch == CTRL_C:
                if self.mode == "INS":
                    self.mode = "CMD"
                    self.status_msg = "Switched to CMD (^C)"
                elif self.anchor is not None:
                    self.anchor = None
                    self.status_msg = "Cleared selection (^C)"
                continue

            arrow_moves = {
                curses.KEY_UP: (-1, 0, False),
                curses.KEY_DOWN: (1, 0, False),
                curses.KEY_LEFT: (0, -1, False),
                curses.KEY_RIGHT: (0, 1, False),
                getattr(curses, "KEY_SR", -999): (-1, 0, True),
                getattr(curses, "KEY_SF", -999): (1, 0, True),
                getattr(curses, "KEY_SLEFT", -999): (0, -1, True),
                getattr(curses, "KEY_SRIGHT", -999): (0, 1, True),
            }
            if ch in arrow_moves:
                dr, dc, sel = arrow_moves[ch]
                self.move_cursor(dr, dc, selecting=sel)
                continue

            if self.mode == "CMD":
                if ch == ord(";"):
                    raw_cmd = self.prompt_command(stdscr)
                    if raw_cmd is not None:
                        keep_running = self.execute_command(stdscr, raw_cmd)
                        if not keep_running:
                            break
                elif ch == ord("i"):
                    self.mode = "INS"
                    self.status_msg = "Switched to INS (^C to return to CMD)"
                else:
                    self.status_msg = "CMD mode: arrows, 'i' for INS, ';' for cmd, ^C to clear sel."

            elif self.mode == "INS":
                if ch in (10, 13, curses.KEY_ENTER):
                    self.insert_newline()
                elif ch in (curses.KEY_BACKSPACE, 127, 8):
                    self.backspace()
                elif 32 <= ch <= 126:
                    self.insert_char(chr(ch))


def main():
    filepath = sys.argv[1] if len(sys.argv) > 1 else None
    editor = Editor(filepath=filepath)
    curses.wrapper(editor.run)


if __name__ == "__main__":
    main()
