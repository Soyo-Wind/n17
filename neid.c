#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#include <ctype.h>
#include <errno.h>
#include <locale.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>

#define CTRL_C 3
#define MAX_UNDO 100

typedef struct {
    char **lines;
    size_t line_count;
    size_t line_cap;
} Buffer;

typedef struct {
    Buffer buf;
    int cursor_row;
    int cursor_col; // UTF-8文字数単位の列位置
    bool has_anchor;
    int anchor_row;
    int anchor_col; // UTF-8文字数単位の列位置
} Snapshot;

typedef struct {
    Buffer buf;
    char *filepath;
    bool is_insert; // false = CMD, true = INS
    int cursor_row;
    int cursor_col; // UTF-8文字数単位
    bool has_anchor;
    int anchor_row;
    int anchor_col; // UTF-8文字数単位
    int scroll_row;
    int scroll_col; // 表示幅（セル）単位の横スクロール

    char *clipboard;
    Snapshot undo_stack[MAX_UNDO];
    int undo_count;
    bool dirty;
    char status[256];

    struct termios orig_termios;
    bool raw_enabled;
} Editor;

static void die(const char *msg) {
    perror(msg);
    exit(1);
}

static char *xstrdup(const char *s) {
    size_t len = strlen(s);
    char *p = malloc(len + 1);
    if (!p) die("malloc");
    memcpy(p, s, len + 1);
    return p;
}

/* 1文字のUTF-8バイト長を返す（不正バイト時は1） */
static size_t utf8_char_bytes(unsigned char lead) {
    if (lead < 0x80) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

/* 文字列内のUTF-8文字数を返す */
static int utf8_strlen(const char *s) {
    int count = 0;
    size_t i = 0, len = strlen(s);
    while (i < len) {
        size_t step = utf8_char_bytes((unsigned char)s[i]);
        if (i + step > len) step = 1;
        i += step;
        count++;
    }
    return count;
}

/* UTF-8文字インデックス char_idx をバイトオフセットに変換 */
static size_t utf8_char_to_byte(const char *s, int char_idx) {
    if (char_idx <= 0) return 0;
    size_t i = 0, len = strlen(s);
    int cur = 0;
    while (i < len && cur < char_idx) {
        size_t step = utf8_char_bytes((unsigned char)s[i]);
        if (i + step > len) step = 1;
        i += step;
        cur++;
    }
    return i;
}

/* 1文字の端末表示幅を返す */
static int utf8_seq_width(const char *s, size_t step, wchar_t *out_wc) {
    mbstate_t st;
    memset(&st, 0, sizeof(st));
    wchar_t wc = 0;
    size_t conv = mbrtowc(&wc, s, step, &st);
    if (out_wc) *out_wc = wc;
    if (conv == (size_t)-1 || conv == (size_t)-2 || conv == 0) {
        return 1;
    }
    int w = wcwidth(wc);
    if (w < 0) return 1;
    return w;
}

/* 先頭から char_count 文字分の表示幅合計 */
static int utf8_prefix_width(const char *s, int char_count) {
    int width = 0;
    size_t i = 0, len = strlen(s);
    int cur = 0;
    while (i < len && cur < char_count) {
        size_t step = utf8_char_bytes((unsigned char)s[i]);
        if (i + step > len) step = 1;
        width += utf8_seq_width(s + i, step, NULL);
        i += step;
        cur++;
    }
    return width;
}

/* 総行数に応じて行番号ガター幅（表示セル数）を計算 */
static int calc_gutter_width(size_t line_count) {
    int digits = 1;
    size_t n = line_count > 0 ? line_count : 1;
    while (n >= 10) {
        n /= 10;
        digits++;
    }
    /* 最低4桁分を確保し、右側に1セル余白を付ける（例: 4桁+1余白=5列、5桁+1余白=6列） */
    int num_w = digits < 4 ? 4 : digits;
    return num_w + 1;
}

static void buf_init(Buffer *b) {
    b->line_cap = 64;
    b->line_count = 1;
    b->lines = calloc(b->line_cap, sizeof(char *));
    if (!b->lines) die("calloc");
    b->lines[0] = xstrdup("");
}

static void buf_free(Buffer *b) {
    for (size_t i = 0; i < b->line_count; i++) {
        free(b->lines[i]);
    }
    free(b->lines);
    b->lines = NULL;
    b->line_count = 0;
    b->line_cap = 0;
}

static void buf_ensure_cap(Buffer *b, size_t need) {
    if (need <= b->line_cap) return;
    size_t next = b->line_cap * 2;
    while (next < need) next *= 2;
    char **p = realloc(b->lines, next * sizeof(char *));
    if (!p) die("realloc");
    b->lines = p;
    b->line_cap = next;
}

static void buf_set_line(Buffer *b, size_t idx, const char *s) {
    free(b->lines[idx]);
    b->lines[idx] = xstrdup(s);
}

static void buf_insert_line(Buffer *b, size_t idx, const char *s) {
    buf_ensure_cap(b, b->line_count + 1);
    if (idx < b->line_count) {
        memmove(&b->lines[idx + 1], &b->lines[idx], (b->line_count - idx) * sizeof(char *));
    }
    b->lines[idx] = xstrdup(s);
    b->line_count++;
}

static void buf_delete_line(Buffer *b, size_t idx) {
    if (b->line_count <= 1) {
        buf_set_line(b, 0, "");
        return;
    }
    free(b->lines[idx]);
    if (idx + 1 < b->line_count) {
        memmove(&b->lines[idx], &b->lines[idx + 1], (b->line_count - idx - 1) * sizeof(char *));
    }
    b->line_count--;
}

static Buffer buf_clone(const Buffer *src) {
    Buffer dst;
    dst.line_cap = src->line_cap > 0 ? src->line_cap : 64;
    dst.line_count = src->line_count;
    dst.lines = calloc(dst.line_cap, sizeof(char *));
    if (!dst.lines) die("calloc");
    for (size_t i = 0; i < src->line_count; i++) {
        dst.lines[i] = xstrdup(src->lines[i]);
    }
    return dst;
}

static void set_status(Editor *e, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(e->status, sizeof(e->status), fmt, ap);
    va_end(ap);
}

static void disable_raw_mode(Editor *e) {
    if (e->raw_enabled) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &e->orig_termios);
        e->raw_enabled = false;
    }
    write(STDOUT_FILENO, "\x1b[?25h\x1b[0m", 10);
}

