/* What the agent does, as lines of a scrolling terminal: the reply as it streams, each command and the end of its
   output, context edits and retries. Used by headless runs (on stderr) and by the interactive session. */
#include "barec.h"

#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define SHOWN_LINES 6               /* of a command's output; the whole of it is in log/outputs */
#define FULL_HEAD 20                /* /tools full: the start of a long output, and its end */
#define FULL_TAIL 20

/* One color per role, as SGR parameters, so that a reply and a command's run are told apart at a glance: what you
   sent, the Markdown accents of a reply, its rails, the diff's added and removed lines, the reply's own text and
   mark, and a command with its output. 256-color indexes follow hax, which picked them to read on a dark and on a
   light background. */
static const Palette PALETTES[] = {
    {"95", "36", "2;36", "32", "31", "34", "33"},                                           /* 16 colors */
    {"38;5;173", "38;5;37", "38;5;66", "38;5;34", "38;5;160", "38;5;75", "38;5;185"},       /* 256, dark background */
    {"38;5;130", "38;5;30", "38;5;66", "38;5;28", "38;5;124", "38;5;25", "38;5;100"},       /* 256, light background */
};

#define RAIL_FIRST "\xe2\x94\x8c "  /* ┌ */
#define RAIL_MID "\xe2\x94\x82 "    /* │ */
#define RAIL_LAST "\xe2\x94\x94 "   /* └ */
#define RAIL_ONE "\xe2\x80\xba "    /* › */
#define THINK_MARK "\xe2\x94\x8a "  /* ┊, outside the interactive display */
#define REPLY_MARK "\xe2\x9d\xaf "  /* ❯, outside the interactive display */
#define USER_MARK "\xe2\x96\x8c"    /* ▌, outside the interactive display */

static bool light_background_env(void) {
    const char *fgbg = getenv("COLORFGBG");
    return fgbg && (ends_with(fgbg, ";7") || ends_with(fgbg, ";15"));
}

void render_set_theme(Renderer *r, int theme) {
    int count = (int)(sizeof PALETTES / sizeof *PALETTES);
    r->theme = theme >= 0 && theme < count ? theme : 0;
    r->palette = PALETTES[r->theme];
    if (!r->display) return;
#define ROLE_OVERRIDE(role) if (r->display->role) r->palette.role = r->display->role;
    COLOR_ROLES(ROLE_OVERRIDE)
#undef ROLE_OVERRIDE
}

void render_init(Renderer *r, FILE *out, const DisplayConfig *display) {
    memset(r, 0, sizeof *r);
    r->out = out;
    r->display = display;               /* borrowed: the front end keeps it until rendering is done */
    const char *term = getenv("TERM"), *colorterm = getenv("COLORTERM");
    r->wide = (term && strstr(term, "256color")) || (colorterm && *colorterm);
    r->color = isatty(fileno(out)) && !getenv("NO_COLOR") && term && strcmp(term, "dumb");
    r->theme_auto = !display || display->theme == DISPLAY_THEME_AUTO;
    int theme = 0;
    if (r->wide) {
        if (display && display->theme == DISPLAY_THEME_DARK) theme = 1;
        else if (display && display->theme == DISPLAY_THEME_LIGHT) theme = 2;
        else theme = light_background_env() ? 2 : 1;
    }
    render_set_theme(r, theme);
    r->tools = TOOLS_TAIL;
    r->show_thinking = true;
    r->markdown = isatty(fileno(out));    /* a person reads it; a pipe or a file gets the text as written */
}

static const Palette *pal(const Renderer *r) {
    return &r->palette;
}

static int osc_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Parse one xterm background reply, including a partial one. Components may have 1-4 hex digits; both BEL and ST
   terminators are accepted. The integer luma threshold is middle gray, with no floating-point or allocation needed. */
