/* The reply's Markdown as terminal lines: md4c (vendor/) parses, the callbacks here draw. Marks give way to what
   they mean: bold, italic, a colored code span, bullets, a rail beside code and quotes, a table in columns. A line
   too long for a terminal of known width breaks between words and keeps its indent; code and tables are left to the
   terminal. Without color the structure stays and the styles go. */
#include "barec.h"

#include <stdlib.h>
#include <string.h>

#include "../vendor/md4c.h"

#define MAX_DEPTH 32                /* deeper nesting is drawn at this depth */
#define CODE_RAIL "\xe2\x96\x8e "   /* ▎ */
#define QUOTE_RAIL "\xe2\x94\x82 "  /* │ */
#define BULLET "\xe2\x80\xa2 "      /* • */
#define HR_MAX 80

typedef struct {
    int kind;                       /* MD_BLOCK_QUOTE or MD_BLOCK_LI */
    char *marker;                   /* an item's bullet or number, until its first line has shown it */
    size_t width;                   /* the room the marker takes: the item's next lines are indented by it */
    bool tight;                     /* the item's list is tight: no blank line between its blocks */
} Container;

typedef struct {
    bool tight;
    unsigned next;                  /* the number of the next item; 0 for a bulleted list */
} List;

typedef struct {
    sb cells;                       /* the row's cells, each ending in a 0 byte */
    int n;
    bool head;
} Row;

typedef struct {
    sb out;
    const MdLook *look;
    Container c[MAX_DEPTH];
    int depth;
    List lists[MAX_DEPTH];
    int nlists;
    bool col0;                      /* at the start of a line */
    int col;                        /* columns drawn on this line, after the reply's mark */
    /* the last space on this line, where it can still break: out is not shown until the reply's block is whole */
    bool has_brk;
    size_t brk;                     /* its offset in out */
    int brk_col;                    /* the columns before it */
    char brk_sgr[64];               /* the style there */
    bool any;                       /* something has been drawn */
    bool fresh;                     /* in a container that has drawn nothing yet: no blank line before its block */
    bool code_block;
    int bold, italic, underline, strike, code, heading;
    char sgr[64];                   /* the style the terminal has now */
    /* a link: what it says, to leave out an address that only repeats it */
    sb link_text;
    char *href;
    bool autolink;
    int in_link;
    /* a table, drawn when it ends */
    Row *rows;
    int nrows, ncols;
    MD_ALIGN *align;
    sb cell;
    bool in_cell;
} Md;

/* ---- styles ---------------------------------------------------------------------------------------------------- */
/* The terminal's style is remembered only to skip repeating it. */
static void sgr_set(Md *m, const char *sgr) {
    snprintf(m->sgr, sizeof m->sgr, "%s", sgr);
}

/* A style too long for the buffer is drawn as plain rather than cut into a different one. */
static void style_now(Md *m, bool force) {
    if (!m->look->color) return;
    char want[sizeof m->sgr];
    bool accent = m->heading || m->code;
    const char *hue = accent ? m->look->accent : m->look->base;    /* an accent keeps its own color, not the reply's */
    int n = snprintf(want, sizeof want, "0%s%s%s%s%s%s", m->bold || m->heading ? ";1" : "", m->italic ? ";3" : "",
                     m->underline ? ";4" : "", m->strike ? ";9" : "", hue ? ";" : "", hue ? hue : "");
    if (n < 0 || (size_t)n >= sizeof want) snprintf(want, sizeof want, "0");
    if (!force && !strcmp(want, m->sgr)) return;
    if (!strcmp(want, "0") && (!*m->sgr || !strcmp(m->sgr, "0"))) {
        sgr_set(m, "0");
        return;
    }
    sb_addf(&m->out, "\033[%sm", want);
    sgr_set(m, want);
}

static void wrap_if_over(Md *m);

