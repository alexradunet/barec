/* Server-sent events: (event, data) pairs from a byte stream, however the bytes are cut into chunks. */
#include "barec.h"

#include <stdlib.h>
#include <string.h>

void sse_init(sse_parser *p, sse_cb cb, void *ctx) {
    sb_init(&p->line);
    sb_init(&p->data);
    p->event = NULL;
    p->cb = cb;
    p->ctx = ctx;
}

static void dispatch(sse_parser *p) {
    if (p->data.len) {
        p->data.s[--p->data.len] = 0;               /* the newline after the last data line */
        p->cb(p->ctx, p->event, p->data.s);
    }
    p->data.len = 0;
    p->data.s[0] = 0;
    free(p->event);
    p->event = NULL;
}

static void take_line(sse_parser *p) {
    char *line = p->line.s;
    size_t n = p->line.len;
    if (n && line[n - 1] == '\r') line[--n] = 0;
    if (!n) {
        dispatch(p);
    } else if (line[0] != ':') {
        char *colon = strchr(line, ':');
        const char *value = "";
        if (colon) {
            *colon = 0;
            value = colon[1] == ' ' ? colon + 2 : colon + 1;
        }
        if (!strcmp(line, "event")) {
            free(p->event);
            p->event = xstrdup(value);
        } else if (!strcmp(line, "data")) {
            sb_adds(&p->data, value);
            sb_addc(&p->data, '\n');
        }
    }
    p->line.len = 0;
    p->line.s[0] = 0;
}

bool sse_feed(sse_parser *p, const char *data, size_t n) {
    while (n) {
        const char *nl = memchr(data, '\n', n);
        size_t part = nl ? (size_t)(nl - data) : n;
        if (p->line.len + p->data.len + part > MAX_ANSWER_BYTES) return false;
        sb_add(&p->line, data, part);
        if (!nl) break;
        take_line(p);
        n -= part + 1;
        data = nl + 1;
    }
    return true;
}

void sse_finish(sse_parser *p) {
    if (p->line.len) take_line(p);
    dispatch(p);
}

void sse_free(sse_parser *p) {
    sb_free(&p->line);
    sb_free(&p->data);
    free(p->event);
    p->event = NULL;
}