int osc11_theme(const char *data, size_t len, size_t *used) {
    static const char prefix[] = "\x1b]11;rgb:";
    if (used) *used = 0;
    if (!data) return OSC11_INVALID;
    size_t at = 0;
    for (; at < sizeof prefix - 1; at++) {
        if (at == len) return OSC11_INCOMPLETE;
        if (data[at] != prefix[at]) return OSC11_INVALID;
    }
    unsigned long rgb[3];
    for (int i = 0; i < 3; i++) {
        unsigned long value = 0;
        int digits = 0;
        while (at < len && digits < 4 && osc_hex(data[at]) >= 0) {
            value = value * 16 + (unsigned)osc_hex(data[at]);
            at++;
            digits++;
        }
        if (at < len && osc_hex(data[at]) >= 0) return OSC11_INVALID;
        if (!digits) return at == len ? OSC11_INCOMPLETE : OSC11_INVALID;
        if (at == len) return OSC11_INCOMPLETE;
        if (i < 2) {
            if (data[at] != '/') return OSC11_INVALID;
            at++;
        }
        unsigned long max = (1UL << (4 * digits)) - 1;
        rgb[i] = value * 65535UL / max;
    }
    if (data[at] == '\a') at++;
    else {
        if (data[at] != '\x1b') return OSC11_INVALID;
        at++;
        if (at == len) return OSC11_INCOMPLETE;
        if (data[at] != '\\') return OSC11_INVALID;
        at++;
    }
    if (used) *used = at;
    unsigned long luma = (2126 * rgb[0] + 7152 * rgb[1] + 722 * rgb[2]) / 10000;
    return luma >= 32768 ? OSC11_LIGHT : OSC11_DARK;
}

void render_write(Renderer *r, const char *text) {
    for (const char *p = text; *p;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len) fwrite(p, 1, len, r->out);
        r->midline = len != 0;
        if (!nl) break;
        fputc('\n', r->out);
        r->midline = false;
        p = nl + 1;
    }
}

/* ---- the working row ----------------------------------------------------------------------------------------
   It has no newline: the next output takes its place. While libcurl waits for a server's first byte it calls back
   about once a second, too seldom to animate from, so a thread of its own redraws the row. It draws only while the
   row is up, and the row is taken down under the same lock before anything else is written. */
static pthread_mutex_t spin_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t spin_wake = PTHREAD_COND_INITIALIZER;
static pthread_t spin_thread;
static bool spin_started, spin_stop;
static Renderer *spin_r;

static const char *const FRAMES[] = {"\xe2\xa0\x8b", "\xe2\xa0\x99", "\xe2\xa0\xb9", "\xe2\xa0\xb8",
                                     "\xe2\xa0\xbc", "\xe2\xa0\xb4", "\xe2\xa0\xa6", "\xe2\xa0\xa7",
                                     "\xe2\xa0\x87", "\xe2\xa0\x8f"};     /* ⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏ */
#define FRAME_S 0.08
#define SHOW_ELAPSED_S 10           /* a short wait needs no clock */

/* The row as it is now; with the lock held. */
static void draw_busy(Renderer *r) {
    double now = mono_s(), took = now - r->busy_since;
    const char *frame = FRAMES[(long)(now / FRAME_S) % 10];
    char elapsed[32] = "";
    if (took >= 60) snprintf(elapsed, sizeof elapsed, " %dm %02ds", (int)took / 60, (int)took % 60);
    else if (took >= SHOW_ELAPSED_S) snprintf(elapsed, sizeof elapsed, " %ds", (int)took);
    fputc('\r', r->out);
    fprintf(r->out, "\033[2m%s %s%s\033[0m\033[K", frame, r->busy, elapsed);
    fflush(r->out);
}

static void *spin(void *arg) {
    (void)arg;
    pthread_mutex_lock(&spin_lock);
    while (!spin_stop) {
        if (spin_r && spin_r->busy) draw_busy(spin_r);
        struct timespec until;
        clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += (long)(FRAME_S * 1e9);
        if (until.tv_nsec >= 1000000000L) until.tv_sec++, until.tv_nsec -= 1000000000L;
        pthread_cond_timedwait(&spin_wake, &spin_lock, &until);
    }
    pthread_mutex_unlock(&spin_lock);
    return NULL;
}

static void spin_start(Renderer *r) {
    spin_r = r;
    if (spin_started) return;
    /* Ctrl-C and the rest are the main thread's: they interrupt its waits */
    sigset_t all, before;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    spin_started = pthread_create(&spin_thread, NULL, spin, NULL) == 0;
    pthread_sigmask(SIG_SETMASK, &before, NULL);
}

