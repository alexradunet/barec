/* A scripted OpenAI-compatible Chat Completions server on 127.0.0.1, for the tests: see t.h. One thread accepts and
   each connection gets a thread of its own, so a slow scripted answer never holds up the next request. Every answer
   closes its connection (HTTP/1.0), which also ends a stream. */
#include "t.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

struct fake_chat {
    pthread_mutex_t lock;
    pthread_cond_t idle;
    pthread_t acceptor;
    int listener, busy;
    volatile int stopping;
    char url[64], base[80];
    cJSON *script;                  /* array of entries */
    fake_fn *fns;                   /* per entry, or NULL */
    void **ctxs;
    int n_fns;
    cJSON *usage;                   /* NULL: the default, which counts the request */
    cJSON *models;                  /* ids */
    char shape[16];
    int n_ctx;
    cJSON *requests, *headers;      /* POST bodies and their headers */
    strlist post_paths, gets;
};

/* ---- answering ------------------------------------------------------------------------------------------------- */
static void send_all(int fd, const char *data, size_t n) {
    while (n) {
        ssize_t w = write(fd, data, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;                         /* the client went away: what it does then is the test's subject */
        data += w;
        n -= (size_t)w;
    }
}

static const char *reason(int status) {
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 413: return "Request Entity Too Large";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    default: return "Status";
    }
}

static void send_json(int fd, int status, const cJSON *payload, const cJSON *headers) {
    char *body = json_dump(payload, JF_ASCII);
    sb head;
    sb_init(&head);
    sb_addf(&head, "HTTP/1.0 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n", status,
            reason(status), strlen(body));
    for (const cJSON *h = headers ? headers->child : NULL; h; h = h->next)
        if (cJSON_IsString(h)) sb_addf(&head, "%s: %s\r\n", h->string, h->valuestring);
    sb_adds(&head, "\r\n");
    send_all(fd, head.s, head.len);
    send_all(fd, body, strlen(body));
    sb_free(&head);
    free(body);
}

static void sse_start(int fd) {
    static const char head[] = "HTTP/1.0 200 OK\r\nContent-Type: text/event-stream\r\n\r\n";
    send_all(fd, head, sizeof head - 1);
}

/* One event; a string is sent as it is, anything else as JSON. */
static void sse_send(int fd, const cJSON *payload) {
    char *text = cJSON_IsString(payload) ? xstrdup(payload->valuestring) : json_dump(payload, JF_ASCII);
    char *event = fmt("data: %s\n\n", text);
    send_all(fd, event, strlen(event));
    free(event);
    free(text);
}

static cJSON *chunk_of(cJSON *delta, const char *finish) {
    cJSON *choice = cJSON_CreateObject();
    cJSON_AddNumberToObject(choice, "index", 0);
    cJSON_AddItemToObject(choice, "delta", delta);
    if (finish) cJSON_AddStringToObject(choice, "finish_reason", finish);
    cJSON *chunk = cJSON_CreateObject(), *choices = cJSON_AddArrayToObject(chunk, "choices");
    cJSON_AddItemToArray(choices, choice);
    return chunk;
}

static void sse_delta(int fd, const char *key, cJSON *value) {
    cJSON *delta = cJSON_CreateObject();
    if (!strcmp(key, "content")) cJSON_AddStringToObject(delta, "role", "assistant");
    cJSON_AddItemToObject(delta, key, value);
    cJSON *chunk = chunk_of(delta, NULL);
    sse_send(fd, chunk);
    cJSON_Delete(chunk);
}

/* A tool call's arguments as the wire carries them: a string as it is, else json.dumps of the value. */
static char *raw_arguments(const cJSON *args) {
    return cJSON_IsString(args) ? xstrdup(args->valuestring) : json_dump(args, JF_ASCII);
}

/* A scripted call's name: a string, or null for a call without one. */
static cJSON *tool_name(const cJSON *call) {
    const cJSON *name = cJSON_GetArrayItem(call, 0);
    return cJSON_IsString(name) ? cJSON_CreateString(name->valuestring) : cJSON_CreateNull();
}

static cJSON *default_usage(int k) {
    char *text = fmt("{\"prompt_tokens\": %d, \"completion_tokens\": 30, \"prompt_tokens_details\": "
                     "{\"cached_tokens\": 800}, \"completion_tokens_details\": {\"reasoning_tokens\": 5}}", 1000 + k);
    cJSON *u = cJSON_Parse(text);
    free(text);
    return u;
}

