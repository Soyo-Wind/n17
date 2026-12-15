#define _XOPEN_SOURCE_EXTENDED
#include <locale.h>
#include <ncurses.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

#define MAX_LINES 4096
#define MAX_LINE_LEN 2048
#define MAX_CLIP_LEN 65536

typedef struct {
    int y;
    int x; // 文字（wchar_t）単位のインデックス
} Pos;

typedef struct {
    char filename[512];
    bool has_filename;
    wchar_t lines[MAX_LINES][MAX_LINE_LEN];
    int line_count;
    bool is_insert; // false = CMD, true = INS
    int cy;
    int cx;         // 文字（wchar_t）単位のカーソル位置
    bool has_anchor;
    Pos anchor;
    wchar_t clipboard[MAX_CLIP_LEN];
    wchar_t status[256];
} Editor;

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int pos_cmp(Pos a, Pos b) {
    if (a.y != b.y) return (a.y < b.y) ? -1 : 1;
    if (a.x != b.x) return (a.x < b.x) ? -1 : 1;
    return 0;
}

static int char_display_width(wchar_t wc) {
    if (wc == L'\t') return 4;
    int w = wcwidth(wc);
    return (w > 0) ? w : 1;
}

/* 行の先頭から idx 文字目までの画面表示幅（セル数）を返す */
static int line_cols_up_to(const wchar_t *line, int idx) {
    int len = (int)wcslen(line);
    if (idx > len) idx = len;
    int cols = 0;
    for (int i = 0; i < idx; i++) {
        cols += char_display_width(line[i]);
    }
    return cols;
}

static void editor_set_status(Editor *ed, const wchar_t *msg) {
    wcsncpy(ed->status, msg, MAX_CLIP_LEN < 256 ? MAX_CLIP_LEN : 255);
    ed->status[255] = L'\0';
}

static void editor_clamp_cursor(Editor *ed) {
    ed->cy = clamp_int(ed->cy, 0, ed->line_count - 1);
    int len = (int)wcslen(ed->lines[ed->cy]);
    ed->cx = clamp_int(ed->cx, 0, len);
}

static void editor_load(Editor *ed, const char *filename) {
    memset(ed, 0, sizeof(*ed));
    ed->line_count = 1;
    ed->lines[0][0] = L'\0';
    editor_set_status(ed, L"i:INS Esc:CMD Arrows:Move v/Ctrl+V:Select c/x/p:Copy/Del/Paste Ctrl+S:Save Ctrl+Q:Quit");

    if (!filename) return;
    snprintf(ed->filename, sizeof(ed->filename), "%s", filename);
    ed->has_filename = true;

    FILE *fp = fopen(filename, "r");
    if (!fp) return;

    ed->line_count = 0;
    char buf[MAX_LINE_LEN * 4];
    while (ed->line_count < MAX_LINES && fgets(buf, sizeof(buf), fp)) {
        size_t n = strlen(buf);
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
            buf[--n] = '\0';
        }
        mbstowcs(ed->lines[ed->line_count], buf, MAX_LINE_LEN);
        ed->lines[ed->line_count][MAX_LINE_LEN - 1] = L'\0';
        ed->line_count++;
    }
    fclose(fp);

    if (ed->line_count == 0) {
        ed->line_count = 1;
        ed->lines[0][0] = L'\0';
    }
}

static void editor_save(Editor *ed) {
    if (!ed->has_filename) {
        editor_set_status(ed, L"ファイル名が指定されていません（引数にファイル名を渡してください）");
        return;
    }
    FILE *fp = fopen(ed->filename, "w");
    if (!fp) {
        editor_set_status(ed, L"ファイルの書き込みに失敗しました");
        return;
    }
    char mb_buf[MAX_LINE_LEN * 4];
    for (int i = 0; i < ed->line_count; i++) {
        wcstombs(mb_buf, ed->lines[i], sizeof(mb_buf));
        fprintf(fp, "%s\n", mb_buf);
    }
    fclose(fp);

    wchar_t msg[300];
    swprintf(msg, 300, L"保存しました: %s", ed->filename);
    editor_set_status(ed, msg);
}

static void editor_get_bounds(const Editor *ed, Pos *start, Pos *end) {
    Pos cur = {ed->cy, ed->cx};
    if (pos_cmp(ed->anchor, cur) <= 0) {
        *start = ed->anchor;
        *end = cur;
    } else {
        *start = cur;
        *end = ed->anchor;
    }
}