void render_stop(Renderer *r) {
    if (spin_started) {
        pthread_mutex_lock(&spin_lock);
        spin_stop = true;
        pthread_cond_signal(&spin_wake);
        pthread_mutex_unlock(&spin_lock);
        pthread_join(spin_thread, NULL);
        spin_started = spin_stop = false;
    }
    if (spin_r == r) spin_r = NULL;
    if (r->md.len || r->held.len) render_close_line(r);  /* stopping must not drop the last held-back text */
    sb_free(&r->md);
}

static void unbusy(Renderer *r) {
    if (!r->busy) return;
    pthread_mutex_lock(&spin_lock);
    fputs("\r\033[K", r->out);
    r->busy = NULL;
    pthread_mutex_unlock(&spin_lock);
}

void render_busy(Renderer *r, const char *label) {
    if (!r->live || !r->color || r->midline || (r->busy && !strcmp(r->busy, label))) return;
    if (!r->busy && r->block != BLOCK_TOOL) render_pad(r);  /* where the next block will start */
    if (r->animate) spin_start(r);
    pthread_mutex_lock(&spin_lock);
    if (r->busy && !r->animate) fputs("\r\033[K", r->out);
    if (!r->busy) r->busy_since = mono_s();         /* working, then thinking: one wait, one clock */
    r->busy = label;
    if (r->animate) draw_busy(r);
    else {
        fprintf(r->out, "\033[2m%s\033[0m", label);
    }
    fflush(r->out);
    pthread_mutex_unlock(&spin_lock);
}

static void raw_flush(Renderer *r);

void render_close_line(Renderer *r) {
    render_markdown_flush(r);
    unbusy(r);
    raw_flush(r);
    if (r->midline) fputs(r->color && r->thinking ? "\033[0m\n" : "\n", r->out);
    if (r->midline) r->newlines = 1;
    r->midline = r->thinking = false;
    r->col = 0;
    fflush(r->out);
}

void render_dim(Renderer *r, const char *text) {
    render_close_line(r);
    char *clean = strip_controls(text);         /* a server's error, a title */
    if (r->color) fputs("\033[2m", r->out);
    render_write(r, clean);
    free(clean);
    if (r->color) fputs("\033[0m", r->out);
    fputc('\n', r->out);
    r->midline = false;
    render_shown(r);
    fflush(r->out);
}

void render_shown(Renderer *r) {
    r->newlines = 1;
}

void render_pad(Renderer *r) {
    unbusy(r);
    render_close_line(r);
    if (r->newlines == 1) fputc('\n', r->out);
    if (r->newlines) r->newlines = 2;
    fflush(r->out);
}

/* A block of another kind (or another command, or note) starts after a blank line. */
static void begin_block(Renderer *r, int kind) {
    unbusy(r);
    if (r->block == kind && kind != BLOCK_TOOL && kind != BLOCK_NOTE) return;
    render_close_line(r);
    if (r->block != BLOCK_NONE) render_pad(r);
    r->block = kind;
    r->fresh = true;
    r->filter = (ControlFilter){0};     /* a sequence left open does not go on in another block */
}

char *render_user_mark(const Renderer *r, bool for_readline) {
    if (!r->color) return xstrdup("> ");
    /* readline counts what is between \001 and \002 as taking no room on the screen */
    const char *open = for_readline ? "\001" : "", *close = for_readline ? "\002" : "";
    const char *mark = r->interactive ? ">" : USER_MARK;
    return fmt("%s\033[%sm%s%s%s\033[0m%s ", open, pal(r)->user, close, mark, open, close);
}

char *kfmt(double n) {
    if (n >= 1e6) return fmt("%.1fM", n / 1e6);
    if (n >= 1e3) return fmt("%.1fK", n / 1e3);
    return fmt("%lld", (long long)n);
}

/* What a context edit did: "120 -> 40 items". */
char *edit_note(const cJSON *data) {
    return fmt("%d \xe2\x86\x92 %d items", (int)jnum(data, "items_before", 0), (int)jnum(data, "items_after", 0));
}