static void answer_json(int fd, int k, const cJSON *e, const char *model, cJSON *usage) {
    const cJSON *calls = cJSON_GetObjectItem(e, "tool_calls");
    bool has_calls = calls && cJSON_GetArraySize(calls) > 0;
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "assistant");
    const char *content = jstr(e, "content");
    cJSON_AddItemToObject(msg, "content", content ? cJSON_CreateString(content) : cJSON_CreateNull());
    if (has_calls) {
        cJSON *list = cJSON_AddArrayToObject(msg, "tool_calls");
        int n = 0;
        for (const cJSON *t = calls->child; t; t = t->next, n++) {
            cJSON *call = cJSON_CreateObject(), *fn = cJSON_CreateObject();
            char *id = fmt("call_%d_%d", k, n), *raw = raw_arguments(cJSON_GetArrayItem(t, 1));
            cJSON_AddStringToObject(call, "id", id);
            cJSON_AddStringToObject(call, "type", "function");
            cJSON_AddItemToObject(fn, "name", tool_name(t));
            cJSON_AddStringToObject(fn, "arguments", raw);
            cJSON_AddItemToObject(call, "function", fn);
            for (const cJSON *x = cJSON_GetArrayItem(t, 2) ? cJSON_GetArrayItem(t, 2)->child : NULL; x; x = x->next)
                jset(call, x->string, cJSON_Duplicate(x, true));
            cJSON_AddItemToArray(list, call);
            free(id);
            free(raw);
        }
    }
    cJSON *choice = cJSON_CreateObject(), *body = cJSON_CreateObject();
    cJSON_AddNumberToObject(choice, "index", 0);
    cJSON_AddItemToObject(choice, "message", msg);
    cJSON_AddStringToObject(choice, "finish_reason", has_calls ? "tool_calls" : "stop");
    cJSON_AddStringToObject(body, "model", model);
    cJSON_AddItemToObject(body, "usage", usage);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(body, "choices"), choice);
    send_json(fd, 200, body, NULL);
    cJSON_Delete(body);
}

static void answer_stream(int fd, int k, const cJSON *e, const char *model, cJSON *usage) {
    sse_start(fd);
    const char *reasoning = jstr(e, "reasoning"), *content = jstr(e, "content");
    const cJSON *details = cJSON_GetObjectItem(e, "reasoning_details"), *calls = cJSON_GetObjectItem(e, "tool_calls");
    const cJSON *deltas = cJSON_GetObjectItem(e, "deltas");
    if (deltas) {
        for (const cJSON *d = deltas->child; d; d = d->next)
            for (const cJSON *field = d->child; field; field = field->next)
                sse_delta(fd, field->string, cJSON_Duplicate(field, 1));
    } else {
        if (reasoning && *reasoning) sse_delta(fd, "reasoning_content", cJSON_CreateString(reasoning));
        if (details && cJSON_GetArraySize(details) > 0) sse_delta(fd, "reasoning_details", cJSON_Duplicate(details, 1));
        if (content && *content) sse_delta(fd, "content", cJSON_CreateString(content));
    }
    int n = 0;
    /* each call in two pieces, so the client has to join arguments split mid-way */
    for (const cJSON *t = calls ? calls->child : NULL; t; t = t->next, n++) {
        char *raw = raw_arguments(cJSON_GetArrayItem(t, 1)), *id = fmt("call_%d_%d", k, n);
        size_t cut = utf8_offset(raw, 5);
        cJSON *first = cJSON_CreateObject(), *fn = cJSON_CreateObject();
        cJSON_AddNumberToObject(first, "index", n);
        cJSON_AddStringToObject(first, "id", id);
        cJSON_AddStringToObject(first, "type", "function");
        cJSON_AddItemToObject(fn, "name", tool_name(t));
        char *head = xstrndup(raw, cut);
        cJSON_AddStringToObject(fn, "arguments", head);
        cJSON_AddItemToObject(first, "function", fn);
        for (const cJSON *x = cJSON_GetArrayItem(t, 2) ? cJSON_GetArrayItem(t, 2)->child : NULL; x; x = x->next)
            jset(first, x->string, cJSON_Duplicate(x, true));
        cJSON *list = cJSON_CreateArray();
        cJSON_AddItemToArray(list, first);
        sse_delta(fd, "tool_calls", list);
        cJSON *second = cJSON_CreateObject(), *fn2 = cJSON_CreateObject();
        cJSON_AddNumberToObject(second, "index", n);
        cJSON_AddStringToObject(fn2, "arguments", raw + cut);
        cJSON_AddItemToObject(second, "function", fn2);
        list = cJSON_CreateArray();
        cJSON_AddItemToArray(list, second);
        sse_delta(fd, "tool_calls", list);
        free(head);
        free(raw);
        free(id);
    }
    const char *finish = jstr(e, "finish");
    cJSON *last = chunk_of(cJSON_CreateObject(), finish && *finish ? finish : n ? "tool_calls" : "stop");
    sse_send(fd, last);
    cJSON_Delete(last);
    cJSON *tail = cJSON_CreateObject();
    cJSON_AddArrayToObject(tail, "choices");
    cJSON_AddItemToObject(tail, "usage", usage);
    cJSON_AddStringToObject(tail, "model", model);
    sse_send(fd, tail);
    cJSON_Delete(tail);
    cJSON *done = cJSON_CreateString("[DONE]");
    sse_send(fd, done);
    cJSON_Delete(done);
}