static void enable_raw_mode(Editor *e) {
    if (tcgetattr(STDIN_FILENO, &e->orig_termios) == -1) die("tcgetattr");
    struct termios raw = e->orig_termios;
    raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= ~(OPOST);
    raw.c_cflag |= (CS8);
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) die("tcsetattr");
    e->raw_enabled = true;
}

static void clamp_cursor(Editor *e) {
    if (e->buf.line_count == 0) {
        buf_init(&e->buf);
    }
    if (e->cursor_row < 0) e->cursor_row = 0;
    if (e->cursor_row >= (int)e->buf.line_count) e->cursor_row = (int)e->buf.line_count - 1;
    int clen = utf8_strlen(e->buf.lines[e->cursor_row]);
    if (e->cursor_col < 0) e->cursor_col = 0;
    if (e->cursor_col > clen) e->cursor_col = clen;
}

static void push_undo(Editor *e) {
    if (e->undo_count == MAX_UNDO) {
        buf_free(&e->undo_stack[0].buf);
        memmove(&e->undo_stack[0], &e->undo_stack[1], sizeof(Snapshot) * (MAX_UNDO - 1));
        e->undo_count--;
    }
    Snapshot *s = &e->undo_stack[e->undo_count++];
    s->buf = buf_clone(&e->buf);
    s->cursor_row = e->cursor_row;
    s->cursor_col = e->cursor_col;
    s->has_anchor = e->has_anchor;
    s->anchor_row = e->anchor_row;
    s->anchor_col = e->anchor_col;
}

static void do_undo(Editor *e) {
    if (e->undo_count <= 0) {
        set_status(e, "Nothing to undo.");
        return;
    }
    Snapshot s = e->undo_stack[--e->undo_count];
    buf_free(&e->buf);
    e->buf = s.buf;
    e->cursor_row = s.cursor_row;
    e->cursor_col = s.cursor_col;
    e->has_anchor = s.has_anchor;
    e->anchor_row = s.anchor_row;
    e->anchor_col = s.anchor_col;
    clamp_cursor(e);
    e->dirty = true;
    set_status(e, "Undid last change.");
}

static bool get_selection(const Editor *e, int *r1, int *c1, int *r2, int *c2) {
    if (!e->has_anchor) return false;
    if (e->anchor_row == e->cursor_row && e->anchor_col == e->cursor_col) return false;
    if (e->anchor_row < e->cursor_row ||
        (e->anchor_row == e->cursor_row && e->anchor_col <= e->cursor_col)) {
        *r1 = e->anchor_row;
        *c1 = e->anchor_col;
        *r2 = e->cursor_row;
        *c2 = e->cursor_col;
    } else {
        *r1 = e->cursor_row;
        *c1 = e->cursor_col;
        *r2 = e->anchor_row;
        *c2 = e->anchor_col;
    }
    return true;
}

static bool is_selected(const Editor *e, int r, int c) {
    int r1, c1, r2, c2;
    if (!get_selection(e, &r1, &c1, &r2, &c2)) return false;
    if (r < r1 || r > r2) return false;
    if (r1 == r2) return c >= c1 && c < c2;
    if (r == r1) return c >= c1;
    if (r == r2) return c < c2;
    return true;
}

static char *extract_text(const Editor *e, int r1, int c1, int r2, int c2) {
    size_t cap = 256, len = 0;
    char *out = malloc(cap);
    if (!out) die("malloc");
    out[0] = '\0';

    for (int r = r1; r <= r2; r++) {
        const char *line = e->buf.lines[r];
        int clen = utf8_strlen(line);
        int start_c = (r == r1) ? c1 : 0;
        int end_c = (r == r2) ? c2 : clen;
        if (start_c < 0) start_c = 0;
        if (end_c > clen) end_c = clen;

        size_t b_start = utf8_char_to_byte(line, start_c);
        size_t b_end = utf8_char_to_byte(line, end_c);
        size_t seg = (b_end > b_start) ? (b_end - b_start) : 0;

        while (len + seg + 2 > cap) {
            cap *= 2;
            out = realloc(out, cap);
            if (!out) die("realloc");
        }
        if (seg > 0) {
            memcpy(out + len, line + b_start, seg);
            len += seg;
        }
        if (r < r2) {
            out[len++] = '\n';
        }
    }
    out[len] = '\0';
    return out;
}