static void colored(Md *m, const char *color, const char *text) {
    if (m->look->color) sb_addf(&m->out, "\033[0;%sm%s\033[0m", color, text);
    else sb_adds(&m->out, text);
    sgr_set(m, "0");
    m->col += (int)utf8_len(text);
    wrap_if_over(m);
}

/* ---- lines ----------------------------------------------------------------------------------------------------- */
/* What starts a line: the reply's mark, a rail for each quote, an item's marker on its first line and its indent
   after. */
static void line_prefix(Md *m) {
    m->has_brk = false;
    if (m->look->mark) colored(m, m->look->base ? m->look->base : "0", m->look->mark);
    m->col = 0;                                 /* the look's width is what is left beside the mark */
    for (int i = 0; i < m->depth; i++) {
        Container *c = &m->c[i];
        if (c->kind == MD_BLOCK_QUOTE) {
            colored(m, m->look->rail, QUOTE_RAIL);
        } else if (c->marker) {
            colored(m, m->look->accent, c->marker);
            free(c->marker);
            c->marker = NULL;
        } else {
            for (size_t k = 0; k < c->width; k++) sb_addc(&m->out, ' ');
            m->col += (int)c->width;
        }
    }
    if (m->code_block) colored(m, m->look->rail, CODE_RAIL);
    m->col0 = false;
}

static void line_start(Md *m) {
    line_prefix(m);
    style_now(m, true);
}

static void newline(Md *m) {
    if (m->look->color && strcmp(m->sgr, "0") && *m->sgr) sb_adds(&m->out, "\033[0m");
    sgr_set(m, "0");
    sb_addc(&m->out, '\n');
    m->col0 = true;
    m->col = 0;
    m->has_brk = false;
}

/* The line is too long and has a space to break at: what follows that space moves to a line of its own, in the
   style it had there. A word longer than the line is left to the terminal. */
static void wrap_if_over(Md *m) {
    if (!m->has_brk || m->look->width <= 0 || m->col <= m->look->width) return;
    char *tail = xstrdup(m->out.s + m->brk + 1);
    char now[sizeof m->sgr], then[sizeof m->brk_sgr];
    snprintf(now, sizeof now, "%s", m->sgr);
    snprintf(then, sizeof then, "%s", m->brk_sgr);
    int moved = m->col - m->brk_col - 1;
    m->out.len = m->brk;
    m->out.s[m->brk] = 0;
    sgr_set(m, then);
    newline(m);
    line_prefix(m);
    if (m->look->color && strcmp(then, "0")) sb_addf(&m->out, "\033[%sm", then);
    sb_adds(&m->out, tail);
    sgr_set(m, now);
    m->col += moved;
    free(tail);
}

/* Text of one line. Code keeps its lines as written: a break would change what is copied from it. */
static void put_run(Md *m, const char *text, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (text[i] == ' ' && !m->code_block) {
            m->has_brk = true;
            m->brk = m->out.len;
            m->brk_col = m->col;
            snprintf(m->brk_sgr, sizeof m->brk_sgr, "%s", m->sgr);
        }
        sb_addc(&m->out, text[i]);
        if (((unsigned char)text[i] & 0xC0) != 0x80) m->col++;
        if (text[i] != ' ') wrap_if_over(m);
    }
}

/* A blank line carries only the quotes' rails, so a quote reads as one piece. */
static void blank_line(Md *m) {
    for (int i = 0; i < m->depth; i++)
        if (m->c[i].kind == MD_BLOCK_QUOTE) colored(m, m->look->rail, "\xe2\x94\x82");
    sb_addc(&m->out, '\n');
}

static void put(Md *m, const char *text, size_t n) {
    if (m->in_cell) {
        sb_add(&m->cell, text, n);
        return;
    }
    if (m->in_link) sb_add(&m->link_text, text, n);
    while (n) {
        const char *nl = memchr(text, '\n', n);
        size_t len = nl ? (size_t)(nl - text) : n;
        if (len) {
            if (m->col0) line_start(m);
            put_run(m, text, len);
            m->any = true;
            m->fresh = false;
        }
        if (!nl) break;
        if (m->col0) line_start(m);            /* an empty line of code keeps its rail */
        newline(m);
        text += len + 1;
        n -= len + 1;
    }
}