static void answer_post(fake_chat *f, int fd, int k, const cJSON *body) {
    pthread_mutex_lock(&f->lock);
    fake_fn fn = k < f->n_fns ? f->fns[k] : NULL;
    void *ctx = k < f->n_fns ? f->ctxs[k] : NULL;
    cJSON *entry = fn ? NULL : cJSON_Duplicate(cJSON_GetArrayItem(f->script, k), true);
    cJSON *usage = f->usage ? cJSON_Duplicate(f->usage, true) : default_usage(k);
    pthread_mutex_unlock(&f->lock);
    if (fn) entry = fn(k, body, ctx);
    if (!entry) entry = J("{'content': 'script exhausted'}");
    const char *model = jstr(body, "model") ? jstr(body, "model") : "";
    const cJSON *error = cJSON_GetObjectItem(entry, "error"), *cut = cJSON_GetObjectItem(entry, "cut");
    if (cJSON_IsNumber(error)) {
        send_json(fd, error->valueint, cJSON_GetObjectItem(entry, "payload"), cJSON_GetObjectItem(entry, "headers"));
        cJSON_Delete(usage);
    } else if (cut) {
        sse_start(fd);                              /* no finish_reason, no [DONE]: broken off */
        for (const cJSON *c = cut->child; c; c = c->next) sse_send(fd, c);
        cJSON_Delete(usage);
    } else if (cJSON_GetObjectItem(entry, "json")) {
        answer_json(fd, k, cJSON_GetObjectItem(entry, "json"), model, usage);
    } else {
        answer_stream(fd, k, entry, model, usage);
    }
    cJSON_Delete(entry);
}

static void answer_get(fake_chat *f, int fd, const char *path) {
    pthread_mutex_lock(&f->lock);
    sl_add(&f->gets, path);
    cJSON *out = NULL;
    if (!strcmp(path, "/v1/models")) {
        if (!strcmp(f->shape, "models")) {
            out = J("{'models': []}");
            for (const cJSON *m = f->models->child; m; m = m->next) {
                cJSON *one = cJSON_CreateObject();
                cJSON_AddStringToObject(one, "name", m->valuestring);
                cJSON_AddStringToObject(one, "model", m->valuestring);
                cJSON_AddItemToArray(cJSON_GetObjectItem(out, "models"), one);
            }
        } else {
            cJSON *list = cJSON_CreateArray();
            for (const cJSON *m = f->models->child; m; m = m->next) {
                cJSON *one = cJSON_CreateObject();
                cJSON_AddStringToObject(one, "id", m->valuestring);
                cJSON_AddItemToArray(list, one);
            }
            if (!strcmp(f->shape, "list")) {
                out = list;
            } else {
                out = J("{'object': 'list'}");
                cJSON_AddItemToObject(out, "data", list);
            }
        }
    } else if (!strcmp(path, "/props") && f->n_ctx) {
        char *text = fmt("{\"default_generation_settings\": {\"n_ctx\": %d}}", f->n_ctx);
        out = cJSON_Parse(text);
        free(text);
    }
    pthread_mutex_unlock(&f->lock);
    if (out) {
        send_json(fd, 200, out, NULL);
    } else {
        out = J("{'error': {'message': 'not found'}}");
        send_json(fd, 404, out, NULL);
    }
    cJSON_Delete(out);
}