static void get_target_text(const Editor *e, char **out_text, int *r1, int *c1, int *r2, int *c2) {
    if (get_selection(e, r1, c1, r2, c2)) {
        *out_text = extract_text(e, *r1, *c1, *r2, *c2);
        return;
    }
    *r1 = 0;
    *c1 = 0;
    *r2 = (int)e->buf.line_count - 1;
    *c2 = utf8_strlen(e->buf.lines[*r2]);
    *out_text = extract_text(e, *r1, *c1, *r2, *c2);
}

static void replace_range(Editor *e, int r1, int c1, int r2, int c2, const char *replacement) {
    const char *line1 = e->buf.lines[r1];
    const char *line2 = e->buf.lines[r2];
    int cl1 = utf8_strlen(line1);
    int cl2 = utf8_strlen(line2);
    if (c1 > cl1) c1 = cl1;
    if (c2 > cl2) c2 = cl2;

    size_t b1 = utf8_char_to_byte(line1, c1);
    size_t b2 = utf8_char_to_byte(line2, c2);

    char *prefix = malloc(b1 + 1);
    if (!prefix) die("malloc");
    memcpy(prefix, line1, b1);
    prefix[b1] = '\0';

    char *suffix = xstrdup(line2 + b2);

    size_t rep_cap = 16, rep_cnt = 0;
    char **rep_lines = calloc(rep_cap, sizeof(char *));
    if (!rep_lines) die("calloc");

    const char *p = replacement;
    while (true) {
        const char *nl = strchr(p, '\n');
        size_t seg_len = nl ? (size_t)(nl - p) : strlen(p);
        char *seg = malloc(seg_len + 1);
        if (!seg) die("malloc");
        memcpy(seg, p, seg_len);
        seg[seg_len] = '\0';

        if (rep_cnt == rep_cap) {
            rep_cap *= 2;
            rep_lines = realloc(rep_lines, rep_cap * sizeof(char *));
            if (!rep_lines) die("realloc");
        }
        rep_lines[rep_cnt++] = seg;
        if (!nl) break;
        p = nl + 1;
    }

    size_t first_len = strlen(prefix) + strlen(rep_lines[0]);
    char *first_joined = malloc(first_len + 1);
    if (!first_joined) die("malloc");
    snprintf(first_joined, first_len + 1, "%s%s", prefix, rep_lines[0]);

    size_t last_len = strlen(rep_lines[rep_cnt - 1]) + strlen(suffix);
    char *last_joined = malloc(last_len + 1);
    if (!last_joined) die("malloc");
    snprintf(last_joined, last_len + 1, "%s%s", rep_lines[rep_cnt - 1], suffix);

    if (rep_cnt == 1) {
        size_t one_len = strlen(prefix) + strlen(rep_lines[0]) + strlen(suffix);
        char *one = malloc(one_len + 1);
        if (!one) die("malloc");
        snprintf(one, one_len + 1, "%s%s%s", prefix, rep_lines[0], suffix);
        buf_set_line(&e->buf, (size_t)r1, one);
        free(one);
        e->cursor_row = r1;
        e->cursor_col = utf8_strlen(prefix) + utf8_strlen(rep_lines[0]);
    } else {
        buf_set_line(&e->buf, (size_t)r1, first_joined);
        for (int r = r2; r > r1; r--) {
            buf_delete_line(&e->buf, (size_t)r);
        }
        for (size_t i = 1; i + 1 < rep_cnt; i++) {
            buf_insert_line(&e->buf, (size_t)r1 + i, rep_lines[i]);
        }
        buf_insert_line(&e->buf, (size_t)r1 + rep_cnt - 1, last_joined);
        e->cursor_row = r1 + (int)rep_cnt - 1;
        e->cursor_col = utf8_strlen(rep_lines[rep_cnt - 1]);
    }

    e->has_anchor = false;
    e->dirty = true;
    clamp_cursor(e);

    for (size_t i = 0; i < rep_cnt; i++) free(rep_lines[i]);
    free(rep_lines);
    free(first_joined);
    free(last_joined);
    free(prefix);
    free(suffix);
}

static bool delete_selection_if_any(Editor *e) {
    int r1, c1, r2, c2;
    if (!get_selection(e, &r1, &c1, &r2, &c2)) return false;
    push_undo(e);
    replace_range(e, r1, c1, r2, c2, "");
    return true;
}

static void move_cursor(Editor *e, int dr, int dc, bool selecting) {
    if (selecting) {
        if (!e->has_anchor) {
            e->has_anchor = true;
            e->anchor_row = e->cursor_row;
            e->anchor_col = e->cursor_col;
        }
    } else {
        e->has_anchor = false;
    }

    if (dr != 0) {
        e->cursor_row += dr;
        if (e->cursor_row < 0) e->cursor_row = 0;
        if (e->cursor_row >= (int)e->buf.line_count) e->cursor_row = (int)e->buf.line_count - 1;
        int clen = utf8_strlen(e->buf.lines[e->cursor_row]);
        if (e->cursor_col > clen) e->cursor_col = clen;
    } else if (dc != 0) {
        int clen = utf8_strlen(e->buf.lines[e->cursor_row]);
        int ncol = e->cursor_col + dc;
        if (ncol < 0) {
            if (e->cursor_row > 0) {
                e->cursor_row--;
                e->cursor_col = utf8_strlen(e->buf.lines[e->cursor_row]);
            } else {
                e->cursor_col = 0;
            }
        } else if (ncol > clen) {
            if (e->cursor_row + 1 < (int)e->buf.line_count) {
                e->cursor_row++;
                e->cursor_col = 0;
            } else {
                e->cursor_col = clen;
            }
        } else {
            e->cursor_col = ncol;
        }
    }
}

