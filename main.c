#include <ncurses.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_LINES 4096
#define MAX_LINE_LEN 2048
#define MAX_CLIP_LEN 65536

typedef struct {
    int y;
    int x;
} Pos;

typedef struct {
    char filename[512];
    bool has_filename;
    char lines[MAX_LINES][MAX_LINE_LEN];
    int line_count;
    bool is_insert;      // false = CMD, true = INS
    int cy;
    int cx;
    bool has_anchor;
    Pos anchor;
    char clipboard[MAX_CLIP_LEN];
    char status[256];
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

static void editor_set_status(Editor *ed, const char *msg) {
    snprintf(ed->status, sizeof(ed->status), "%s", msg);
}

static void editor_clamp_cursor(Editor *ed) {
    ed->cy = clamp_int(ed->cy, 0, ed->line_count - 1);
    int len = (int)strlen(ed->lines[ed->cy]);
    ed->cx = clamp_int(ed->cx, 0, len);
}

static void editor_load(Editor *ed, const char *filename) {
    memset(ed, 0, sizeof(*ed));
    ed->line_count = 1;
    ed->lines[0][0] = '\0';
    editor_set_status(ed, "i:INS Esc:CMD Arrows:Move v/Ctrl+V:Select c/x/p:Copy/Del/Paste Ctrl+S:Save Ctrl+Q:Quit");

    if (!filename) return;
    snprintf(ed->filename, sizeof(ed->filename), "%s", filename);
    ed->has_filename = true;

    FILE *fp = fopen(filename, "r");
    if (!fp) return;

    ed->line_count = 0;
    char buf[MAX_LINE_LEN];
    while (ed->line_count < MAX_LINES && fgets(buf, sizeof(buf), fp)) {
        size_t n = strlen(buf);
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
            buf[--n] = '\0';
        }
        snprintf(ed->lines[ed->line_count], MAX_LINE_LEN, "%s", buf);
        ed->line_count++;
    }
    fclose(fp);

    if (ed->line_count == 0) {
        ed->line_count = 1;
        ed->lines[0][0] = '\0';
    }
}

static void editor_save(Editor *ed) {
    if (!ed->has_filename) {
        editor_set_status(ed, "No filename specified (pass filename as argument)");
        return;
    }
    FILE *fp = fopen(ed->filename, "w");
    if (!fp) {
        editor_set_status(ed, "Failed to open file for writing");
        return;
    }
    for (int i = 0; i < ed->line_count; i++) {
        fprintf(fp, "%s\n", ed->lines[i]);
    }
    fclose(fp);
    char msg[300];
    snprintf(msg, sizeof(msg), "Saved: %s", ed->filename);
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
        editor_set_status(ed, "Selection ON (move with arrows)");
    } else {
        ed->has_anchor = false;
        editor_set_status(ed, "Selection OFF");
    }
}

static void editor_copy_selection(Editor *ed) {
    if (!ed->has_anchor) {
        editor_set_status(ed, "Nothing selected");
        return;
    }
    Pos s, e;
    editor_get_bounds(ed, &s, &e);
    size_t pos = 0;
    ed->clipboard[0] = '\0';

    for (int y = s.y; y <= e.y; y++) {
        int len = (int)strlen(ed->lines[y]);
        int from = (y == s.y) ? clamp_int(s.x, 0, len) : 0;
        int to = (y == e.y) ? clamp_int(e.x, 0, len) : len;
        for (int x = from; x < to && pos + 2 < MAX_CLIP_LEN; x++) {
            ed->clipboard[pos++] = ed->lines[y][x];
        }
        if (y < e.y && pos + 2 < MAX_CLIP_LEN) {
            ed->clipboard[pos++] = '\n';
        }
    }
    ed->clipboard[pos] = '\0';
    ed->has_anchor = false;
    editor_set_status(ed, "Copied selection");
}