/* ---- reading a request ----------------------------------------------------------------------------------------- */
typedef struct {
    fake_chat *f;
    int fd;
} conn;

static void *serve(void *arg) {
    conn *c = arg;
    fake_chat *f = c->f;
    int fd = c->fd;
    free(c);
    sb in;
    sb_init(&in);
    char buf[65536];
    char *end = NULL;
    while (!(end = in.s ? strstr(in.s, "\r\n\r\n") : NULL)) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n <= 0) break;
        sb_add(&in, buf, (size_t)n);
    }
    if (end) {
        size_t head_len = (size_t)(end - in.s) + 4;
        char *head = xstrndup(in.s, head_len), *line_end = strstr(head, "\r\n");
        *line_end = 0;
        char method[16] = "", path[2048] = "";
        sscanf(head, "%15s %2047s", method, path);
        cJSON *headers = cJSON_CreateObject();
        long length = 0;
        for (char *line = line_end + 2; *line && strncmp(line, "\r\n", 2); ) {
            char *next = strstr(line, "\r\n"), *colon = strchr(line, ':');
            *next = 0;
            if (colon) {
                *colon = 0;
                char *name = str_lower(line), *value = str_strip(colon + 1);
                jset_str(headers, name, value);
                if (!strcmp(name, "content-length")) length = atol(value);
                free(name);
                free(value);
            }
            line = next + 2;
        }
        while ((long)(in.len - head_len) < length) {
            ssize_t n = read(fd, buf, sizeof buf);
            if (n <= 0) break;
            sb_add(&in, buf, (size_t)n);
        }
        if (!strcmp(method, "POST")) {
            char *text = xstrndup(in.s + head_len, in.len - head_len);
            cJSON *body = cJSON_Parse(text);
            if (!body) body = cJSON_CreateNull();
            free(text);
            pthread_mutex_lock(&f->lock);
            int k = cJSON_GetArraySize(f->requests);
            cJSON_AddItemToArray(f->requests, body);
            cJSON_AddItemToArray(f->headers, headers);
            sl_add(&f->post_paths, path);
            pthread_mutex_unlock(&f->lock);
            answer_post(f, fd, k, body);
        } else {
            cJSON_Delete(headers);
            answer_get(f, fd, path);
        }
        free(head);
    }
    sb_free(&in);
    shutdown(fd, SHUT_WR);
    close(fd);
    pthread_mutex_lock(&f->lock);
    if (--f->busy == 0) pthread_cond_broadcast(&f->idle);
    pthread_mutex_unlock(&f->lock);
    return NULL;
}

static void *accept_loop(void *arg) {
    fake_chat *f = arg;
    while (!f->stopping) {
        struct pollfd p = {f->listener, POLLIN, 0};
        if (poll(&p, 1, 20) <= 0) continue;
        int fd = accept(f->listener, NULL, NULL);
        if (fd < 0) continue;
        conn *c = xmalloc(sizeof *c);
        *c = (conn){f, fd};
        pthread_mutex_lock(&f->lock);
        f->busy++;
        pthread_mutex_unlock(&f->lock);
        pthread_t t;
        if (pthread_create(&t, NULL, serve, c) != 0) {
            close(fd);
            free(c);
            pthread_mutex_lock(&f->lock);
            f->busy--;
            pthread_mutex_unlock(&f->lock);
            continue;
        }
        pthread_detach(t);
    }
    return NULL;
}