static void puts_(Md *m, const char *text) {
    put(m, text, strlen(text));
}

/* Before a block: its own line, and a blank line unless it opens its container or sits in a tight list. */
static void gap(Md *m) {
    if (!m->col0) newline(m);
    if (!m->any || m->fresh) return;
    if (m->depth && m->c[m->depth - 1].kind == MD_BLOCK_LI && m->c[m->depth - 1].tight) return;
    blank_line(m);
}

static void push(Md *m, int kind, char *marker, bool tight) {
    if (m->depth == MAX_DEPTH) {
        free(marker);
        return;
    }
    m->c[m->depth++] = (Container){kind, marker, marker ? utf8_len(marker) : 0, tight};
    m->fresh = true;
}

static void pop(Md *m) {
    if (!m->depth) return;
    Container *c = &m->c[--m->depth];
    if (c->marker && m->col0) {                 /* an empty item still shows its marker */
        m->depth++;
        line_start(m);
        newline(m);
        m->depth--;
    }
    free(c->marker);
    c->marker = NULL;
    m->fresh = false;
}

/* ---- text ------------------------------------------------------------------------------------------------------ */
static void put_codepoint(Md *m, unsigned long cp) {
    char b[5];
    size_t n;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    /* "&#27;" is an escape the filter in markdown_render could not see */
    if ((cp < 0x20 && cp != '\n' && cp != '\t') || (cp >= 0x7F && cp < 0xA0)) cp = 0xFFFD;
    if (cp < 0x80) b[0] = (char)cp, n = 1;
    else if (cp < 0x800) b[0] = (char)(0xC0 | cp >> 6), b[1] = (char)(0x80 | (cp & 0x3F)), n = 2;
    else if (cp < 0x10000)
        b[0] = (char)(0xE0 | cp >> 12), b[1] = (char)(0x80 | (cp >> 6 & 0x3F)), b[2] = (char)(0x80 | (cp & 0x3F)),
        n = 3;
    else
        b[0] = (char)(0xF0 | cp >> 18), b[1] = (char)(0x80 | (cp >> 12 & 0x3F)),
        b[2] = (char)(0x80 | (cp >> 6 & 0x3F)), b[3] = (char)(0x80 | (cp & 0x3F)), n = 4;
    put(m, b, n);
}

/* The entities a model writes; any other stays as it was written. */
static void put_entity(Md *m, const char *text, size_t n) {
    static const struct {
        const char *name, *text;
    } names[] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"},
                 {"&nbsp;", " "}, {"&mdash;", "\xe2\x80\x94"}, {"&ndash;", "\xe2\x80\x93"},
                 {"&hellip;", "\xe2\x80\xa6"}, {"&copy;", "\xc2\xa9"}};
    if (n > 3 && text[1] == '#') {
        bool hex = text[2] == 'x' || text[2] == 'X';
        put_codepoint(m, strtoul(text + (hex ? 3 : 2), NULL, hex ? 16 : 10));
        return;
    }
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        if (strlen(names[i].name) == n && !memcmp(names[i].name, text, n)) {
            puts_(m, names[i].text);
            return;
        }
    put(m, text, n);
}

static int on_text(MD_TEXTTYPE type, const MD_CHAR *text, MD_SIZE size, void *ud) {
    Md *m = ud;
    if (type == MD_TEXT_NULLCHAR) put_codepoint(m, 0xFFFD);
    else if (type == MD_TEXT_ENTITY) put_entity(m, text, size);
    else if (type == MD_TEXT_BR || type == MD_TEXT_SOFTBR) put(m, m->in_cell ? " " : "\n", 1);
    else put(m, text, size);
    return 0;
}

