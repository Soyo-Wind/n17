#! /bin/env python3
import curses
import sys


def clamp(val, low, high):
    return max(low, min(high, val))


class MiniEditor:
    def __init__(self, filename=None):
        self.filename = filename
        self.lines = self._load_file(filename)
        self.mode = "CMD"  # "CMD" or "INS"
        self.cy = 0  # カーソル行
        self.cx = 0  # カーソル列
        self.anchor = None  # 範囲選択の開始点 (y, x) または None
        self.clipboard = ""
        self.status_msg = "i: INS | Esc: CMD | Arrows: Move | v: Select | c/x/p: Copy/Del/Paste | Ctrl+S: Save | Ctrl+Q: Quit"

    def _load_file(self, filename):
        if not filename:
            return [""]
        try:
            with open(filename, "r", encoding="utf-8") as f:
                content = f.read().splitlines()
                return content if content else [""]
        except FileNotFoundError:
            return [""]

    def save_file(self):
        if not self.filename:
            self.status_msg = "ファイル名が指定されていません（起動時に `python editor.py memo.txt` のように指定）"
            return
        with open(self.filename, "w", encoding="utf-8") as f:
            f.write("\n".join(self.lines) + ("\n" if self.lines else ""))
        self.status_msg = f"保存しました: {self.filename}"

    def _clamp_cursor(self):
        self.cy = clamp(self.cy, 0, len(self.lines) - 1)
        self.cx = clamp(self.cx, 0, len(self.lines[self.cy]))

    def move_cursor(self, dy, dx):
        if dy != 0:
            self.cy = clamp(self.cy + dy, 0, len(self.lines) - 1)
            self.cx = clamp(self.cx, 0, len(self.lines[self.cy]))
        elif dx != 0:
            if dx < 0:
                if self.cx > 0:
                    self.cx -= 1
                elif self.cy > 0:
                    self.cy -= 1
                    self.cx = len(self.lines[self.cy])
            elif dx > 0:
                if self.cx < len(self.lines[self.cy]):
                    self.cx += 1
                elif self.cy < len(self.lines) - 1:
                    self.cy += 1
                    self.cx = 0

    def toggle_selection(self):
        if self.anchor is None:
            self.anchor = (self.cy, self.cx)
            self.status_msg = f"[{self.mode}] 選択開始: ({self.cy + 1}, {self.cx + 1}) — 矢印キーで範囲を指定"
        else:
            self.anchor = None
            self.status_msg = f"[{self.mode}] 選択解除"

    def get_selection_bounds(self):
        """選択範囲があれば ((start_y, start_x), (end_y, end_x)) を正規化して返す"""
        if self.anchor is None:
            return None
        cur = (self.cy, self.cx)
        if self.anchor <= cur:
            return self.anchor, cur
        return cur, self.anchor

    def get_selected_text(self):
        bounds = self.get_selection_bounds()
        if not bounds:
            return ""
        (sy, sx), (ey, ex) = bounds
        if sy == ey:
            return self.lines[sy][sx:ex]
        parts = [self.lines[sy][sx:]]
        for y in range(sy + 1, ey):
            parts.append(self.lines[y])
        parts.append(self.lines[ey][:ex])
        return "\n".join(parts)

    def delete_selection(self):
        bounds = self.get_selection_bounds()
        if not bounds:
            return False
        (sy, sx), (ey, ex) = bounds
        if sy == ey:
            line = self.lines[sy]
            self.lines[sy] = line[:sx] + line[ex:]
        else:
            prefix = self.lines[sy][:sx]
            suffix = self.lines[ey][ex:]
            self.lines[sy : ey + 1] = [prefix + suffix]
        self.cy, self.cx = sy, sx
        self.anchor = None
        self._clamp_cursor()
        return True

    def insert_char(self, ch):
        # 選択中に文字を入力したら選択範囲を置換する挙動
        if self.anchor is not None:
            self.delete_selection()
        line = self.lines[self.cy]
        self.lines[self.cy] = line[: self.cx] + ch + line[self.cx :]
        self.cx += 1

    def insert_newline(self):
        if self.anchor is not None:
            self.delete_selection()
        line = self.lines[self.cy]
        self.lines[self.cy] = line[: self.cx]
        self.lines.insert(self.cy + 1, line[self.cx :])
        self.cy += 1
        self.cx = 0

    def backspace(self):
        if self.delete_selection():
            return
        if self.cx > 0:
            line = self.lines[self.cy]
            self.lines[self.cy] = line[: self.cx - 1] + line[self.cx :]
            self.cx -= 1
        elif self.cy > 0:
            prev_len = len(self.lines[self.cy - 1])
            self.lines[self.cy - 1] += self.lines.pop(self.cy)
            self.cy -= 1
            self.cx = prev_len

    def paste_text(self):
        if not self.clipboard:
            self.status_msg = "クリップボードが空です"
            return
        if self.anchor is not None:
            self.delete_selection()
        paste_lines = self.clipboard.split("\n")
        line = self.lines[self.cy]
        prefix, suffix = line[: self.cx], line[self.cx :]
        if len(paste_lines) == 1:
            self.lines[self.cy] = prefix + paste_lines[0] + suffix
            self.cx += len(paste_lines[0])
        else:
            self.lines[self.cy] = prefix + paste_lines[0]
            middle = paste_lines[1:-1]
            last = paste_lines[-1] + suffix
            for idx, m in enumerate(middle, start=1):
                self.lines.insert(self.cy + idx, m)
            self.lines.insert(self.cy + len(middle) + 1, last)
            self.cy += len(paste_lines) - 1
            self.cx = len(paste_lines[-1])
        self.status_msg = "貼り付けました"

    def handle_key(self, key):
        # 共通ショートカット: Ctrl+Q (17), Ctrl+S (19)
        if key == 17:
            return False
        if key == 19:
            self.save_file()
            return True

        # 矢印キーは両モード共通で移動（選択中なら範囲が伸び縮みする）
        if key == curses.KEY_UP:
            self.move_cursor(-1, 0)
            return True
        if key == curses.KEY_DOWN:
            self.move_cursor(1, 0)
            return True
        if key == curses.KEY_LEFT:
            self.move_cursor(0, -1)
            return True
        if key == curses.KEY_RIGHT:
            self.move_cursor(0, 1)
            return True

        # Esc (27): CMDモードへ復帰し、選択解除
        if key == 27:
            self.mode = "CMD"
            self.anchor = None
            self.status_msg = "[CMD] コマンドモード（選択解除）"
            return True

        # v: どちらのモードでも範囲選択の開始/解除をトグル
        if key == ord("v") and self.mode == "CMD":
            self.toggle_selection()
            return True
        if key == 22 and self.mode == "INS":  # INSモードでは Ctrl+V で選択トグル
            self.toggle_selection()
            return True

        if self.mode == "CMD":
            if key == ord("i"):
                self.mode = "INS"
                self.status_msg = "[INS] インサートモード（文字入力可能 / EscでCMDへ）"
            elif key == ord("q"):
                return False
            elif key == ord("c"):
                if self.anchor is not None:
                    self.clipboard = self.get_selected_text()
                    self.anchor = None
                    self.status_msg = "選択範囲をコピーしました"
                else:
                    self.status_msg = "範囲が選択されていません（v で選択開始）"
            elif key in (ord("x"), curses.KEY_DC):
                if self.delete_selection():
                    self.status_msg = "選択範囲を削除しました"
                else:
                    # 未選択なら現在位置の1文字削除
                    line = self.lines[self.cy]
                    if self.cx < len(line):
                        self.lines[self.cy] = line[: self.cx] + line[self.cx + 1 :]
                    elif self.cy < len(self.lines) - 1:
                        self.lines[self.cy] += self.lines.pop(self.cy + 1)
            elif key == ord("p"):
                self.paste_text()
            else:
                self.status_msg = f"[CMD] 未割り当てキー: {key}（i で入力モードへ）"
            return True

        # --- INS モード ---
        if key in (curses.KEY_BACKSPACE, 127, 8):
            self.backspace()
        elif key in (10, 13, curses.KEY_ENTER):
            self.insert_newline()
        elif 32 <= key <= 126:
            self.insert_char(chr(key))
        return True

    def render(self, stdscr):
        stdscr.erase()
        height, width = stdscr.getmaxyx()
        text_height = max(1, height - 2)
        gutter = max(4, len(str(len(self.lines))) + 2)
        text_width = max(1, width - gutter)

        bounds = self.get_selection_bounds()

        for row in range(text_height):
            if row >= len(self.lines):
                break
            line = self.lines[row]
            line_no = f"{row + 1:>{gutter - 2}}  "
            try:
                stdscr.addstr(row, 0, line_no[:gutter], curses.A_DIM)
            except curses.error:
                pass

            for col in range(min(len(line), text_width)):
                in_sel = False
                if bounds:
                    (sy, sx), (ey, ex) = bounds
                    if (sy, sx) <= (row, col) < (ey, ex):
                        in_sel = True
                attr = curses.A_REVERSE if in_sel else curses.A_NORMAL
                try:
                    stdscr.addch(row, gutter + col, line[col], attr)
                except curses.error:
                    pass

        # ステータス行（モード・カーソル位置・選択状態）
        sel_label = "SEL:ON" if self.anchor is not None else "SEL:OFF"
        mode_label = f" {self.mode} "
        header = f"{mode_label} | {sel_label} | Ln {self.cy + 1}, Col {self.cx + 1}"
        try:
            stdscr.addstr(height - 2, 0, header[: width - 1], curses.A_REVERSE)
            stdscr.addstr(height - 1, 0, self.status_msg[: width - 1])
        except curses.error:
            pass

        # カーソル位置を反映
        cursor_y = clamp(self.cy, 0, text_height - 1)
        cursor_x = clamp(gutter + self.cx, gutter, width - 1)
        try:
            stdscr.move(cursor_y, cursor_x)
        except curses.error:
            pass

        stdscr.refresh()


def main(stdscr, filename):
    curses.curs_set(1)
    stdscr.keypad(True)
    editor = MiniEditor(filename)

    while True:
        editor.render(stdscr)
        key = stdscr.getch()
        if not editor.handle_key(key):
            break


if __name__ == "__main__":
    target = sys.argv[1] if len(sys.argv) > 1 else None
    curses.wrapper(main, target)