static void insert_utf8_char(Editor *e, const char *utf8_ch, size_t ch_len) {
    if (!delete_selection_if_any(e)) push_undo(e);
    const char *line = e->buf.lines[e->cursor_row];
    size_t line_bytes = strlen(line);
    size_t b_pos = utf8_char_to_byte(line, e->cursor_col);
    if (b_pos > line_bytes) b_pos = line_bytes;

    char *next = malloc(line_bytes + ch_len + 1);
    if (!next) die("malloc");
    memcpy(next, line, b_pos);
    memcpy(next + b_pos, utf8_ch, ch_len);
    memcpy(next + b_pos + ch_len, line + b_pos, line_bytes - b_pos + 1);

    buf_set_line(&e->buf, (size_t)e->cursor_row, next);
    free(next);
    e->cursor_col++;
    e->dirty = true;
}

static void insert_newline(Editor *e) {
    if (!delete_selection_if_any(e)) push_undo(e);
    const char *line = e->buf.lines[e->cursor_row];
    size_t b_pos = utf8_char_to_byte(line, e->cursor_col);

    char *left = malloc(b_pos + 1);
    if (!left) die("malloc");
    memcpy(left, line, b_pos);
    left[b_pos] = '\0';

    char *right = xstrdup(line + b_pos);
    buf_set_line(&e->buf, (size_t)e->cursor_row, left);
    buf_insert_line(&e->buf, (size_t)e->cursor_row + 1, right);
    free(left);
    free(right);
    e->cursor_row++;
    e->cursor_col = 0;
    e->dirty = true;
}

static void do_backspace(Editor *e) {
    if (delete_selection_if_any(e)) return;
    if (e->cursor_col > 0) {
        push_undo(e);
        const char *line = e->buf.lines[e->cursor_row];
        size_t line_bytes = strlen(line);
        size_t b_start = utf8_char_to_byte(line, e->cursor_col - 1);
        size_t b_end = utf8_char_to_byte(line, e->cursor_col);
        size_t del_len = (b_end > b_start) ? (b_end - b_start) : 0;

        char *next = malloc(line_bytes - del_len + 1);
        if (!next) die("malloc");
        memcpy(next, line, b_start);
        memcpy(next + b_start, line + b_end, line_bytes - b_end + 1);

        buf_set_line(&e->buf, (size_t)e->cursor_row, next);
        free(next);
        e->cursor_col--;
        e->dirty = true;
    } else if (e->cursor_row > 0) {
        push_undo(e);
        const char *prev = e->buf.lines[e->cursor_row - 1];
        const char *curr = e->buf.lines[e->cursor_row];
        int prev_clen = utf8_strlen(prev);
        size_t total = strlen(prev) + strlen(curr);
        char *joined = malloc(total + 1);
        if (!joined) die("malloc");
        snprintf(joined, total + 1, "%s%s", prev, curr);
        buf_set_line(&e->buf, (size_t)e->cursor_row - 1, joined);
        free(joined);
        buf_delete_line(&e->buf, (size_t)e->cursor_row);
        e->cursor_row--;
        e->cursor_col = prev_clen;
        e->dirty = true;
    }
}

static void get_term_size(int *rows, int *cols) {
    struct winsize ws;
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        *rows = ws.ws_row;
        *cols = ws.ws_col;
    } else {
        *rows = 24;
        *cols = 80;
    }
}