/* ---- tables ---------------------------------------------------------------------------------------------------- */
static void table_draw(Md *m) {
    size_t *w = xreallocarray(NULL, (size_t)m->ncols + 1, sizeof *w);
    memset(w, 0, ((size_t)m->ncols + 1) * sizeof *w);
    for (int r = 0; r < m->nrows; r++) {
        const char *cell = m->rows[r].cells.s;
        for (int c = 0; c < m->rows[r].n; c++, cell += strlen(cell) + 1)
            if (c < m->ncols && utf8_len(cell) > w[c]) w[c] = utf8_len(cell);
    }
    for (int r = 0; r < m->nrows; r++) {
        const char *cell = m->rows[r].cells.s;
        for (int c = 0; c < m->ncols; c++) {
            const char *text = c < m->rows[r].n ? cell : "";
            if (c < m->rows[r].n) cell += strlen(cell) + 1;
            if (c) colored(m, m->look->rail, " \xe2\x94\x82 ");
            size_t pad = w[c] - utf8_len(text), left = m->align[c] == MD_ALIGN_RIGHT    ? pad
                                                       : m->align[c] == MD_ALIGN_CENTER ? pad / 2
                                                                                        : 0;
            if (m->col0) line_start(m);
            for (size_t k = 0; k < left; k++) sb_addc(&m->out, ' ');
            m->bold += m->rows[r].head;
            style_now(m, false);
            sb_adds(&m->out, text);
            m->bold -= m->rows[r].head;
            style_now(m, false);
            if (c + 1 < m->ncols)
                for (size_t k = left; k < pad; k++) sb_addc(&m->out, ' ');
        }
        newline(m);
        if (m->rows[r].head) {
            line_start(m);
            sb strip = {0};
            for (int c = 0; c < m->ncols; c++) {
                if (c) sb_adds(&strip, "\xe2\x94\x80\xe2\x94\xbc\xe2\x94\x80");    /* ─┼─ */
                for (size_t k = 0; k < w[c]; k++) sb_adds(&strip, "\xe2\x94\x80");
            }
            colored(m, m->look->rail, strip.s ? strip.s : "");
            sb_free(&strip);
            newline(m);
        }
    }
    m->any = true;
    m->fresh = false;
    free(w);
}

static void table_free(Md *m) {
    for (int r = 0; r < m->nrows; r++) sb_free(&m->rows[r].cells);
    free(m->rows);
    free(m->align);
    m->rows = NULL;
    m->align = NULL;
    m->nrows = m->ncols = 0;
}