/* ---- the API in t.h -------------------------------------------------------------------------------------------- */
fake_chat *fake_start(const char *const *script) {
    fake_chat *f = calloc(1, sizeof *f);
    pthread_mutex_init(&f->lock, NULL);
    pthread_cond_init(&f->idle, NULL);
    f->script = cJSON_CreateArray();
    for (const char *const *s = script; *s; s++) cJSON_AddItemToArray(f->script, J(*s));
    f->models = J("['test-model']");
    strcpy(f->shape, "data");
    f->n_ctx = 8192;
    f->requests = cJSON_CreateArray();
    f->headers = cJSON_CreateArray();
    f->listener = socket(AF_INET, SOCK_STREAM, 0);
    int on = 1;
    setsockopt(f->listener, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof addr;
    REQUIRE(f->listener >= 0 && bind(f->listener, (struct sockaddr *)&addr, sizeof addr) == 0 &&
            listen(f->listener, 64) == 0 && getsockname(f->listener, (struct sockaddr *)&addr, &len) == 0);
    snprintf(f->url, sizeof f->url, "http://127.0.0.1:%d", ntohs(addr.sin_port));
    snprintf(f->base, sizeof f->base, "%s/v1", f->url);
    REQUIRE(pthread_create(&f->acceptor, NULL, accept_loop, f) == 0);
    return f;
}

/* A scripted answer may still be sleeping; after a while the server is left to the end of the test, not freed. */
void fake_stop(fake_chat *f) {
    if (!f) return;
    f->stopping = 1;
    pthread_join(f->acceptor, NULL);
    close(f->listener);
    pthread_mutex_lock(&f->lock);
    double deadline = mono_s() + 2;
    while (f->busy && mono_s() < deadline) {
        pthread_mutex_unlock(&f->lock);
        sleep_s(0.01);
        pthread_mutex_lock(&f->lock);
    }
    bool idle = !f->busy;
    pthread_mutex_unlock(&f->lock);
    if (!idle) return;
    cJSON_Delete(f->script);
    cJSON_Delete(f->usage);
    cJSON_Delete(f->models);
    cJSON_Delete(f->requests);
    cJSON_Delete(f->headers);
    sl_free(&f->post_paths);
    sl_free(&f->gets);
    free(f->fns);
    free(f->ctxs);
    free(f);
}

void fake_on(fake_chat *f, int k, fake_fn fn, void *ctx) {
    pthread_mutex_lock(&f->lock);
    if (k >= f->n_fns) {
        f->fns = xrealloc(f->fns, (size_t)(k + 1) * sizeof *f->fns);
        f->ctxs = xrealloc(f->ctxs, (size_t)(k + 1) * sizeof *f->ctxs);
        for (int i = f->n_fns; i <= k; i++) {
            f->fns[i] = NULL;
            f->ctxs[i] = NULL;
        }
        f->n_fns = k + 1;
    }
    f->fns[k] = fn;
    f->ctxs[k] = ctx;
    pthread_mutex_unlock(&f->lock);
}

void fake_usage(fake_chat *f, const char *usage) {
    pthread_mutex_lock(&f->lock);
    cJSON_Delete(f->usage);
    f->usage = J(usage);
    pthread_mutex_unlock(&f->lock);
}

void fake_models(fake_chat *f, const char *shape, const char *const *ids) {
    pthread_mutex_lock(&f->lock);
    snprintf(f->shape, sizeof f->shape, "%s", shape);
    cJSON_Delete(f->models);
    f->models = cJSON_CreateArray();
    for (const char *const *id = ids; *id; id++) cJSON_AddItemToArray(f->models, cJSON_CreateString(*id));
    pthread_mutex_unlock(&f->lock);
}

void fake_n_ctx(fake_chat *f, int n_ctx) {
    f->n_ctx = n_ctx;
}

const char *fake_url(fake_chat *f) {
    return f->url;
}

const char *fake_base(fake_chat *f) {
    return f->base;
}

int fake_count(fake_chat *f) {
    pthread_mutex_lock(&f->lock);
    int n = cJSON_GetArraySize(f->requests);
    pthread_mutex_unlock(&f->lock);
    return n;
}

void fake_wait(fake_chat *f, int n, double timeout_s) {
    double deadline = mono_s() + timeout_s;
    while (fake_count(f) < n) {
        if (mono_s() > deadline) {
            t_fail(__FILE__, __LINE__, "%d requests after %.0fs, want %d", fake_count(f), timeout_s, n);
            t_stop();
        }
        sleep_s(0.02);
    }
}

const cJSON *fake_request(fake_chat *f, int k) {
    pthread_mutex_lock(&f->lock);
    const cJSON *r = cJSON_GetArrayItem(f->requests, k);
    pthread_mutex_unlock(&f->lock);
    return r;
}

const cJSON *fake_headers(fake_chat *f, int k) {
    pthread_mutex_lock(&f->lock);
    const cJSON *r = cJSON_GetArrayItem(f->headers, k);
    pthread_mutex_unlock(&f->lock);
    return r;
}

const char *fake_post_path(fake_chat *f, int k) {
    pthread_mutex_lock(&f->lock);
    const char *p = k < (int)f->post_paths.n ? f->post_paths.v[k] : NULL;
    pthread_mutex_unlock(&f->lock);
    return p;
}

const strlist *fake_gets(fake_chat *f) {
    return &f->gets;
}