/* ---- text from outside -----------------------------------------------------------------------------------------
   What the model, a server or a command wrote must not drive the terminal: an escape sequence in it could write the
   clipboard, clear the screen or break the lines drawn around it. */
enum { CF_TEXT, CF_ESC, CF_CSI, CF_STRING };

/* A byte outside an escape sequence. C1 controls go in both their forms, the UTF-8 one (0xc2, then 0x80-0x9f) and the
   bare byte, so a byte that continues no character is dropped and 0xc2 waits for the one after it. */
static void filter_text(ControlFilter *f, unsigned char c, sb *out) {
    bool tail = c >= 0x80 && c < 0xc0, after_c2 = f->c2;
    f->c2 = false;
    if (after_c2 && tail) {
        if (c < 0xa0) return;
        sb_addc(out, '\xc2');
    } else if (tail) {
        if (!f->tail) return;
        f->tail--;
    } else {
        f->tail = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c > 0xc2 ? 1 : 0;
        f->c2 = c == 0xc2;
        if (f->c2 || (c < 0x20 && c != '\n' && c != '\t') || c == 0x7f) return;
    }
    sb_addc(out, (char)c);
}

/* Adds text to out without its control sequences and characters; newlines and tabs stay. *f, zeroed to begin with,
   carries a sequence cut between two pieces. A newline ends any sequence: what follows is harmless without the start,
   and an unfinished one must not hide the rest of the text. */
void strip_feed(ControlFilter *f, const char *text, size_t n, sb *out) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)text[i];
        if (c == 0x1b) *f = (ControlFilter){.state = CF_ESC};      /* also in a sequence: ESC \ is how a string ends */
        else if (c == '\n' || f->state == CF_TEXT || (f->state != CF_STRING && c >= 0x80)) {
            f->state = CF_TEXT;
            filter_text(f, c, out);
        } else if (f->state == CF_ESC) {
            if (c == '[') f->state = CF_CSI;
            else if (c && strchr("]PX^_", c)) f->state = CF_STRING; /* OSC, DCS, SOS, PM, APC */
            else if (c >= 0x30) f->state = CF_TEXT;                 /* below: an intermediate byte, more comes */
        } else if (f->state == CF_CSI ? c >= 0x40 : c == '\a') {
            f->state = CF_TEXT;
        }
    }
}

/* A whole text through the filter, for a line of its own: tabs become spaces, so that its width can be counted. */
char *strip_controls(const char *s) {
    ControlFilter f = {0};
    sb clean;
    sb_init(&clean);
    strip_feed(&f, s, strlen(s), &clean);
    char *out = str_replace(clean.s, "\t", "    ");
    sb_free(&clean);
    return out;
}

/* ---- diffs: a display-only guess at bash output, as hax's diff_line_classify -------------------------------- */
enum { LINE_PLAIN, LINE_HEADER, LINE_HUNK, LINE_ADD, LINE_DEL };

static bool hunk_header(const char *line) {
    return starts_with(line, "@@ -") && strstr(line + 4, " +") && strstr(line + 4, " @@");
}

/* Only output with a hunk header or a git file header is a diff: a list of "- item" lines is not. */
static bool is_diff(char **lines, int n) {
    for (int i = 0; i < n; i++)
        if (hunk_header(lines[i]) || starts_with(lines[i], "diff --git ")) return true;
    return false;
}

static int classify(const char *line, bool *in_hunk) {
    if (starts_with(line, "diff --git ")) {
        *in_hunk = false;
        return LINE_HEADER;
    }
    if (hunk_header(line)) {
        *in_hunk = true;
        return LINE_HUNK;
    }
    if (!*in_hunk) {
        static const char *const heads[] = {"--- ", "+++ ", "index ", "new file", "deleted file", "similarity ",
                                            "rename ", "old mode", "new mode", NULL};
        for (int i = 0; heads[i]; i++)
            if (starts_with(line, heads[i])) return LINE_HEADER;
        return LINE_PLAIN;
    }
    if (line[0] == '+') return LINE_ADD;
    if (line[0] == '-') return LINE_DEL;
    if (line[0] == '\\') return LINE_HUNK;
    if (line[0] && line[0] != ' ') *in_hunk = false;                    /* past the hunk: "[exit 0, 0.1s]" */
    return LINE_PLAIN;
}