/* ---- blocks and spans ------------------------------------------------------------------------------------------ */
static int on_enter_block(MD_BLOCKTYPE type, void *detail, void *ud) {
    Md *m = ud;
    switch (type) {
    case MD_BLOCK_DOC:
    case MD_BLOCK_THEAD:
    case MD_BLOCK_TBODY:
        break;
    case MD_BLOCK_QUOTE:
        gap(m);
        push(m, MD_BLOCK_QUOTE, NULL, false);
        break;
    case MD_BLOCK_UL:
    case MD_BLOCK_OL:
        gap(m);
        if (m->nlists < MAX_DEPTH) {
            if (type == MD_BLOCK_UL) m->lists[m->nlists] = (List){((MD_BLOCK_UL_DETAIL *)detail)->is_tight, 0};
            else m->lists[m->nlists] = (List){((MD_BLOCK_OL_DETAIL *)detail)->is_tight,
                                              ((MD_BLOCK_OL_DETAIL *)detail)->start};
        }
        m->nlists++;
        m->fresh = true;            /* the first item follows its list without a blank line */
        break;
    case MD_BLOCK_LI: {
        List *l = m->nlists && m->nlists <= MAX_DEPTH ? &m->lists[m->nlists - 1] : NULL;
        if (!m->col0) newline(m);
        if (l && !l->tight && !m->fresh) blank_line(m);
        MD_BLOCK_LI_DETAIL *li = detail;
        char *marker = l && l->next ? fmt("%u. ", l->next++) : xstrdup(BULLET);
        if (li->is_task) {
            char *with = fmt("%s%s ", marker, li->task_mark == ' ' ? "\xe2\x98\x90" : "\xe2\x98\x91");    /* ☐ ☑ */
            free(marker);
            marker = with;
        }
        push(m, MD_BLOCK_LI, marker, l ? l->tight : true);
        break;
    }
    case MD_BLOCK_HR: {
        gap(m);
        line_start(m);
        int width = m->look->width > 0 && m->look->width < HR_MAX ? m->look->width : HR_MAX;
        sb rule = {0};
        for (int i = 0; i < width - 2 * m->depth; i++) sb_adds(&rule, "\xe2\x94\x80");
        colored(m, m->look->rail, rule.s ? rule.s : "");
        sb_free(&rule);
        newline(m);
        m->any = true;
        m->fresh = false;
        break;
    }
    case MD_BLOCK_H:
        gap(m);
        m->heading++;
        break;
    case MD_BLOCK_CODE:
        gap(m);
        m->code_block = true;
        break;
    case MD_BLOCK_HTML:
    case MD_BLOCK_P:
        gap(m);
        break;
    case MD_BLOCK_TABLE: {
        gap(m);
        MD_BLOCK_TABLE_DETAIL *t = detail;
        m->ncols = (int)t->col_count;
        free(m->align);
        m->align = xreallocarray(NULL, (size_t)m->ncols + 1, sizeof *m->align);
        memset(m->align, 0, ((size_t)m->ncols + 1) * sizeof *m->align);
        break;
    }
    case MD_BLOCK_TR:
        m->rows = xreallocarray(m->rows, (size_t)m->nrows + 1, sizeof *m->rows);
        m->rows[m->nrows++] = (Row){{0}, 0, false};
        break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD: {
        int col = m->nrows ? m->rows[m->nrows - 1].n : 0;
        if (m->align && col < m->ncols) m->align[col] = ((MD_BLOCK_TD_DETAIL *)detail)->align;
        if (m->nrows) m->rows[m->nrows - 1].head = type == MD_BLOCK_TH;
        sb_init(&m->cell);
        m->in_cell = true;
        break;
    }
    }
    return 0;
}

static int on_leave_block(MD_BLOCKTYPE type, void *detail, void *ud) {
    (void)detail;
    Md *m = ud;
    switch (type) {
    case MD_BLOCK_QUOTE:
    case MD_BLOCK_LI:
        if (!m->col0 && !(type == MD_BLOCK_LI && m->depth && m->c[m->depth - 1].marker)) newline(m);
        pop(m);
        break;
    case MD_BLOCK_UL:
    case MD_BLOCK_OL:
        m->nlists--;
        m->fresh = false;
        break;
    case MD_BLOCK_H:
        m->heading--;
        if (!m->col0) newline(m);
        break;
    case MD_BLOCK_CODE:
        if (!m->col0) newline(m);
        m->code_block = false;
        break;
    case MD_BLOCK_HTML:
    case MD_BLOCK_P:
        if (!m->col0) newline(m);
        break;
    case MD_BLOCK_TH:
    case MD_BLOCK_TD:
        if (m->nrows) {
            char *text = str_strip(m->cell.s ? m->cell.s : "");
            sb_add(&m->rows[m->nrows - 1].cells, text, strlen(text) + 1);
            m->rows[m->nrows - 1].n++;
            free(text);
        }
        sb_free(&m->cell);
        m->in_cell = false;
        break;
    case MD_BLOCK_TABLE:
        table_draw(m);
        table_free(m);
        break;
    default:
        break;
    }
    return 0;
}

static char *attr_text(const MD_ATTRIBUTE *a) {
    return a->text ? xstrndup(a->text, a->size) : xstrdup("");
}