static void editor_toggle_selection(Editor *ed) {
    if (!ed->has_anchor) {
        ed->has_anchor = true;
        ed->anchor.y = ed->cy;
        ed->anchor.x = ed->cx;
        editor_set_status(ed, L"選択開始（矢印キーで範囲を指定）");
    } else {
        ed->has_anchor = false;
        editor_set_status(ed, L"選択解除");
    }
}

static void editor_copy_selection(Editor *ed) {
    if (!ed->has_anchor) {
        editor_set_status(ed, L"範囲が選択されていません");
        return;
    }
    Pos s, e;
    editor_get_bounds(ed, &s, &e);
    size_t pos = 0;
    ed->clipboard[0] = L'\0';

    for (int y = s.y; y <= e.y; y++) {
        int len = (int)wcslen(ed->lines[y]);
        int from = (y == s.y) ? clamp_int(s.x, 0, len) : 0;
        int to = (y == e.y) ? clamp_int(e.x, 0, len) : len;
        for (int x = from; x < to && pos + 2 < MAX_CLIP_LEN; x++) {
            ed->clipboard[pos++] = ed->lines[y][x];
        }
        if (y < e.y && pos + 2 < MAX_CLIP_LEN) {
            ed->clipboard[pos++] = L'\n';
        }
    }
    ed->clipboard[pos] = L'\0';
    ed->has_anchor = false;
    editor_set_status(ed, L"選択範囲をコピーしました");
}

static bool editor_delete_selection(Editor *ed) {
    if (!ed->has_anchor) return false;
    Pos s, e;
    editor_get_bounds(ed, &s, &e);

    if (s.y == e.y) {
        wchar_t *line = ed->lines[s.y];
        int len = (int)wcslen(line);
        int sx = clamp_int(s.x, 0, len);
        int ex = clamp_int(e.x, 0, len);
        if (sx > ex) {
            int tmp = sx;
            sx = ex;
            ex = tmp;
        }
        wmemmove(line + sx, line + ex, (size_t)(len - ex + 1));
    } else {
        wchar_t prefix[MAX_LINE_LEN];
        wchar_t suffix[MAX_LINE_LEN];
        wcsncpy(prefix, ed->lines[s.y], (size_t)s.x);
        prefix[s.x] = L'\0';
        wcscpy(suffix, ed->lines[e.y] + e.x);

        wchar_t merged[MAX_LINE_LEN];
        swprintf(merged, MAX_LINE_LEN, L"%ls%ls", prefix, suffix);
        wcscpy(ed->lines[s.y], merged);

        int remove_count = e.y - s.y;
        for (int y = s.y + 1; y + remove_count < ed->line_count; y++) {
            wcscpy(ed->lines[y], ed->lines[y + remove_count]);
        }
        ed->line_count -= remove_count;
    }

    ed->cy = s.y;
    ed->cx = s.x;
    ed->has_anchor = false;
    editor_clamp_cursor(ed);
    return true;
}

static void editor_move(Editor *ed, int dy, int dx) {
    if (dy != 0) {
        ed->cy = clamp_int(ed->cy + dy, 0, ed->line_count - 1);
        ed->cx = clamp_int(ed->cx, 0, (int)wcslen(ed->lines[ed->cy]));
    } else if (dx < 0) {
        if (ed->cx > 0) {
            ed->cx--;
        } else if (ed->cy > 0) {
            ed->cy--;
            ed->cx = (int)wcslen(ed->lines[ed->cy]);
        }
    } else if (dx > 0) {
        int len = (int)wcslen(ed->lines[ed->cy]);
        if (ed->cx < len) {
            ed->cx++;
        } else if (ed->cy < ed->line_count - 1) {
            ed->cy++;
            ed->cx = 0;
        }
    }
}

static void editor_insert_wchar(Editor *ed, wchar_t wc) {
    if (ed->has_anchor) editor_delete_selection(ed);
    wchar_t *line = ed->lines[ed->cy];
    int len = (int)wcslen(line);
    if (len + 1 >= MAX_LINE_LEN) return;
    wmemmove(line + ed->cx + 1, line + ed->cx, (size_t)(len - ed->cx + 1));
    line[ed->cx] = wc;
    ed->cx++;
}