/* ---- streaming --------------------------------------------------------------------------------------------- */
static int columns(const Renderer *r);

/* Draws the first n bytes of the held-back reply text. Each piece is a whole Markdown document, so it starts where
   no block of the one before can go on. */
static void md_draw(Renderer *r, size_t n) {
    char *text = xstrndup(r->md.s, n);
    memmove(r->md.s, r->md.s + n, r->md.len - n + 1);
    r->md.len -= n;
    r->md_scan = r->md_scan > n ? r->md_scan - n : 0;
    int cols = columns(r);
    const char *mark = r->color && !r->interactive ? REPLY_MARK : NULL;
    MdLook look = {.color = r->color, .accent = pal(r)->chrome, .rail = pal(r)->rail,
                   .base = r->color ? pal(r)->reply : NULL, .mark = mark, .width = cols};
    int reserved = look.mark ? (int)utf8_len(look.mark) : 0;
    if (cols > reserved) look.width = cols - reserved;   /* the mark takes the first columns */
    char *out = markdown_render(text, n, &look);
    if (*out) {
        r->md_drawing = true;       /* what begin_block closes is the line before, not the rest of this text */
        begin_block(r, BLOCK_TEXT);
        if (!r->fresh) render_pad(r);
        r->md_drawing = false;
        r->fresh = false;
        fputs(out, r->out);
        r->midline = false;
        r->newlines = 1;
        fflush(r->out);
    }
    free(out);
    free(text);
}

void render_markdown_flush(Renderer *r) {
    if (r->md_drawing) return;
    if (r->md.len) md_draw(r, r->md.len);
    r->md_scan = 0;
    r->md_fence = 0;
    r->md_blank = false;
}

/* A fence line opens or closes a code block: up to three spaces, then three or more ` or ~. */
static void md_fence_line(Renderer *r, const char *line, size_t len) {
    size_t i = 0;
    while (i < 3 && i < len && line[i] == ' ') i++;
    char c = i < len ? line[i] : 0;
    if (c != '`' && c != '~') return;
    size_t run = 0;
    while (i + run < len && line[i + run] == c) run++;
    if (run < 3) return;
    if (!r->md_fence) {
        r->md_fence = c;
        r->md_fence_len = run;
        return;
    }
    if (c != r->md_fence || run < r->md_fence_len) return;
    for (size_t k = i + run; k < len; k++)
        if (line[k] != ' ' && line[k] != '\t' && line[k] != '\r') return;
    r->md_fence = 0;
}

/* Reply text is held back until its block is whole: a blank line, then a line that starts at the margin, outside a
   code block. Then all before that line is drawn. */
static void md_feed(Renderer *r, const char *delta) {
    if (delta[strspn(delta, " \t\r\n")]) r->said = true;
    sb_adds(&r->md, delta);
    size_t cut = 0;
    for (;;) {
        size_t at = r->md_scan;
        char first = at < r->md.len ? r->md.s[at] : 0;
        if (first && r->md_blank && !r->md_fence && !strchr(" \t\r\n", first)) cut = at;
        const char *nl = memchr(r->md.s + at, '\n', r->md.len - at);
        if (!nl) break;
        size_t len = (size_t)(nl - (r->md.s + at));
        md_fence_line(r, r->md.s + at, len);
        r->md_blank = r->md.s[at + strspn(r->md.s + at, " \t\r")] == '\n';
        r->md_scan = at + len + 1;
    }
    if (cut) md_draw(r, cut);
}

static void raw_write(Renderer *r, const char *text, size_t len, bool thinking) {
    if (!len) return;
    bool reply_color = !thinking && r->color && r->interactive;
    if (reply_color) fprintf(r->out, "\033[0;%sm", pal(r)->reply);
    fwrite(text, 1, len, r->out);
    if (reply_color) fputs("\033[0m", r->out);
}