static int on_enter_span(MD_SPANTYPE type, void *detail, void *ud) {
    Md *m = ud;
    switch (type) {
    case MD_SPAN_EM: m->italic++; break;
    case MD_SPAN_STRONG: m->bold++; break;
    case MD_SPAN_DEL: m->strike++; break;
    case MD_SPAN_U: m->underline++; break;
    case MD_SPAN_CODE:
        if (!m->look->color) puts_(m, "`");
        m->code++;
        break;
    case MD_SPAN_A:
    case MD_SPAN_IMG:
        if (!m->in_link++) {
            free(m->href);
            m->href = attr_text(type == MD_SPAN_A ? &((MD_SPAN_A_DETAIL *)detail)->href
                                                  : &((MD_SPAN_IMG_DETAIL *)detail)->src);
            m->autolink = type == MD_SPAN_A && ((MD_SPAN_A_DETAIL *)detail)->is_autolink;
            sb_free(&m->link_text);
            sb_init(&m->link_text);
        }
        m->underline++;
        break;
    default: break;
    }
    if (!m->in_cell && !m->col0) style_now(m, false);
    return 0;
}

static int on_leave_span(MD_SPANTYPE type, void *detail, void *ud) {
    (void)detail;
    Md *m = ud;
    switch (type) {
    case MD_SPAN_EM: m->italic--; break;
    case MD_SPAN_STRONG: m->bold--; break;
    case MD_SPAN_DEL: m->strike--; break;
    case MD_SPAN_U: m->underline--; break;
    case MD_SPAN_CODE:
        m->code--;
        if (!m->look->color) puts_(m, "`");
        break;
    case MD_SPAN_A:
    case MD_SPAN_IMG:
        m->underline--;
        const char *said = m->link_text.s ? m->link_text.s : "";
        if (--m->in_link == 0 && !m->autolink && m->href && *m->href && strcmp(m->href, said) &&
            !(starts_with(m->href, "mailto:") && !strcmp(m->href + 7, said))) {
            if (m->in_cell) {
                sb_addf(&m->cell, " (%s)", m->href);
            } else {
                style_now(m, false);
                puts_(m, " ");
                char *paren = fmt("(%s)", m->href);
                colored(m, "2", paren);
                free(paren);
            }
        }
        break;
    default: break;
    }
    if (!m->in_cell && !m->col0) style_now(m, false);
    return 0;
}

char *markdown_render(const char *text, size_t n, const MdLook *look) {
    ControlFilter filter = {0};
    sb clean;                               /* before the parse: only the styles added here reach the terminal */
    sb_init(&clean);
    strip_feed(&filter, text, n, &clean);
    Md m = {.look = look, .col0 = true, .fresh = true};
    sgr_set(&m, "0");
    sb_init(&m.out);
    MD_PARSER parser = {
        .flags = MD_FLAG_TABLES | MD_FLAG_STRIKETHROUGH | MD_FLAG_TASKLISTS | MD_FLAG_PERMISSIVEURLAUTOLINKS |
                 MD_FLAG_PERMISSIVEWWWAUTOLINKS | MD_FLAG_NOHTML,
        .enter_block = on_enter_block,
        .leave_block = on_leave_block,
        .enter_span = on_enter_span,
        .leave_span = on_leave_span,
        .text = on_text,
    };
    if (md_parse(clean.s, (MD_SIZE)clean.len, &parser, &m) != 0) {
        sb_free(&m.out);
        sb_init(&m.out);
        sb_add(&m.out, clean.s, clean.len); /* never lose what the model said */
    }
    if (!m.col0) newline(&m);
    for (int i = 0; i < m.depth; i++) free(m.c[i].marker);
    table_free(&m);
    sb_free(&m.cell);
    sb_free(&m.link_text);
    free(m.href);
    sb_free(&clean);
    return sb_take(&m.out);
}