static void editor_insert_newline(Editor *ed) {
    if (ed->has_anchor) editor_delete_selection(ed);
    if (ed->line_count >= MAX_LINES) return;

    wchar_t *line = ed->lines[ed->cy];
    wchar_t tail[MAX_LINE_LEN];
    wcscpy(tail, line + ed->cx);
    line[ed->cx] = L'\0';

    for (int y = ed->line_count; y > ed->cy + 1; y--) {
        wcscpy(ed->lines[y], ed->lines[y - 1]);
    }
    wcscpy(ed->lines[ed->cy + 1], tail);
    ed->line_count++;
    ed->cy++;
    ed->cx = 0;
}

static void editor_backspace(Editor *ed) {
    if (editor_delete_selection(ed)) return;
    if (ed->cx > 0) {
        wchar_t *line = ed->lines[ed->cy];
        int len = (int)wcslen(line);
        wmemmove(line + ed->cx - 1, line + ed->cx, (size_t)(len - ed->cx + 1));
        ed->cx--;
    } else if (ed->cy > 0) {
        int prev_len = (int)wcslen(ed->lines[ed->cy - 1]);
        wchar_t combined[MAX_LINE_LEN];
        swprintf(combined, MAX_LINE_LEN, L"%ls%ls", ed->lines[ed->cy - 1], ed->lines[ed->cy]);
        wcscpy(ed->lines[ed->cy - 1], combined);

        for (int y = ed->cy; y < ed->line_count - 1; y++) {
            wcscpy(ed->lines[y], ed->lines[y + 1]);
        }
        ed->line_count--;
        ed->cy--;
        ed->cx = prev_len;
    }
}

static void editor_paste(Editor *ed) {
    if (ed->clipboard[0] == L'\0') {
        editor_set_status(ed, L"クリップボードが空です");
        return;
    }
    if (ed->has_anchor) editor_delete_selection(ed);

    for (const wchar_t *p = ed->clipboard; *p != L'\0'; p++) {
        if (*p == L'\n') {
            editor_insert_newline(ed);
        } else {
            editor_insert_wchar(ed, *p);
        }
    }
    editor_set_status(ed, L"貼り付けました");
}

static bool editor_handle_key(Editor *ed, int rc, wint_t wch) {
    if (rc == KEY_CODE_YES) {
        if (wch == KEY_UP)    { editor_move(ed, -1, 0); return true; }
        if (wch == KEY_DOWN)  { editor_move(ed, 1, 0);  return true; }
        if (wch == KEY_LEFT)  { editor_move(ed, 0, -1); return true; }
        if (wch == KEY_RIGHT) { editor_move(ed, 0, 1);  return true; }

        if (!ed->is_insert && wch == KEY_DC) {
            if (!editor_delete_selection(ed)) {
                wchar_t *line = ed->lines[ed->cy];
                int len = (int)wcslen(line);
                if (ed->cx < len) {
                    wmemmove(line + ed->cx, line + ed->cx + 1, (size_t)(len - ed->cx));
                } else if (ed->cy < ed->line_count - 1) {
                    wchar_t combined[MAX_LINE_LEN];
                    swprintf(combined, MAX_LINE_LEN, L"%ls%ls", line, ed->lines[ed->cy + 1]);
                    wcscpy(line, combined);
                    for (int y = ed->cy + 1; y < ed->line_count - 1; y++) {
                        wcscpy(ed->lines[y], ed->lines[y + 1]);
                    }
                    ed->line_count--;
                }
            }
            return true;
        }
        if (ed->is_insert && wch == KEY_BACKSPACE) {
            editor_backspace(ed);
            return true;
        }
        if (ed->is_insert && wch == KEY_ENTER) {
            editor_insert_newline(ed);
            return true;
        }
        return true;
    }

    // 通常文字 / 制御文字
    if (wch == 17) return false; // Ctrl+Q
    if (wch == 19) {              // Ctrl+S
        editor_save(ed);
        return true;
    }
    if (wch == 27) { // Esc -> CMD & clear selection
        ed->is_insert = false;
        ed->has_anchor = false;
        editor_set_status(ed, L"[CMD] 選択を解除しました");
        return true;
    }

    if (!ed->is_insert) {
        if (wch == L'i') {
            ed->is_insert = true;
            editor_set_status(ed, L"[INS] インサートモード（EscでCMDへ）");
        } else if (wch == L'q') {
            return false;
        } else if (wch == L'v') {
            editor_toggle_selection(ed);
        } else if (wch == L'c') {
            editor_copy_selection(ed);
        } else if (wch == L'x') {
            if (!editor_delete_selection(ed)) {
                wchar_t *line = ed->lines[ed->cy];
                int len = (int)wcslen(line);
                if (ed->cx < len) {
                    wmemmove(line + ed->cx, line + ed->cx + 1, (size_t)(len - ed->cx));
                } else if (ed->cy < ed->line_count - 1) {
                    wchar_t combined[MAX_LINE_LEN];
                    swprintf(combined, MAX_LINE_LEN, L"%ls%ls", line, ed->lines[ed->cy + 1]);
                    wcscpy(line, combined);
                    for (int y = ed->cy + 1; y < ed->line_count - 1; y++) {
                        wcscpy(ed->lines[y], ed->lines[y + 1]);
                    }
                    ed->line_count--;
                }
            } else {
                editor_set_status(ed, L"選択範囲を削除しました");
            }
        } else if (wch == L'p') {
            editor_paste(ed);
        }
        return true;
    }

    // INS モード
    if (wch == 22) { // Ctrl+V
        editor_toggle_selection(ed);
    } else if (wch == 127 || wch == 8) {
        editor_backspace(ed);
    } else if (wch == L'\n' || wch == L'\r') {
        editor_insert_newline(ed);
    } else if (iswprint(wch) || wch == L'\t') {
        editor_insert_wchar(ed, (wchar_t)wch);
    }
    return true;
}