static bool editor_delete_selection(Editor *ed) {
    if (!ed->has_anchor) return false;
    Pos s, e;
    editor_get_bounds(ed, &s, &e);

    if (s.y == e.y) {
        char *line = ed->lines[s.y];
        int len = (int)strlen(line);
        int sx = clamp_int(s.x, 0, len);
        int ex = clamp_int(e.x, 0, len);
        if (sx > ex) {
            int tmp = sx;
            sx = ex;
            ex = tmp;
        }
        memmove(line + sx, line + ex, (size_t)(len - ex + 1));
    } else {
        char prefix[MAX_LINE_LEN];
        char suffix[MAX_LINE_LEN];
        snprintf(prefix, sizeof(prefix), "%.*s", s.x, ed->lines[s.y]);
        snprintf(suffix, sizeof(suffix), "%s", ed->lines[e.y] + e.x);

        char merged[MAX_LINE_LEN];
        snprintf(merged, sizeof(merged), "%s%s", prefix, suffix);
        snprintf(ed->lines[s.y], MAX_LINE_LEN, "%s", merged);

        int remove_count = e.y - s.y;
        for (int y = s.y + 1; y + remove_count < ed->line_count; y++) {
            snprintf(ed->lines[y], MAX_LINE_LEN, "%s", ed->lines[y + remove_count]);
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
        ed->cx = clamp_int(ed->cx, 0, (int)strlen(ed->lines[ed->cy]));
    } else if (dx < 0) {
        if (ed->cx > 0) {
            ed->cx--;
        } else if (ed->cy > 0) {
            ed->cy--;
            ed->cx = (int)strlen(ed->lines[ed->cy]);
        }
    } else if (dx > 0) {
        int len = (int)strlen(ed->lines[ed->cy]);
        if (ed->cx < len) {
            ed->cx++;
        } else if (ed->cy < ed->line_count - 1) {
            ed->cy++;
            ed->cx = 0;
        }
    }
}

static void editor_insert_char(Editor *ed, char ch) {
    if (ed->has_anchor) editor_delete_selection(ed);
    char *line = ed->lines[ed->cy];
    int len = (int)strlen(line);
    if (len + 1 >= MAX_LINE_LEN) return;
    memmove(line + ed->cx + 1, line + ed->cx, (size_t)(len - ed->cx + 1));
    line[ed->cx] = ch;
    ed->cx++;
}

static void editor_insert_newline(Editor *ed) {
    if (ed->has_anchor) editor_delete_selection(ed);
    if (ed->line_count >= MAX_LINES) return;

    char *line = ed->lines[ed->cy];
    char tail[MAX_LINE_LEN];
    snprintf(tail, sizeof(tail), "%s", line + ed->cx);
    line[ed->cx] = '\0';

    for (int y = ed->line_count; y > ed->cy + 1; y--) {
        snprintf(ed->lines[y], MAX_LINE_LEN, "%s", ed->lines[y - 1]);
    }
    snprintf(ed->lines[ed->cy + 1], MAX_LINE_LEN, "%s", tail);
    ed->line_count++;
    ed->cy++;
    ed->cx = 0;
}

static void editor_backspace(Editor *ed) {
    if (editor_delete_selection(ed)) return;
    if (ed->cx > 0) {
        char *line = ed->lines[ed->cy];
        int len = (int)strlen(line);
        memmove(line + ed->cx - 1, line + ed->cx, (size_t)(len - ed->cx + 1));
        ed->cx--;
    } else if (ed->cy > 0) {
        int prev_len = (int)strlen(ed->lines[ed->cy - 1]);
        char combined[MAX_LINE_LEN];
        snprintf(combined, sizeof(combined), "%s%s", ed->lines[ed->cy - 1], ed->lines[ed->cy]);
        snprintf(ed->lines[ed->cy - 1], MAX_LINE_LEN, "%s", combined);

        for (int y = ed->cy; y < ed->line_count - 1; y++) {
            snprintf(ed->lines[y], MAX_LINE_LEN, "%s", ed->lines[y + 1]);
        }
        ed->line_count--;
        ed->cy--;
        ed->cx = prev_len;
    }
}

static void editor_paste(Editor *ed) {
    if (ed->clipboard[0] == '\0') {
        editor_set_status(ed, "Clipboard is empty");
        return;
    }
    if (ed->has_anchor) editor_delete_selection(ed);

    for (const char *p = ed->clipboard; *p != '\0'; p++) {
        if (*p == '\n') {
            editor_insert_newline(ed);
        } else {
            editor_insert_char(ed, *p);
        }
    }
    editor_set_status(ed, "Pasted");
}

static bool editor_handle_key(Editor *ed, int ch) {
    if (ch == 17) return false; // Ctrl+Q
    if (ch == 19) {              // Ctrl+S
        editor_save(ed);
        return true;
    }

    if (ch == KEY_UP)    { editor_move(ed, -1, 0); return true; }
    if (ch == KEY_DOWN)  { editor_move(ed, 1, 0);  return true; }
    if (ch == KEY_LEFT)  { editor_move(ed, 0, -1); return true; }
    if (ch == KEY_RIGHT) { editor_move(ed, 0, 1);  return true; }

    if (ch == 27) { // Esc -> CMD & clear selection
        ed->is_insert = false;
        ed->has_anchor = false;
        editor_set_status(ed, "[CMD] Selection cleared");
        return true;
    }

    if (!ed->is_insert) {
        if (ch == 'i') {
            ed->is_insert = true;
            editor_set_status(ed, "[INS] Insert mode (Esc for CMD)");
        } else if (ch == 'q') {
            return false;
        } else if (ch == 'v') {
            editor_toggle_selection(ed);
        } else if (ch == 'c') {
            editor_copy_selection(ed);
        } else if (ch == 'x' || ch == KEY_DC) {
            if (!editor_delete_selection(ed)) {
                char *line = ed->lines[ed->cy];
                int len = (int)strlen(line);
                if (ed->cx < len) {
                    memmove(line + ed->cx, line + ed->cx + 1, (size_t)(len - ed->cx));
                } else if (ed->cy < ed->line_count - 1) {
                    char combined[MAX_LINE_LEN];
                    snprintf(combined, sizeof(combined), "%s%s", line, ed->lines[ed->cy + 1]);
                    snprintf(line, MAX_LINE_LEN, "%s", combined);
                    for (int y = ed->cy + 1; y < ed->line_count - 1; y++) {
                        snprintf(ed->lines[y], MAX_LINE_LEN, "%s", ed->lines[y + 1]);
                    }
                    ed->line_count--;
                }
            } else {
                editor_set_status(ed, "Deleted selection");
            }
        } else if (ch == 'p') {
            editor_paste(ed);
        }
        return true;
    }

    // INS mode
    if (ch == 22) { // Ctrl+V
        editor_toggle_selection(ed);
    } else if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
        editor_backspace(ed);
    } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
        editor_insert_newline(ed);
    } else if (ch >= 32 && ch <= 126) {
        editor_insert_char(ed, (char)ch);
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

        const char *line = ed->lines[row];
        int len = (int)strlen(line);
        for (int col = 0; col < len && col < text_w; col++) {
            bool in_sel = false;
            if (ed->has_anchor) {
                Pos p = {row, col};
                if (pos_cmp(s, p) <= 0 && pos_cmp(p, e) < 0) {
                    in_sel = true;
                }
            }
            if (in_sel) attron(A_REVERSE);
            mvaddch(row, gutter + col, (chtype)line[col]);
            if (in_sel) attroff(A_REVERSE);
        }
    }

    if (h >= 2) {
        attron(A_REVERSE);
        mvprintw(h - 2, 0, " %s | SEL:%s | Ln %d, Col %d ",
                 ed->is_insert ? "INS" : "CMD",
                 ed->has_anchor ? "ON " : "OFF",
                 ed->cy + 1, ed->cx + 1);
        attroff(A_REVERSE);
        mvprintw(h - 1, 0, "%.*s", w - 1, ed->status);
    }

    int cur_y = clamp_int(ed->cy, 0, text_h - 1);
    int cur_x = clamp_int(gutter + ed->cx, gutter, (w > 0) ? w - 1 : 0);
    move(cur_y, cur_x);
    refresh();
}

int main(int argc, char **argv) {
    Editor ed;
    editor_load(&ed, (argc > 1) ? argv[1] : NULL);

    initscr();
    raw();
    noecho();
    keypad(stdscr, TRUE);
    set_escdelay(25); // Escキーの反応を素早くする

    while (true) {
        editor_render(&ed);
        int ch = getch();
        if (!editor_handle_key(&ed, ch)) break;
    }

    endwin();
    return 0;
}
