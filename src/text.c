/* Words about text and errors that several parts share. */
#include "barec.h"

#include <stdlib.h>
#include <string.h>

char *truncate_middle(const char *text, long limit, const char *full_path) {
    size_t chars = utf8_len(text);
    if (limit <= 0 || chars <= (size_t)limit) return xstrdup(text);
    size_t head = (size_t)limit / 2, tail = (size_t)limit - head;
    size_t head_end = utf8_offset(text, head), tail_start = utf8_offset(text, chars - tail);
    sb b;
    sb_init(&b);
    sb_add(&b, text, head_end);
    sb_addf(&b, "\n…[%zu chars truncated", chars - head - tail);
    if (full_path) sb_addf(&b, "; full output: %s", full_path);
    sb_adds(&b, "]…\n");
    sb_adds(&b, text + tail_start);
    return sb_take(&b);
}

char *error_code(const char *body) {
    cJSON *data = cJSON_Parse(body ? body : "");
    char *out = NULL;
    if (cJSON_IsObject(data)) {
        const cJSON *err = jobj(data, "error");
        const char *code = cJSON_IsObject(err) ? (jget_truthy(err, "code") ? jstr(err, "code") : jstr(err, "type"))
                           : cJSON_IsString(err) ? err->valuestring : jstr(data, "code");
        if (code) out = xstrdup(code);
    }
    cJSON_Delete(data);
    return out;
}

static char *squeeze(const char *text, size_t limit) {
    sb b;
    sb_init(&b);
    bool space = false;
    for (const char *p = text; *p; p++) {
        if (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r') {
            space = b.len > 0;
            continue;
        }
        if (space) sb_addc(&b, ' ');
        space = false;
        sb_addc(&b, *p);
    }
    char *out = utf8_clip(b.s, limit);
    sb_free(&b);
    return out;
}

/* A gateway puts the service's whole error body inside its own message; the service's message says what is wrong. */
static char *innermost(const char *message) {
    const char *start = strchr(message, '{');
    if (start) {
        const char *end = NULL;
        cJSON *inner = cJSON_ParseWithOpts(start, &end, false);
        if (cJSON_IsObject(inner) || cJSON_IsArray(inner)) {
            char *text = json_dump(inner, 0), *deeper = error_detail(text);
            free(text);
            cJSON_Delete(inner);
            if (strcmp(deeper, "no details") && deeper[0] != '{') return deeper;
            free(deeper);
        } else {
            cJSON_Delete(inner);
        }
    }
    return squeeze(message, 400);
}

char *error_detail(const char *body) {
    char *text = str_strip(body ? body : "");
    cJSON *data = cJSON_Parse(text);
    const cJSON *top = cJSON_IsArray(data) && data->child ? data->child : data;
    char *out = NULL;
    if (cJSON_IsObject(top)) {
        const cJSON *inner = jobj(top, "error");
        if (!inner) inner = top;
        if (cJSON_IsString(inner)) {
            out = innermost(inner->valuestring);
        } else if (cJSON_IsObject(inner)) {
            static const char *keys[] = {"message", "detail", "error_description"};
            for (int i = 0; i < 3 && !out; i++) {
                const char *value = jstr(inner, keys[i]);
                char *stripped = value ? str_strip(value) : NULL;
                if (stripped && *stripped) out = innermost(value);
                free(stripped);
            }
        }
        if (!out && jstr(top, "detail")) out = innermost(jstr(top, "detail"));
    }
    cJSON_Delete(data);
    if (!out) {
        const char *open = ci_find(text, "<title>"), *close = open ? ci_find(open, "</title>") : NULL;
        if (open && close) {
            char *title = xstrndup(open + 7, (size_t)(close - open - 7)), *stripped = str_strip(title);
            out = utf8_clip(stripped, 200);
            free(title);
            free(stripped);
        }
    }
    if (!out) {
        sb plain;
        sb_init(&plain);
        bool tag = false;
        for (const char *p = text; *p; p++) {
            if (*p == '<' && strchr(p, '>')) tag = true, sb_addc(&plain, ' ');
            else if (*p == '>' && tag) tag = false;
            else if (!tag) sb_addc(&plain, *p);
        }
        out = squeeze(plain.s, 400);
        sb_free(&plain);
        if (!*out) {
            free(out);
            out = xstrdup("no details");
        }
    }
    free(text);
    return out;
}

/* ---- where text stops being JSON ------------------------------------------------------------------------------- */
/* The model reads these messages (a tool call whose arguments do not parse, an edited transcript that does not
   load), so they say where the text went wrong. cJSON gives a position, not a reason. */
void json_locate(const char *text, const char *at, size_t *line, size_t *col, size_t *chars) {
    *line = 1, *col = 1, *chars = 0;
    for (const char *p = text; at && p < at && *p; p++) {
        if (((unsigned char)*p & 0xC0) == 0x80) continue;           /* positions count characters, not bytes */
        (*chars)++;
        (*col)++;
        if (*p == '\n') (*line)++, *col = 1;
    }
}

char *json_error(const char *text) {
    cJSON *data = cJSON_ParseWithOpts(text, NULL, true);
    if (data) {
        cJSON_Delete(data);
        return NULL;
    }
    size_t line, col, chars;
    json_locate(text, cJSON_GetErrorPtr(), &line, &col, &chars);
    return fmt("invalid JSON at line %zu column %zu (char %zu)", line, col, chars);
}

static const char *after_scheme(const char *url) {
    const char *at = strstr(url, "://");
    return at ? at + 3 : url;
}

char *url_netloc(const char *url) {
    const char *start = after_scheme(url ? url : "");
    return xstrndup(start, strcspn(start, "/?#"));
}

char *url_host(const char *url) {
    char *netloc = url_netloc(url), *host = netloc, *at = strrchr(netloc, '@');
    if (at) host = at + 1;
    char *out;
    if (*host == '[') {
        out = xstrndup(host + 1, strcspn(host + 1, "]"));
    } else {
        out = xstrndup(host, strcspn(host, ":"));
    }
    for (char *p = out; *p; p++)
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p + 32);
    free(netloc);
    return out;
}