static void draw_editor(Editor *e) {
    int h, w;
    get_term_size(&h, &w);
    if (h < 4) h = 4;
    if (w < 10) w = 10;

    int text_h = h - 2;
    int gutter_w = calc_gutter_width(e->buf.line_count);
    if (gutter_w >= w - 1) {
        gutter_w = (w > 2) ? (w - 2) : 1;
    }
    int num_field_w = gutter_w > 1 ? gutter_w - 1 : 1;
    int body_w = w - gutter_w;
    if (body_w < 1) body_w = 1;

    if (e->cursor_row < e->scroll_row) e->scroll_row = e->cursor_row;
    if (e->cursor_row >= e->scroll_row + text_h) e->scroll_row = e->cursor_row - text_h + 1;

    int cur_vis_col = utf8_prefix_width(e->buf.lines[e->cursor_row], e->cursor_col);
    if (cur_vis_col < e->scroll_col) e->scroll_col = cur_vis_col;
    if (cur_vis_col >= e->scroll_col + body_w) e->scroll_col = cur_vis_col - body_w + 1;

    char *out = malloc((size_t)(h * w * 12 + 512));
    if (!out) die("malloc");
    size_t pos = 0;
    pos += (size_t)snprintf(out + pos, 64, "\x1b[?25l\x1b[H");

    for (int vr = 0; vr < text_h; vr++) {
        int dr = e->scroll_row + vr;
        pos += (size_t)snprintf(out + pos, 64, "\x1b[%d;1H\x1b[K", vr + 1);
        if (dr >= (int)e->buf.line_count) {
            pos += (size_t)snprintf(out + pos, 64, "\x1b[90m%*s \x1b[0m", num_field_w, "~");
            continue;
        }
        pos += (size_t)snprintf(out + pos, 64, "\x1b[90m%*d \x1b[0m", num_field_w, dr + 1);

        const char *line = e->buf.lines[dr];
        size_t line_bytes = strlen(line);
        size_t i = 0;
        int char_idx = 0;
        int cell_x = 0;
        int drawn_cells = 0;
        bool prev_rev = false;

        while (i < line_bytes && drawn_cells < body_w) {
            size_t step = utf8_char_bytes((unsigned char)line[i]);
            if (i + step > line_bytes) step = 1;

            wchar_t wc = 0;
            int cw = utf8_seq_width(line + i, step, &wc);
            if (cw <= 0) cw = 1;

            int char_start_cell = cell_x;
            int char_end_cell = cell_x + cw;
            cell_x = char_end_cell;

            if (char_end_cell <= e->scroll_col) {
                i += step;
                char_idx++;
                continue;
            }

            if (drawn_cells + cw > body_w) {
                break;
            }

            if (char_start_cell < e->scroll_col) {
                out[pos++] = ' ';
                drawn_cells++;
                i += step;
                char_idx++;
                continue;
            }

            bool rev = is_selected(e, dr, char_idx);
            if (rev != prev_rev) {
                pos += (size_t)snprintf(out + pos, 16, rev ? "\x1b[7m" : "\x1b[27m");
                prev_rev = rev;
            }

            if (step == 1 && (unsigned char)line[i] < 32) {
                out[pos++] = '?';
            } else {
                memcpy(out + pos, line + i, step);
                pos += step;
            }
            drawn_cells += cw;

            i += step;
            char_idx++;
        }

        if (prev_rev) {
            pos += (size_t)snprintf(out + pos, 16, "\x1b[27m");
        }
    }

    /* ステータス行（表示幅ベースで切り詰め） */
    char status_line[512];
    snprintf(status_line, sizeof(status_line), "[%s] %s%s (%d:%d) | %s",
             e->is_insert ? "INS" : "CMD",
             e->filepath ? e->filepath : "[No Name]",
             e->dirty ? "*" : "",
             e->cursor_row + 1,
             e->cursor_col + 1,
             e->status);
    pos += (size_t)snprintf(out + pos, 64, "\x1b[%d;1H\x1b[K\x1b[7m", h - 1);

    int st_cells = 0;
    size_t si = 0, slen = strlen(status_line);
    while (si < slen && st_cells < w) {
        size_t step = utf8_char_bytes((unsigned char)status_line[si]);
        if (si + step > slen) step = 1;
        int cw = utf8_seq_width(status_line + si, step, NULL);
        if (cw <= 0) cw = 1;
        if (st_cells + cw > w) break;
        memcpy(out + pos, status_line + si, step);
        pos += step;
        st_cells += cw;
        si += step;
    }
    for (int k = st_cells; k < w; k++) out[pos++] = ' ';
    pos += (size_t)snprintf(out + pos, 32, "\x1b[0m\x1b[%d;1H\x1b[K", h);

    int sy = e->cursor_row - e->scroll_row + 1;
    int sx = gutter_w + (cur_vis_col - e->scroll_col) + 1;
    if (sy < 1) sy = 1;
    if (sx < 1) sx = 1;
    pos += (size_t)snprintf(out + pos, 64, "\x1b[%d;%dH\x1b[?25h", sy, sx);

    write(STDOUT_FILENO, out, pos);
    free(out);
}

static bool prompt_command(Editor *e, char *out_buf, size_t out_cap) {
    int h, w;
    get_term_size(&h, &w);
    size_t len = 0;
    out_buf[0] = '\0';

    while (true) {
        char line[512];
        snprintf(line, sizeof(line), ";%s", out_buf);
        int cur_x = utf8_prefix_width(line, utf8_strlen(line)) + 1;
        if (cur_x > w) cur_x = w;

        char draw[1024];
        snprintf(draw, sizeof(draw), "\x1b[%d;1H\x1b[K%.*s\x1b[%d;%dH\x1b[?25h",
                 h, w, line, h, cur_x);
        write(STDOUT_FILENO, draw, strlen(draw));

        unsigned char c = 0;
        if (read(STDIN_FILENO, &c, 1) <= 0) return false;
        if (c == CTRL_C) {
            set_status(e, "Command canceled (^C).");
            return false;
        }
        if (c == '\r' || c == '\n') {
            return true;
        }
        if (c == 127 || c == 8) {
            if (len > 0) {
                size_t idx = 0;
                size_t last_start = 0;
                while (idx < len) {
                    last_start = idx;
                    size_t step = utf8_char_bytes((unsigned char)out_buf[idx]);
                    if (idx + step > len) step = 1;
                    idx += step;
                }
                len = last_start;
                out_buf[len] = '\0';
            }
        } else if (c >= 32 && c < 127 && len + 1 < out_cap) {
            out_buf[len++] = (char)c;
            out_buf[len] = '\0';
        } else if (c >= 0x80) {
            size_t step = utf8_char_bytes(c);
            if (len + step < out_cap) {
                out_buf[len++] = (char)c;
                for (size_t k = 1; k < step; k++) {
                    unsigned char extra = 0;
                    if (read(STDIN_FILENO, &extra, 1) <= 0) break;
                    out_buf[len++] = (char)extra;
                }
                out_buf[len] = '\0';
            }
        }
    }
}