static void editor_render(const Editor *ed) {
    erase();
    int h, w;
    getmaxyx(stdscr, h, w);
    int text_h = (h > 2) ? (h - 2) : 1;
    int gutter = 6;
    int text_w = (w > gutter) ? (w - gutter) : 1;

    Pos s = {0, 0}, e = {0, 0};
    if (ed->has_anchor) editor_get_bounds(ed, &s, &e);

    for (int row = 0; row < text_h && row < ed->line_count; row++) {
        attron(A_DIM);
        mvprintw(row, 0, "%4d  ", row + 1);
        attroff(A_DIM);

        const wchar_t *line = ed->lines[row];
        int len = (int)wcslen(line);
        int col_x = 0;

        for (int idx = 0; idx < len; idx++) {
            wchar_t wc = line[idx];
            int cw = char_display_width(wc);
            if (col_x + cw > text_w) break;

            bool in_sel = false;
            if (ed->has_anchor) {
                Pos p = {row, idx};
                if (pos_cmp(s, p) <= 0 && pos_cmp(p, e) < 0) {
                    in_sel = true;
                }
            }

            if (in_sel) attron(A_REVERSE);
            if (wc == L'\t') {
                for (int t = 0; t < cw && col_x + t < text_w; t++) {
                    mvaddch(row, gutter + col_x + t, ' ');
                }
            } else {
                cchar_t cc;
                wchar_t wbuf[2] = {wc, L'\0'};
                setcchar(&cc, wbuf, WA_NORMAL, 0, NULL);
                mvadd_wch(row, gutter + col_x, &cc);
            }
            if (in_sel) attroff(A_REVERSE);

            col_x += cw;
        }
    }

    if (h >= 2) {
        attron(A_REVERSE);
        mvprintw(h - 2, 0, " %ls | SEL:%ls | Ln %d, Col %d ",
                 ed->is_insert ? L"INS" : L"CMD",
                 ed->has_anchor ? L"ON " : L"OFF",
                 ed->cy + 1, ed->cx + 1);
        attroff(A_REVERSE);
        mvaddnwstr(h - 1, 0, ed->status, (w > 1) ? (w - 1) : 0);
    }

    int cur_y = clamp_int(ed->cy, 0, text_h - 1);
    int cur_cols = line_cols_up_to(ed->lines[ed->cy], ed->cx);
    int cur_x = clamp_int(gutter + cur_cols, gutter, (w > 0) ? w - 1 : 0);
    move(cur_y, cur_x);
    refresh();
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");

    Editor ed;
    editor_load(&ed, (argc > 1) ? argv[1] : NULL);

    initscr();
    raw();
    noecho();
    keypad(stdscr, TRUE);
    set_escdelay(25);

    while (true) {
        editor_render(&ed);
        wint_t wch = 0;
        int rc = get_wch(&wch);
        if (rc == ERR) continue;
        if (!editor_handle_key(&ed, rc, wch)) break;
    }

    endwin();
    return 0;
}
