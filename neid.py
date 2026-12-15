#! /bin/env python3
import curses
import sys
import unicodedata


def clamp(val, low, high):
    return max(low, min(high, val))


def char_width(ch):
    """ワイド文字（表示幅2セル）なら2、半角（1セル）なら1を返す"""
    if not ch:
        return 0
    if unicodedata.east_asian_width(ch) in ("W", "F"):
        return 2
    return 1


def text_width(text):
    """文字列全体の画面表示セル幅を返す"""
    return sum(char_width(ch) for ch in text)


def index_at_width(line, target_width):
    """表示幅 target_width 以下に収まる最大の文字インデックスを返す"""
    cur_w = 0
    for idx, ch in enumerate(line):
        w = char_width(ch)
        if cur_w + w > target_width:
            return idx
        cur_w += w
    return len(line)


class MiniEditor:
    def __init__(self, filename=None):
        self.filename = filename
        self.lines = self._load_file(filename)
        self.mode = "CMD"  # "CMD" or "INS"
        self.cy = 0  # カーソル行
        self.cx = 0  # カーソル列（文字単位のインデックス）
        self.anchor = None  # 範囲選択の開始点 (y, x)（文字単位）または None
        self.clipboard = ""
        self.status_msg = (
            "i: INS | Esc: CMD | Arrows: Move | v/Ctrl+V: Select | "
            "c/x/p: Copy/Del/Paste | Ctrl+S: Save | Ctrl+Q: Quit"
        )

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
            self.status_msg = (
                "ファイル名が指定されていません（起動時に `python editor.py memo.txt` のように指定）"
            )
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
            self.status_msg = (
                f"[{self.mode}] 選択開始: ({self.cy + 1}, {self.cx + 1}) — 矢印キーで範囲を指定"
            )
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
        # get_wch() は特殊キーを int、通常文字・ワイド文字を str で返す
        if isinstance(key, str):
            code = ord(key) if len(key) == 1 else None

            # 制御文字（Ctrl+Q: 17, Ctrl+S: 19, Ctrl+V: 22, Esc: 27, Enter: 10/13, Backspace: 127/8）
            if code == 17:
                return False
            if code == 19:
                self.save_file()
                return True
            if code == 27:
                self.mode = "CMD"
                self.anchor = None
                self.status_msg = "[CMD] コマンドモード（選択解除）"
                return True

            if self.mode == "CMD":
                if key == "v":
                    self.toggle_selection()
                elif key == "i":
                    self.mode = "INS"
                    self.status_msg = "[INS] インサートモード（日本語・文字入力可能 / EscでCMDへ）"
                elif key == "q":
                    return False
                elif key == "c":
                    if self.anchor is not None:
                        self.clipboard = self.get_selected_text()
                        self.anchor = None
                        self.status_msg = "選択範囲をコピーしました"
                    else:
                        self.status_msg = "範囲が選択されていません（v で選択開始）"
                elif key == "x":
                    if self.delete_selection():
                        self.status_msg = "選択範囲を削除しました"
                    else:
                        line = self.lines[self.cy]
                        if self.cx < len(line):
                            self.lines[self.cy] = line[: self.cx] + line[self.cx + 1 :]
                        elif self.cy < len(self.lines) - 1:
                            self.lines[self.cy] += self.lines.pop(self.cy + 1)
                elif key == "p":
                    self.paste_text()
                else:
                    self.status_msg = f"[CMD] 未割り当てキー: {key!r}（i で入力モードへ）"
                return True

            # --- INS モード（文字列入力） ---
            if code == 22:  # Ctrl+V
                self.toggle_selection()
            elif code in (127, 8):
                self.backspace()
            elif code in (10, 13):
                self.insert_newline()
            elif code is None or code >= 32:
                # 全角文字・ASCII印字可能文字などを挿入
                self.insert_char(key)
            return True

        # --- 特殊キー（int） ---
        if key == curses.KEY_UP:
            self.move_cursor(-1, 0)
        elif key == curses.KEY_DOWN:
            self.move_cursor(1, 0)
        elif key == curses.KEY_LEFT:
            self.move_cursor(0, -1)
        elif key == curses.KEY_RIGHT:
            self.move_cursor(0, 1)
        elif key == curses.KEY_BACKSPACE:
            self.backspace()
        elif key == curses.KEY_ENTER:
            self.insert_newline()
        elif key == curses.KEY_DC:
            if not self.delete_selection():
                line = self.lines[self.cy]
                if self.cx < len(line):
                    self.lines[self.cy] = line[: self.cx] + line[self.cx + 1 :]
                elif self.cy < len(self.lines) - 1:
                    self.lines[self.cy] += self.lines.pop(self.cy + 1)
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

            # 文字ごとの表示幅を累積しながら描画
            disp_col = 0
            for col, ch in enumerate(line):
                w = char_width(ch)
                if disp_col + w > text_width:
                    break
                in_sel = False
                if bounds:
                    (sy, sx), (ey, ex) = bounds
                    if (sy, sx) <= (row, col) < (ey, ex):
                        in_sel = True
                attr = curses.A_REVERSE if in_sel else curses.A_NORMAL
                try:
                    stdscr.addstr(row, gutter + disp_col, ch, attr)
                except curses.error:
                    pass
                disp_col += w

        # ステータス行（モード・カーソル位置・選択状態）
        sel_label = "SEL:ON" if self.anchor is not None else "SEL:OFF"
        mode_label = f" {self.mode} "
        header = f"{mode_label} | {sel_label} | Ln {self.cy + 1}, Col {self.cx + 1}"
        try:
            # ステータス行も全角混じりの可能性を考慮して表示幅で切る
            max_header_idx = index_at_width(header, max(0, width - 1))
            stdscr.addstr(height - 2, 0, header[:max_header_idx], curses.A_REVERSE)

            max_status_idx = index_at_width(self.status_msg, max(0, width - 1))
            stdscr.addstr(height - 1, 0, self.status_msg[:max_status_idx])
        except curses.error:
            pass

        # カーソル位置を「表示セル幅」に変換して反映
        cursor_y = clamp(self.cy, 0, text_height - 1)
        cur_line = self.lines[self.cy] if self.cy < len(self.lines) else ""
        cur_disp_x = text_width_up_to = text_width(cur_line[: self.cx])
        cursor_x = clamp(gutter + cur_disp_x, gutter, max(gutter, width - 1))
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
        key = stdscr.get_wch()
        if not editor.handle_key(key):
            break


if __name__ == "__main__":
    # 日本語ロケールを有効化（環境変数やシステムロケールに合わせる）
    import locale

    locale.setlocale(locale.LC_ALL, "")
    target = sys.argv[1] if len(sys.argv) > 1 else None
    curses.wrapper(main, target)