static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    return s;
}

static bool starts_with_cmd_head(const char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    const char *heads[] = {"save", "quit!", "quit", "copy", "paste", "del", "undo", "x;", "r;"};
    for (size_t i = 0; i < sizeof(heads) / sizeof(heads[0]); i++) {
        size_t hlen = strlen(heads[i]);
        if (strncmp(s, heads[i], hlen) == 0) {
            char after = s[hlen];
            if (after == '\0' || isspace((unsigned char)after) || after == ';') return true;
        }
    }
    return false;
}

static size_t split_commands(const char *raw, char ***out_cmds) {
    size_t cap = 8, count = 0;
    char **cmds = calloc(cap, sizeof(char *));
    if (!cmds) die("calloc");

    size_t bcap = strlen(raw) + 1, blen = 0;
    char *buf = malloc(bcap);
    if (!buf) die("malloc");
    buf[0] = '\0';

    bool in_s = false, in_d = false, esc = false;
    for (size_t i = 0; raw[i] != '\0'; i++) {
        char c = raw[i];
        if (esc) {
            buf[blen++] = c;
            esc = false;
            continue;
        }
        if (c == '\\') {
            buf[blen++] = c;
            esc = true;
            continue;
        }
        if (c == '\'' && !in_d) {
            in_s = !in_s;
            buf[blen++] = c;
            continue;
        }
        if (c == '"' && !in_s) {
            in_d = !in_d;
            buf[blen++] = c;
            continue;
        }
        if (c == ';' && !in_s && !in_d) {
            buf[blen] = '\0';
            char *trimmed = trim_ws(buf);
            if ((strncmp(trimmed, "x;", 2) == 0 || strncmp(trimmed, "r;", 2) == 0) &&
                !starts_with_cmd_head(raw + i + 1)) {
                buf[blen++] = c;
                continue;
            }
            if (*trimmed != '\0') {
                if (count == cap) {
                    cap *= 2;
                    cmds = realloc(cmds, cap * sizeof(char *));
                    if (!cmds) die("realloc");
                }
                cmds[count++] = xstrdup(trimmed);
            }
            blen = 0;
            buf[0] = '\0';
            continue;
        }
        buf[blen++] = c;
    }

    buf[blen] = '\0';
    char *trimmed = trim_ws(buf);
    if (*trimmed != '\0') {
        if (count == cap) {
            cap *= 2;
            cmds = realloc(cmds, cap * sizeof(char *));
            if (!cmds) die("realloc");
        }
        cmds[count++] = xstrdup(trimmed);
    }

    free(buf);
    *out_cmds = cmds;
    return count;
}

static bool run_external(Editor *e, char kind, const char *cmd_raw) {
    char *cmd_copy = xstrdup(cmd_raw);
    char *cmd_str = trim_ws(cmd_copy);
    if (*cmd_str == '\0') {
        set_status(e, "Empty command for ;%c;", kind);
        free(cmd_copy);
        return false;
    }

    int r1, c1, r2, c2;
    char *stdin_data = NULL;
    get_target_text(e, &stdin_data, &r1, &c1, &r2, &c2);

    int in_pipe[2], out_pipe[2];
    if (pipe(in_pipe) != 0 || pipe(out_pipe) != 0) {
        set_status(e, "pipe() failed: %s", strerror(errno));
        free(stdin_data);
        free(cmd_copy);
        return false;
    }

    pid_t pid = fork();
    if (pid < 0) {
        set_status(e, "fork() failed: %s", strerror(errno));
        close(in_pipe[0]); close(in_pipe[1]);
        close(out_pipe[0]); close(out_pipe[1]);
        free(stdin_data);
        free(cmd_copy);
        return false;
    }

    if (pid == 0) {
        close(in_pipe[1]);
        close(out_pipe[0]);
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(in_pipe[0]);
        close(out_pipe[1]);

        struct termios def = e->orig_termios;
        tcsetattr(STDIN_FILENO, TCSANOW, &def);
        execl("/bin/sh", "sh", "-c", cmd_str, (char *)NULL);
        _exit(127);
    }

    close(in_pipe[0]);
    close(out_pipe[1]);

    size_t sent = 0, total_in = strlen(stdin_data);
    while (sent < total_in) {
        ssize_t w = write(in_pipe[1], stdin_data + sent, total_in - sent);
        if (w <= 0) break;
        sent += (size_t)w;
    }
    close(in_pipe[1]);
    free(stdin_data);

    size_t cap = 1024, out_len = 0;
    char *out_buf = malloc(cap);
    if (!out_buf) die("malloc");
    out_buf[0] = '\0';

    while (true) {
        if (out_len + 512 > cap) {
            cap *= 2;
            out_buf = realloc(out_buf, cap);
            if (!out_buf) die("realloc");
        }
        ssize_t r = read(out_pipe[0], out_buf + out_len, cap - out_len - 1);
        if (r <= 0) break;
        out_len += (size_t)r;
        out_buf[out_len] = '\0';
    }
    close(out_pipe[0]);

    int status = 0;
    waitpid(pid, &status, 0);
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;

    if (code != 0) {
        char *nl = strchr(out_buf, '\n');
        if (nl) *nl = '\0';
        set_status(e, ";%c; failed (%d): %s", kind, code, out_buf[0] ? out_buf : "error");
        free(out_buf);
        free(cmd_copy);
        return false;
    }

    if (kind == 'x') {
        char *nl = strchr(out_buf, '\n');
        if (nl) *nl = '\0';
        set_status(e, ";x; ok: %s", out_buf[0] ? out_buf : "(no output)");
    } else if (kind == 'r') {
        push_undo(e);
        if (out_len > 0 && out_buf[out_len - 1] == '\n') {
            out_buf[--out_len] = '\0';
        }
        replace_range(e, r1, c1, r2, c2, out_buf);
        set_status(e, ";r; replaced with '%s'", cmd_str);
    }

    free(out_buf);
    free(cmd_copy);
    return true;
}