/* Raw replies and reasoning stream at the margin in the interactive display. */
static void stream_raw(Renderer *r, const char *delta, bool thinking) {
    for (const char *p = delta; *p;) {
        bool continuing = r->midline;
        size_t len = strcspn(p, "\n");
        if (!continuing && (len || !r->interactive) && thinking && r->color) {
            if (r->interactive) fputs("\033[0;2;3m", r->out);
            else fprintf(r->out, "\033[%sm" THINK_MARK "\033[0;2;3m", pal(r)->rail);
        }
        raw_write(r, p, len, thinking);
        p += len;
        r->midline = *p != '\n';
        if (*p == '\n') {
            if (thinking && r->color && (continuing || len || !r->interactive)) fputs("\033[0m\n", r->out);
            else fputc('\n', r->out);
            p++;
            r->midline = false;
        }
    }
}

/* The columns raw text has on a terminal, beside the thinking mark; 0 when not a terminal: nothing is wrapped. */
static int raw_width(const Renderer *r, bool thinking) {
    int cols = columns(r), mark = thinking && r->color && !r->interactive ? (int)utf8_len(THINK_MARK) : 0;
    return cols > mark ? cols - mark : 0;
}

/* The held word goes to out: on the line as it is, or on the next one when it would cross the terminal's edge. */
static void held_out(Renderer *r, int width, sb *out) {
    if (!r->held.len) return;
    const char *word = r->held.s + strspn(r->held.s, " ");
    int cols = (int)utf8_len(r->held.s);
    if (width > 0 && *word && r->col && r->col + cols > width) {
        sb_addc(out, '\n');
        sb_adds(out, word);
        r->col = (int)utf8_len(word);
    } else {
        sb_adds(out, r->held.s);
        r->col += cols;
    }
    sb_free(&r->held);                  /* allocated only while a word waits: not every front end calls render_stop */
}

/* Raw text is shown as it comes. Only the word still coming is held back, so that the terminal does not cut it at
   its edge: where it goes is known when it ends. Returns what can be shown now; the caller frees it. */
static char *wrap_feed(Renderer *r, const char *text, int width) {
    sb out;
    sb_init(&out);
    for (const char *p = text; *p; p++) {
        if (*p == '\n') {
            held_out(r, width, &out);
            sb_addc(&out, '\n');
            r->col = 0;
            continue;
        }
        if (*p == ' ' && r->held.len && r->held.s[r->held.len - 1] != ' ') held_out(r, width, &out);
        sb_addc(&r->held, *p);
    }
    if (width <= 0) held_out(r, width, &out);
    return sb_take(&out);
}

/* The end of a block: the last word has no space after it to send it out. */
static void raw_flush(Renderer *r) {
    sb out;
    sb_init(&out);
    held_out(r, raw_width(r, r->thinking), &out);
    stream_raw(r, out.s, r->thinking);
    sb_free(&out);
}

/* What is left of a raw piece without its control sequences: also when stderr is a file or a pipe, as with a command's
   output, because a log of the run is read in a terminal later. The bytes as written are in the session. */
static void stream_clean(Renderer *r, const char *piece, bool thinking) {
    if (r->fresh) piece += strspn(piece, "\n");                /* the blank line is the renderer's */
    if (!*piece) return;
    r->fresh = false;
    if (!thinking) r->said = true;
    r->thinking = thinking;
    char *text = wrap_feed(r, piece, raw_width(r, thinking));
    if (!*text) {
        free(text);
        return;
    }
    size_t len = strlen(text), trailing = 0;
    while (trailing < len && text[len - 1 - trailing] == '\n') trailing++;
    r->newlines = trailing == len ? r->newlines + (int)trailing : (int)trailing;
    stream_raw(r, text, thinking);
    if (r->midline) r->newlines = 0;
    fflush(r->out);
    free(text);
}