static bool save_file(Editor *e, const char *path) {
    const char *target = (path && *path) ? path : e->filepath;
    if (!target) {
        set_status(e, "No filename. Use ';save <path>'.");
        return false;
    }
    FILE *fp = fopen(target, "wb");
    if (!fp) {
        set_status(e, "Save failed: %s", strerror(errno));
        return false;
    }
    for (size_t i = 0; i < e->buf.line_count; i++) {
        fputs(e->buf.lines[i], fp);
        fputc('\n', fp);
    }
    fclose(fp);
    if (target != e->filepath) {
        free(e->filepath);
        e->filepath = xstrdup(target);
    }
    e->dirty = false;
    set_status(e, "Saved to %s", target);
    return true;
}

static int exec_single(Editor *e, char *cmd) {
    cmd = trim_ws(cmd);
    if (*cmd == '\0') return 0;

    if (strncmp(cmd, "x;", 2) == 0) {
        return run_external(e, 'x', cmd + 2) ? 0 : 1;
    }
    if (strncmp(cmd, "r;", 2) == 0) {
        return run_external(e, 'r', cmd + 2) ? 0 : 1;
    }

    char *sp = strpbrk(cmd, " \t");
    char *arg = NULL;
    if (sp) {
        *sp = '\0';
        arg = trim_ws(sp + 1);
    }

    if (strcmp(cmd, "save") == 0) {
        return save_file(e, arg) ? 0 : 1;
    }
    if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "quit!") == 0) {
        if (e->dirty && strcmp(cmd, "quit!") != 0) {
            set_status(e, "Unsaved changes! Use ';quit!' to discard or ';save' first.");
            return 1;
        }
        return 2;
    }
    if (strcmp(cmd, "copy") == 0) {
        int r1, c1, r2, c2;
        if (!get_selection(e, &r1, &c1, &r2, &c2)) {
            set_status(e, "Nothing selected to copy.");
            return 1;
        }
        free(e->clipboard);
        e->clipboard = extract_text(e, r1, c1, r2, c2);
        set_status(e, "Copied %d chars.", utf8_strlen(e->clipboard));
        return 0;
    }
    if (strcmp(cmd, "paste") == 0) {
        if (!e->clipboard || !*e->clipboard) {
            set_status(e, "Clipboard is empty.");
            return 1;
        }
        int r1, c1, r2, c2;
        if (get_selection(e, &r1, &c1, &r2, &c2)) {
            push_undo(e);
            replace_range(e, r1, c1, r2, c2, e->clipboard);
        } else {
            push_undo(e);
            replace_range(e, e->cursor_row, e->cursor_col, e->cursor_row, e->cursor_col, e->clipboard);
        }
        set_status(e, "Pasted.");
        return 0;
    }
    if (strcmp(cmd, "del") == 0) {
        if (delete_selection_if_any(e)) {
            set_status(e, "Deleted selection.");
            return 0;
        }
        push_undo(e);
        const char *line = e->buf.lines[e->cursor_row];
        int clen = utf8_strlen(line);
        if (e->cursor_col < clen) {
            size_t line_bytes = strlen(line);
            size_t b_start = utf8_char_to_byte(line, e->cursor_col);
            size_t b_end = utf8_char_to_byte(line, e->cursor_col + 1);
            size_t del_len = (b_end > b_start) ? (b_end - b_start) : 0;

            char *next = malloc(line_bytes - del_len + 1);
            if (!next) die("malloc");
            memcpy(next, line, b_start);
            memcpy(next + b_start, line + b_end, line_bytes - b_end + 1);
            buf_set_line(&e->buf, (size_t)e->cursor_row, next);
            free(next);
            e->dirty = true;
        } else if (e->cursor_row + 1 < (int)e->buf.line_count) {
            const char *nxt_line = e->buf.lines[e->cursor_row + 1];
            size_t tot = strlen(line) + strlen(nxt_line);
            char *joined = malloc(tot + 1);
            if (!joined) die("malloc");
            snprintf(joined, tot + 1, "%s%s", line, nxt_line);
            buf_set_line(&e->buf, (size_t)e->cursor_row, joined);
            free(joined);
            buf_delete_line(&e->buf, (size_t)e->cursor_row + 1);
            e->dirty = true;
        }
        set_status(e, "Deleted.");
        return 0;
    }
    if (strcmp(cmd, "undo") == 0) {
        do_undo(e);
        return 0;
    }

    set_status(e, "Unknown command: ';%s'", cmd);
    return 1;
}

static bool execute_command_line(Editor *e, const char *raw) {
    char **cmds = NULL;
    size_t count = split_commands(raw, &cmds);
    bool keep = true;
    for (size_t i = 0; i < count; i++) {
        int st = exec_single(e, cmds[i]);
        if (st == 2) {
            keep = false;
            break;
        }
        if (st == 1) {
            break;
        }
    }
    for (size_t i = 0; i < count; i++) free(cmds[i]);
    free(cmds);
    return keep;
}

static void load_file(Editor *e, const char *path) {
    if (!path) return;
    e->filepath = xstrdup(path);
    FILE *fp = fopen(path, "rb");
    if (!fp) return;

    buf_free(&e->buf);
    e->buf.line_cap = 64;
    e->buf.line_count = 0;
    e->buf.lines = calloc(e->buf.line_cap, sizeof(char *));
    if (!e->buf.lines) die("calloc");

    char *line = NULL;
    size_t cap = 0;
    ssize_t nread;
    while ((nread = getline(&line, &cap, fp)) != -1) {
        while (nread > 0 && (line[nread - 1] == '\n' || line[nread - 1] == '\r')) {
            line[--nread] = '\0';
        }
        buf_insert_line(&e->buf, e->buf.line_count, line);
    }
    free(line);
    fclose(fp);

    if (e->buf.line_count == 0) {
        buf_init(&e->buf);
    }
}

static void handle_escape_seq(Editor *e) {
    char seq[16];
    ssize_t n = read(STDIN_FILENO, &seq[0], 1);
    if (n <= 0 || seq[0] != '[') return;
    n = read(STDIN_FILENO, &seq[1], 1);
    if (n <= 0) return;

    if (seq[1] == 'A') move_cursor(e, -1, 0, false);
    else if (seq[1] == 'B') move_cursor(e, 1, 0, false);
    else if (seq[1] == 'C') move_cursor(e, 0, 1, false);
    else if (seq[1] == 'D') move_cursor(e, 0, -1, false);
    else if (seq[1] == '1') {
        char rest[8];
        if (read(STDIN_FILENO, rest, 3) == 3 && rest[0] == ';' && rest[1] == '2') {
            if (rest[2] == 'A') move_cursor(e, -1, 0, true);
            else if (rest[2] == 'B') move_cursor(e, 1, 0, true);
            else if (rest[2] == 'C') move_cursor(e, 0, 1, true);
            else if (rest[2] == 'D') move_cursor(e, 0, -1, true);
        }
    }
}

static Editor *g_editor = NULL;
static void on_term_signal(int sig) {
    (void)sig;
    if (g_editor) disable_raw_mode(g_editor);
    _exit(1);
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");

    Editor ed;
    memset(&ed, 0, sizeof(ed));
    buf_init(&ed.buf);
    set_status(&ed, "Ready. 'i' for INS, ';' for cmd, ^C to CMD/clear sel.");
    if (argc > 1) {
        load_file(&ed, argv[1]);
    }

    g_editor = &ed;
    signal(SIGTERM, on_term_signal);
    signal(SIGHUP, on_term_signal);

    enable_raw_mode(&ed);

    while (true) {
        clamp_cursor(&ed);
        draw_editor(&ed);

        unsigned char c = 0;
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n <= 0) break;

        if (c == CTRL_C) {
            if (ed.is_insert) {
                ed.is_insert = false;
                set_status(&ed, "Switched to CMD (^C)");
            } else if (ed.has_anchor) {
                ed.has_anchor = false;
                set_status(&ed, "Cleared selection (^C)");
            }
            continue;
        }

        if (c == 27) {
            handle_escape_seq(&ed);
            continue;
        }

        if (!ed.is_insert) {
            if (c == ';') {
                char cmdbuf[512];
                if (prompt_command(&ed, cmdbuf, sizeof(cmdbuf))) {
                    if (!execute_command_line(&ed, cmdbuf)) break;
                }
            } else if (c == 'i') {
                ed.is_insert = true;
                set_status(&ed, "Switched to INS (^C to return to CMD)");
            } else {
                set_status(&ed, "CMD: arrows, 'i' for INS, ';' for cmd, ^C to clear sel.");
            }
        } else {
            if (c == '\r' || c == '\n') {
                insert_newline(&ed);
            } else if (c == 127 || c == 8) {
                do_backspace(&ed);
            } else if (c >= 32 && c < 127) {
                char ch = (char)c;
                insert_utf8_char(&ed, &ch, 1);
            } else if (c >= 0x80) {
                unsigned char mb[8];
                size_t step = utf8_char_bytes(c);
                mb[0] = c;
                size_t got = 1;
                while (got < step) {
                    ssize_t r = read(STDIN_FILENO, &mb[got], 1);
                    if (r <= 0) break;
                    got++;
                }
                insert_utf8_char(&ed, (const char *)mb, got);
            }
        }
    }

    disable_raw_mode(&ed);
    buf_free(&ed.buf);
    free(ed.filepath);
    free(ed.clipboard);
    for (int i = 0; i < ed.undo_count; i++) buf_free(&ed.undo_stack[i].buf);
    return 0;
}