static void stream_piece(Renderer *r, const char *delta, bool thinking) {
    if (!delta || !*delta) return;
    if (!thinking && r->markdown) {
        md_feed(r, delta);
        return;
    }
    if (thinking) render_markdown_flush(r);     /* the reply so far comes before it */
    if (thinking && !r->show_thinking) {
        render_busy(r, "thinking\xe2\x80\xa6");
        return;
    }
    begin_block(r, thinking ? BLOCK_THINK : BLOCK_TEXT);
    sb clean;
    sb_init(&clean);
    strip_feed(&r->filter, delta, strlen(delta), &clean);
    stream_clean(r, clean.s, thinking);
    sb_free(&clean);
}

/* ---- a command's output -------------------------------------------------------------------------------------- */
typedef struct {
    const char *text;
    int kind;                       /* LINE_*, or -1 for a note of what was left out */
} Row;

static int columns(const Renderer *r) {
    struct winsize ws;
    int fd = fileno(r->out);
    return fd >= 0 && ioctl(fd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 ? ws.ws_col : 0;
}

static void show_row(Renderer *r, const Row *row, size_t at, size_t n, size_t width) {
    char *cut = utf8_clip(row->text, width);
    const Palette *p = pal(r);
    const char *style = row->kind == LINE_ADD    ? p->add
                        : row->kind == LINE_DEL  ? p->del
                        : row->kind == LINE_HUNK ? p->chrome
                        : row->kind == LINE_HEADER ? "1"
                                                   : "2";
    if (!r->color) {
        fprintf(r->out, "  %s\n", cut);
    } else if (r->interactive) {
        fprintf(r->out, "  \033[0;%sm%s\033[0m\n", style, cut);
    } else {
        const char *rail = n == 1 ? RAIL_ONE : at == 0 ? RAIL_FIRST : at + 1 == n ? RAIL_LAST : RAIL_MID;
        fprintf(r->out, "\033[2;%sm%s\033[0;%sm%s\033[0m\n", p->tool, rail, style, cut);
    }
    free(cut);
}

static void show_result(Renderer *r, const char *result) {
    render_close_line(r);
    /* the model's copy starts with "$ command": the person has just seen that line */
    const char *body = result;
    if (starts_with(body, "$ ")) body += strcspn(body, "\n") + (body[strcspn(body, "\n")] == '\n');
    char *clean = strip_controls(body);
    int n = 0;
    for (const char *p = clean; *p; p += strcspn(p, "\n") + (p[strcspn(p, "\n")] == '\n')) n++;
    char **lines = xreallocarray(NULL, (size_t)n + 1, sizeof *lines);
    int *kinds = xreallocarray(NULL, (size_t)n + 1, sizeof *kinds);
    n = 0;
    for (char *p = clean; *p; n++) {
        size_t len = strcspn(p, "\n");
        lines[n] = p;
        p += len;
        if (*p) *p++ = 0;
    }
    bool diff = r->color && is_diff(lines, n), in_hunk = false;
    for (int i = 0; i < n; i++) kinds[i] = diff ? classify(lines[i], &in_hunk) : LINE_PLAIN;

    /* which lines: the end of the output, or in full its start and end, or none */
    int head = 0, skip = 0;
    if (r->tools == TOOLS_BRIEF) skip = n;
    else if (r->tools == TOOLS_TAIL) skip = n > SHOWN_LINES ? n - SHOWN_LINES : 0;
    else if (!diff && n > FULL_HEAD + FULL_TAIL) head = FULL_HEAD, skip = n - FULL_HEAD - FULL_TAIL;
    Row *rows = xreallocarray(NULL, (size_t)n + 2, sizeof *rows);
    size_t k = 0;
    char *note = NULL;
    for (int i = 0; i < head; i++) rows[k++] = (Row){lines[i], kinds[i]};
    if (skip && r->tools == TOOLS_BRIEF) note = fmt("\xe2\x80\xa6 %d line%s of output", skip, skip == 1 ? "" : "s");
    else if (skip && head) note = fmt("\xe2\x80\xa6 %d more line%s \xe2\x80\xa6", skip, skip == 1 ? "" : "s");
    else if (skip) note = fmt("\xe2\x80\xa6 %d more line%s above", skip, skip == 1 ? "" : "s");
    if (note) rows[k++] = (Row){note, -1};
    for (int i = head + skip; i < n; i++) rows[k++] = (Row){lines[i], kinds[i]};

    int cols = r->color ? columns(r) : 0;
    int available = cols - 2;
    size_t width = cols > 22 && available > 0 && available < 200 ? (size_t)available : 200;
    for (size_t i = 0; i < k; i++) show_row(r, &rows[i], i, k, width);
    if (k) render_shown(r);
    fflush(r->out);
    free(note);
    free(rows);
    free(kinds);
    free(lines);
    free(clean);
}

void render_event(void *ctx, const char *kind, const cJSON *data) {
    Renderer *r = ctx;
    if (!strcmp(kind, "text") || !strcmp(kind, "reasoning")) {
        stream_piece(r, jstr(data, "delta"), kind[0] == 'r');
    } else if (!strcmp(kind, "tool_start")) {
        begin_block(r, BLOCK_TOOL);
        const char *name = jstr(data, "name"), *command = jstr(jobj(data, "args"), "command");
        char *raw = command ? xstrdup(command) : json_dump(jobj(data, "args"), 0), *text = strip_controls(raw);
        size_t first = strcspn(text, "\n");
        bool more = text[first] != 0;
        text[first] = 0;
        char *cut = utf8_clip(text, 200);
        if (r->color && r->interactive)
            fprintf(r->out, "\033[1;%sm[%s]\033[0m %s%s\n", pal(r)->tool,
                    name && !strcmp(name, "bash") ? "bash" : "tool", cut, more ? " \xe2\x80\xa6" : "");
        else if (r->color)
            fprintf(r->out, "\033[1;%sm$\033[0m %s%s\n", pal(r)->tool, cut, more ? " \xe2\x80\xa6" : "");
        else fprintf(r->out, "$ %s%s\n", cut, more ? " \xe2\x80\xa6" : "");
        render_shown(r);
        fflush(r->out);
        free(cut);
        free(text);
        free(raw);
        if (!cJSON_IsNull(jobj(data, "output")) && jobj(data, "output")) render_busy(r, "running\xe2\x80\xa6");
    } else if (!strcmp(kind, "tool_result")) {
        show_result(r, jstr(data, "result") ? jstr(data, "result") : "");
        r->block = BLOCK_TOOL_DONE;
        render_busy(r, "working\xe2\x80\xa6");      /* the model is called again with what the command said */
    } else if (!strcmp(kind, "transcript_edit")) {
        char *note = edit_note(data), *line = fmt("context edited: %s", note);
        begin_block(r, BLOCK_NOTE);
        render_dim(r, line);
        free(line);
        free(note);
        render_busy(r, "working\xe2\x80\xa6");
    } else if (!strcmp(kind, "retry")) {
        char *line = fmt("%s; retrying in %.1fs", jstr(data, "reason") ? jstr(data, "reason") : "the call failed",
                         jnum(data, "wait_s", 0));
        begin_block(r, BLOCK_NOTE);
        render_dim(r, line);
        free(line);
        render_busy(r, "working\xe2\x80\xa6");
    }
}

/* The line under a finished turn: model, context used, tokens of the session. */
char *status_text(Agent *a) {
    double in = (double)meta_int(a, "input_tokens"), last = (double)meta_int(a, "last_context_tokens");
    double window = jnum(a->cfg, "context_window", 0);
    char *cached = in > 0 ? fmt(" (%.0f%% cached)", 100 * (double)meta_int(a, "cached_tokens") / in) : xstrdup("");
    char *k_last = kfmt(last), *k_win = kfmt(window), *k_in = kfmt(in);
    char *k_out = kfmt((double)meta_int(a, "output_tokens"));
    char *used = window > 0 ? fmt("%s/%s (%.0f%%)", k_last, k_win, 100 * last / window) : xstrdup(k_last);
    const char *model = jstr(a->cfg, "model") ? jstr(a->cfg, "model") : "";
    if (model[0] == '/') model = path_base(model);      /* a model file a local server was started with */
    char *out = fmt("%s \xc2\xb7 context %s \xc2\xb7 session in %s%s out %s", model, used, k_in, cached, k_out);
    free(cached);
    free(k_last);
    free(k_win);
    free(k_in);
    free(k_out);
    free(used);
    return out;
}
