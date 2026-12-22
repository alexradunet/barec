/* OpenAI-compatible Chat Completions against the configured server, local or hosted. The transcript is
   the `messages` list without the system message, which comes from prompt.md. */
#include "barec.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_CALL_INDEX 1024

cJSON *chat_user(const char *text) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "user");
    cJSON_AddStringToObject(m, "content", text);
    return m;
}

cJSON *chat_tool_result(const char *call_id, const char *output) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", "tool");
    if (call_id) cJSON_AddStringToObject(m, "tool_call_id", call_id);
    else cJSON_AddNullToObject(m, "tool_call_id");
    cJSON_AddStringToObject(m, "content", output);
    return m;
}

static bool role_is(const cJSON *item, const char *role) {
    const char *r = jstr(item, "role");
    return r && !strcmp(r, role);
}

char *chat_text(const cJSON *content) {
    if (cJSON_IsString(content)) return xstrdup(content->valuestring);
    sb b;
    sb_init(&b);
    const cJSON *p;
    cJSON_ArrayForEach(p, content) {
        const char *type = jstr(p, "type");
        if (type && (!strcmp(type, "text") || !strcmp(type, "input_text") || !strcmp(type, "output_text"))
            && jstr(p, "text"))
            sb_adds(&b, jstr(p, "text"));
    }
    return sb_take(&b);
}

static bool answered(const cJSON *items, const char *id) {
    const cJSON *it;
    cJSON_ArrayForEach(it, items) {
        const char *have = jstr(it, "tool_call_id");
        if (role_is(it, "tool") && ((!id && !have) || (id && have && !strcmp(id, have)))) return true;
    }
    return false;
}

cJSON *chat_open_calls(const cJSON *items) {
    cJSON *out = cJSON_CreateArray();
    const cJSON *it, *call;
    cJSON_ArrayForEach(it, items) {
        if (!role_is(it, "assistant")) continue;
        cJSON_ArrayForEach(call, jobj(it, "tool_calls")) {
            const char *id = jstr(call, "id");
            if (!answered(items, id)) cJSON_AddItemToArray(out, id ? cJSON_CreateString(id) : cJSON_CreateNull());
        }
    }
    return out;
}

/* Missing tool messages go right after their assistant message, which must be followed by tool messages. */
int chat_pair_calls(cJSON *items, const char *text) {
    cJSON *missing = chat_open_calls(items);
    int added = 0;
    for (int i = 0; i < cJSON_GetArraySize(items); i++) {
        cJSON *it = cJSON_GetArrayItem(items, i);
        if (!role_is(it, "assistant")) continue;
        int at = i;
        const cJSON *call, *m;
        cJSON_ArrayForEach(call, jobj(it, "tool_calls")) {
            const char *id = jstr(call, "id");
            bool open = false;
            cJSON_ArrayForEach(m, missing)
                open = open || (id && cJSON_IsString(m) && !strcmp(id, m->valuestring)) || (!id && cJSON_IsNull(m));
            if (!open) continue;
            cJSON_InsertItemInArray(items, ++at, chat_tool_result(id, text));
            added++;
        }
        i = at;
    }
    cJSON_Delete(missing);
    return added;
}

#define IMAGE_REMOVED "[harness] an attached image was removed because the API rejected it as invalid image data"

static bool image_type(const char *type) {
    return type && (!strcmp(type, "image_url") || !strcmp(type, "input_image") || !strcmp(type, "image"));
}

int chat_strip_images(cJSON *items) {
    int removed = 0;
    cJSON *it, *part;
    cJSON_ArrayForEach(it, items) {
        cJSON *content = jobj(it, "content");
        if (!cJSON_IsArray(content)) continue;
        int i = 0;
        cJSON_ArrayForEach(part, content) {
            if (image_type(jstr(part, "type"))) {
                cJSON *stand = cJSON_CreateObject();
                cJSON_AddStringToObject(stand, "type", "text");
                cJSON_AddStringToObject(stand, "text", IMAGE_REMOVED);
                cJSON_ReplaceItemInArray(content, i, stand);
                part = stand;
                removed++;
            }
            i++;
        }
    }
    return removed;
}

/* llama.cpp and LM Studio send reasoning_content, Ollama reasoning. */
static const char *const REASONING_KEYS[] = {"reasoning_content", "reasoning"};

int chat_strip_reasoning(cJSON *items) {
    int removed = 0;
    cJSON *it;
    cJSON_ArrayForEach(it, items) {
        for (int k = 0; k < 2; k++) {
            if (!jobj(it, REASONING_KEYS[k])) continue;
            cJSON_DeleteItemFromObjectCaseSensitive(it, REASONING_KEYS[k]);
            removed++;
        }
    }
    return removed;
}

/* ---- the request ----------------------------------------------------------------------------------------------- */
/* Models that expect their earlier reasoning back during tool-call turns; a generic server often rejects unknown
   fields on assistant messages, so nothing is sent back to the rest. */
#define INTERLEAVED "^(deepseek-(reasoner|r[0-9]|v3\\.2|v[4-9]|flash)|kimi-k[2-9]|glm-(4\\.[5-9]|[5-9])|" \
                    "minimax-m[2-9]|qwen[3-9]|qwq)"
#define FILL_EMPTY "^(deepseek-(reasoner|r[0-9]|v[4-9])|kimi-k[2-9]|glm-)"

static char *model_slug(const char *model) {
    char *low = str_lower(model ? model : "");
    const char *slash = strrchr(low, '/');
    char *slug = xstrdup(slash ? slash + 1 : low);
    slug[strcspn(slug, "@")] = 0;
    free(low);
    return slug;
}

static void sends_reasoning(const cJSON *setting, const char *slug, bool *send, bool *fill) {
    bool interleaved = re_search(INTERLEAVED, slug);
    *fill = re_search(FILL_EMPTY, slug);
    const char *word = cJSON_IsString(setting) ? setting->valuestring : "";
    if (cJSON_IsTrue(setting) || !strcmp(word, "on") || !strcmp(word, "true") || !strcmp(word, "always")) {
        *send = true;
    } else if (cJSON_IsFalse(setting) || !strcmp(word, "off") || !strcmp(word, "false") || !strcmp(word, "never")) {
        *send = *fill = false;
    } else {
        *send = interleaved;
    }
}

/* Content parts the model wrote under another API's names are sent under this one's; the transcript keeps them. */
static void normalize_parts(cJSON *message) {
    cJSON *part;
    cJSON_ArrayForEach(part, jobj(message, "content")) {
        const char *type = jstr(part, "type");
        if (type && (!strcmp(type, "input_text") || !strcmp(type, "output_text")) && jstr(part, "text"))
            jset_str(part, "type", "text");
    }
}

/* The reasoning effort, as the one top-level field Ollama and llama.cpp take. Checked 2026-12-18 against upstream:
   - Ollama, docs.ollama.com/api/openai-compatibility: /v1/chat/completions takes `reasoning_effort` (and
     `reasoning.effort`); the levels are the model's own (see /api/show), "none" turns thinking off, and aliases such
     as "xhigh" are mapped. `think` is listed only for /v1/responses, so it is not sent.
   - llama.cpp, tools/server/README.md (master): `reasoning_effort` per request; "none" disables thinking, any other
     value is handed to the chat template. `chat_template_kwargs` stays generic, so nothing is sent through it;
     `request_extra` can add it for a template that wants `enable_thinking`.
   Both take the same field. Unverified: the llama.cpp release that added it (older
   builds ignore the field). The value is passed through unchecked: the server is the judge of its levels. */
static void effort_fields(cJSON *body, const cJSON *cfg) {
    const char *level = jstr(cfg, "reasoning_effort");
    if (level && *level) jset_str(body, "reasoning_effort", level);
}

cJSON *chat_body(Agent *a) {
    const cJSON *cfg = a->cfg;
    char *slug = model_slug(jstr(cfg, "model"));
    bool send_reasoning, fill_empty;
    sends_reasoning(jobj(cfg, "send_reasoning"), slug, &send_reasoning, &fill_empty);
    cJSON *messages = cJSON_CreateArray(), *system = cJSON_CreateObject();
    cJSON_AddStringToObject(system, "role", "system");
    cJSON_AddStringToObject(system, "content", a->prompt);
    cJSON_AddItemToArray(messages, system);
    const cJSON *it;
    cJSON_ArrayForEach(it, a->items) {
        cJSON *m = cJSON_Duplicate(it, true);
        normalize_parts(m);
        if (role_is(m, "assistant")) {
            if (!send_reasoning)
                for (int k = 0; k < 2; k++) cJSON_DeleteItemFromObjectCaseSensitive(m, REASONING_KEYS[k]);
            bool reasoning = jget_truthy(m, "reasoning_content") || jget_truthy(m, "reasoning");
            if (!jget_truthy(m, "content") && !jget_truthy(m, "tool_calls") && !(send_reasoning && reasoning)) {
                cJSON_Delete(m);                /* nothing to send (a cut-off reply); most APIs reject it */
                continue;
            }
            /* several OpenAI-compatible servers reject null assistant content */
            if (!jobj(m, "content") || cJSON_IsNull(jobj(m, "content"))) jset_str(m, "content", "");
            if (send_reasoning && fill_empty && jget_truthy(m, "tool_calls") && !jobj(m, "reasoning_content"))
                jset_str(m, "reasoning_content", jstr(m, "reasoning") ? jstr(m, "reasoning") : "");
        } else if (role_is(m, "tool")) {
            /* A tool result the model wrote as content parts is refused by a server that wants a string there. */
            char *text = chat_text(jobj(m, "content"));
            jset_str(m, "content", text);
            free(text);
        }
        cJSON_AddItemToArray(messages, m);
    }
    bool stream = !jobj(cfg, "stream") || jget_truthy(cfg, "stream");
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "model", jstr(cfg, "model") ? jstr(cfg, "model") : "");
    cJSON_AddItemToObject(body, "messages", messages);
    cJSON_AddItemToObject(body, "tools", tool_specs(a->user));
    cJSON_AddBoolToObject(body, "stream", stream);
    if (stream && !a->no_stream_options) {
        cJSON *opts = cJSON_AddObjectToObject(body, "stream_options");
        cJSON_AddBoolToObject(opts, "include_usage", true);
    }
    if (jget_truthy(cfg, "max_output_tokens"))
        cJSON_AddNumberToObject(body, "max_tokens", floor(jnum(cfg, "max_output_tokens", 0)));
    effort_fields(body, cfg);
    const cJSON *extra;
    cJSON_ArrayForEach(extra, jobj(cfg, "request_extra"))            /* the person's own fields always win */
        jset(body, extra->string, cJSON_Duplicate(extra, true));
    free(slug);
    return body;
}

/* ---- the answer ------------------------------------------------------------------------------------------------ */
/* A token count as the server gave it, or 0 when it is not one: the counters are later cast to integers, and a double
   out of their range is undefined behaviour. */
static double tokens(const cJSON *obj, const char *key) {
    double n = floor(jnum(obj, key, 0));
    return isfinite(n) && n >= 0 && n <= 1e15 ? n : 0;
}

static void reply_set(Reply *r, cJSON *message, const cJSON *usage, const char *model, const char *finish) {
    const cJSON *details = jobj(usage, "prompt_tokens_details");
    r->message = message;
    r->model = model ? xstrdup(model) : NULL;
    r->cut = finish && !strcmp(finish, "length");
    r->input = tokens(usage, "prompt_tokens");
    r->cached = tokens(details, "cached_tokens");
    r->output = tokens(usage, "completion_tokens");
    r->reasoning = tokens(jobj(usage, "completion_tokens_details"), "reasoning_tokens");
}

/* One tool call as its deltas arrive. The two strings grow in place and go into call when the reply is complete:
   arguments can come in thousands of pieces. */
typedef struct {
    int index;
    cJSON *call;
    sb name, arguments;
} call_slot;

struct chat_stream {
    Agent *agent;
    sse_parser sse;
    sb content, reasoning;
    char *model, *finish;
    call_slot *slots;                   /* in the order of their index */
    int nslots;
    cJSON *usage;
    bool done, started_reasoning;
    char *fail_code, *fail_body;        /* an error chunk inside the stream */
};

/* The slot a streamed tool call's index names, kept to a range a reply can have before it is cast. */
static int call_index(const cJSON *index, int fallback) {
    if (!cJSON_IsNumber(index) || isnan(index->valuedouble)) return fallback;
    return index->valuedouble < 0 ? 0 : index->valuedouble > MAX_CALL_INDEX ? MAX_CALL_INDEX : (int)index->valuedouble;
}

/* The slot for index, made when it is new; valid until the next call. */
static call_slot *slot_for(chat_stream *st, int index) {
    int at = 0;
    while (at < st->nslots && st->slots[at].index < index) at++;
    if (at < st->nslots && st->slots[at].index == index) return &st->slots[at];
    st->slots = xreallocarray(st->slots, (size_t)st->nslots + 1, sizeof *st->slots);
    call_slot *slot = &st->slots[at];
    memmove(slot + 1, slot, (size_t)(st->nslots - at) * sizeof *slot);
    st->nslots++;
    slot->index = index;
    slot->call = cJSON_CreateObject();
    cJSON_AddNullToObject(slot->call, "id");
    cJSON_AddStringToObject(slot->call, "type", "function");
    cJSON_AddObjectToObject(slot->call, "function");
    sb_init(&slot->name);
    sb_init(&slot->arguments);
    return slot;
}

/* The finished calls as the message's tool_calls; the slots are left without them. */
static cJSON *take_calls(chat_stream *st) {
    cJSON *calls = cJSON_CreateArray();
    for (int i = 0; i < st->nslots; i++) {
        call_slot *slot = &st->slots[i];
        cJSON *fn = jobj(slot->call, "function");
        cJSON_AddStringToObject(fn, "name", slot->name.s);
        cJSON_AddStringToObject(fn, "arguments", slot->arguments.s);
        cJSON_AddItemToArray(calls, slot->call);
        slot->call = NULL;
    }
    return calls;
}

/* One piece of a tool call added to its slot. */
static void add_call_delta(chat_stream *st, const cJSON *tc) {
    call_slot *slot = slot_for(st, call_index(jobj(tc, "index"), st->nslots));
    if (jget_truthy(tc, "id") && jstr(tc, "id")) jset_str(slot->call, "id", jstr(tc, "id"));
    sb_adds(&slot->name, jstr(jobj(tc, "function"), "name"));
    sb_adds(&slot->arguments, jstr(jobj(tc, "function"), "arguments"));
    const cJSON *field;
    cJSON_ArrayForEach(field, tc) {                 /* vendor fields on a tool call are kept; a list has no keys */
        const char *k = field->string;
        if (!k || !strcmp(k, "index") || !strcmp(k, "id") || !strcmp(k, "type") || !strcmp(k, "function")
            || cJSON_IsNull(field))
            continue;
        cJSON *have = jobj(slot->call, k);
        if (cJSON_IsObject(field) && cJSON_IsObject(have)) {
            const cJSON *sub;
            cJSON_ArrayForEach(sub, field) jset(have, sub->string, cJSON_Duplicate(sub, true));
        } else {
            jset(slot->call, k, cJSON_Duplicate(field, true));
        }
    }
}

/* An error member as the body of a failure, {"error": {...}} whatever shape the server gave it; *code gets its code or
   type. */
static char *wrap_error(const cJSON *error, char **code) {
    cJSON *wrap = cJSON_CreateObject(), *err;
    if (cJSON_IsObject(error)) {
        err = cJSON_Duplicate(error, true);
    } else {
        char *text = cJSON_IsString(error) ? xstrdup(error->valuestring) : json_dump(error, 0);
        err = cJSON_CreateObject();
        cJSON_AddStringToObject(err, "message", text);
        free(text);
    }
    const char *named = jget_truthy(err, "code") ? jstr(err, "code") : jstr(err, "type");
    *code = named ? xstrdup(named) : NULL;
    cJSON_AddItemToObject(wrap, "error", err);
    char *body = json_dump(wrap, JF_ASCII);
    cJSON_Delete(wrap);
    return body;
}

static void on_event(void *ctx, const char *event, const char *data) {
    (void)event;
    chat_stream *st = ctx;
    if (st->done || st->fail_body) return;
    char *trimmed = str_strip(data);
    bool end = !strcmp(trimmed, "[DONE]");
    free(trimmed);
    if (end) {
        st->done = true;
        return;
    }
    cJSON *chunk = cJSON_Parse(data);
    if (!cJSON_IsObject(chunk)) {
        cJSON_Delete(chunk);
        return;
    }
    const cJSON *error = jobj(chunk, "error");
    if (jtruthy(error)) {
        st->fail_body = wrap_error(error, &st->fail_code);
        cJSON_Delete(chunk);
        return;
    }
    if (jget_truthy(chunk, "model") && jstr(chunk, "model")) {
        free(st->model);
        st->model = xstrdup(jstr(chunk, "model"));
    }
    if (jget_truthy(chunk, "usage")) {
        cJSON_Delete(st->usage);
        st->usage = cJSON_Duplicate(jobj(chunk, "usage"), true);
    }
    const cJSON *choice, *tc;
    cJSON_ArrayForEach(choice, jobj(chunk, "choices")) {
        const cJSON *delta = jobj(choice, "delta");
        const char *piece = jget_truthy(delta, "reasoning_content") ? jstr(delta, "reasoning_content")
                            : jget_truthy(delta, "reasoning") ? jstr(delta, "reasoning") : NULL;
        if (piece) {
            st->started_reasoning = true;
            sb_adds(&st->reasoning, piece);
            agent_on_stream(st->agent, STREAM_REASONING, piece);
        }
        if (jget_truthy(delta, "content") && jstr(delta, "content")) {
            sb_adds(&st->content, jstr(delta, "content"));
            agent_on_stream(st->agent, STREAM_TEXT, jstr(delta, "content"));
        }
        cJSON_ArrayForEach(tc, jobj(delta, "tool_calls")) add_call_delta(st, tc);
        if (jget_truthy(choice, "finish_reason") && jstr(choice, "finish_reason")) {
            free(st->finish);
            st->finish = xstrdup(jstr(choice, "finish_reason"));
        }
    }
    cJSON_Delete(chunk);
}

/* Ids unique across the transcript: a result is paired with its call by id, so an id an earlier reply also used
   would count that reply's result as this call's. */
static void name_calls(cJSON *calls) {
    cJSON *slot;
    cJSON_ArrayForEach(slot, calls) {
        if (jget_truthy(slot, "id")) continue;
        char hex[17], *id;
        random_hex(hex, 16);
        id = fmt("call_%s", hex);
        jset_str(slot, "id", id);
        free(id);
    }
}

void chat_stream_reply(chat_stream *st, Reply *out) {
    Agent *a = st->agent;
    if (st->started_reasoning) agent_on_stream(a, STREAM_REASONING_END, NULL);
    agent_on_stream(a, STREAM_END, NULL);
    bool calls = st->nslots > 0;
    cJSON *msg = cJSON_CreateObject();
    cJSON_AddStringToObject(msg, "role", "assistant");
    if (st->content.len || calls) cJSON_AddStringToObject(msg, "content", st->content.s);
    else cJSON_AddNullToObject(msg, "content");
    if (calls) {
        cJSON *list = take_calls(st);
        name_calls(list);
        cJSON_AddItemToObject(msg, "tool_calls", list);
    }
    if (st->reasoning.len) cJSON_AddStringToObject(msg, "reasoning_content", st->reasoning.s);
    reply_set(out, msg, st->usage, st->model, st->finish);
}

chat_stream *chat_stream_new(Agent *a) {
    chat_stream *st = xmalloc(sizeof *st);
    memset(st, 0, sizeof *st);
    st->agent = a;
    sse_init(&st->sse, on_event, st);
    sb_init(&st->content);
    sb_init(&st->reasoning);
    return st;
}

bool chat_stream_feed(chat_stream *st, const char *data, size_t n) {
    return sse_feed(&st->sse, data, n);
}

void chat_stream_end(chat_stream *st) {
    sse_finish(&st->sse);
}

void chat_stream_free(chat_stream *st) {
    sse_free(&st->sse);
    sb_free(&st->content);
    sb_free(&st->reasoning);
    free(st->model);
    free(st->finish);
    free(st->fail_code);
    free(st->fail_body);
    for (int i = 0; i < st->nslots; i++) {
        cJSON_Delete(st->slots[i].call);
        sb_free(&st->slots[i].name);
        sb_free(&st->slots[i].arguments);
    }
    free(st->slots);
    cJSON_Delete(st->usage);
    free(st);
}

static void reply_from_json(const cJSON *data, Reply *r) {
    const cJSON *choice = cJSON_GetArrayItem(jobj(data, "choices"), 0), *msg = jobj(choice, "message");
    cJSON *out = cJSON_CreateObject();
    cJSON_AddStringToObject(out, "role", "assistant");
    if (jget_truthy(msg, "content")) cJSON_AddItemToObject(out, "content", cJSON_Duplicate(jobj(msg, "content"), true));
    else cJSON_AddStringToObject(out, "content", "");
    if (jget_truthy(msg, "tool_calls")) {
        cJSON *calls = cJSON_Duplicate(jobj(msg, "tool_calls"), true);
        name_calls(calls);
        cJSON_AddItemToObject(out, "tool_calls", calls);
    }
    const cJSON *reasoning = jget_truthy(msg, "reasoning_content") ? jobj(msg, "reasoning_content")
                             : jget_truthy(msg, "reasoning") ? jobj(msg, "reasoning") : NULL;
    if (reasoning) cJSON_AddItemToObject(out, "reasoning_content", cJSON_Duplicate(reasoning, true));
    reply_set(r, out, jobj(data, "usage"), jstr(data, "model"), jstr(choice, "finish_reason"));
}

/* Where an answer's bytes go: a stream is parsed as it comes, one JSON document is kept whole. */
typedef struct {
    chat_stream *st;
    bool streaming, decided, wants_stream;
    const http_result *res;
    sb raw;
} answer;

static bool on_data(void *ctx, const char *data, size_t n) {
    answer *in = ctx;
    if (!in->decided) {
        const char *type = in->res->content_type ? in->res->content_type : "";
        in->streaming = ci_find(type, "event-stream") || (in->wants_stream && !ci_find(type, "json"));
        in->decided = true;
    }
    in->st->agent->response_started = true;
    if (in->streaming) return chat_stream_feed(in->st, data, n);
    if (in->raw.len + n > MAX_ANSWER_BYTES) return false;
    sb_add(&in->raw, data, n);
    return true;
}

static const char *net_problem(const http_result *res, char **owned) {
    switch (res->net) {
    case NET_TIMEOUT: return "the service did not answer in time";
    case NET_REFUSED: return "the connection was refused (is the service running at that address?)";
    case NET_DNS: return "the service's address could not be found (DNS); check the network or api_base";
    default:
        *owned = fmt("could not reach the service: %s", res->error ? res->error : "no answer");
        return *owned;
    }
}

static void send_once(Agent *a, const char *token, CallResult *out, bool *retry_plain) {
    const cJSON *cfg = a->cfg;
    char *url = api_url(jstr(cfg, "api_base"), "/chat/completions");
    char *auth = token ? fmt("Authorization: Bearer %s", token) : NULL;
    cJSON *body = chat_body(a);
    char *raw = json_dump(body, JF_TIGHT);
    const char *headers[] = {"Content-Type: application/json", auth, NULL};
    http_result res;
    chat_stream *st = chat_stream_new(a);
    answer in = {.st = st, .res = &res, .wants_stream = jget_truthy(body, "stream")};
    sb_init(&in.raw);
    double idle = jnum(cfg, "stream_idle_timeout_ms", 300000) / 1000;
    http_request req = {.url = url, .headers = headers, .body = raw, .cancellable = true,
                        .idle_timeout_s = idle < 0.001 ? 0.001 : idle, .on_data = on_data, .ctx = &in};
    http_perform(&req, &res);
    if (in.streaming) chat_stream_end(st);
    bool complete = st->done || st->finish || st->fail_body;
    char *owned = NULL;
    out->retry_after = -1;
    if (res.net == NET_CANCELLED || g_cancel) {
        out->kind = CALL_CANCELLED;
    } else if (res.net == NET_TOO_LARGE && !complete) {
        out->kind = CALL_UNREADABLE;
        out->net = res.net;
        out->body = xstrdup(res.error);
    } else if (res.net != NET_OK && (res.started || a->response_started) && !complete) {
        out->kind = CALL_INTERRUPTED;
        out->body = xstrdup(res.net == NET_TIMEOUT ? "the service did not answer in time"
                            : res.error ? res.error : "the connection was cut");
        out->problem = xstrdup(res.net == NET_TIMEOUT ? "the service did not answer in time"
                               : "the connection was cut before the reply was finished");
    } else if (res.net != NET_OK && !complete) {
        out->kind = CALL_NETWORK;
        out->net = res.net;
        out->problem = xstrdup(net_problem(&res, &owned));
    } else if (res.status < 200 || res.status >= 300) {
        out->kind = CALL_HTTP;
        out->status = (int)res.status;
        out->body = utf8_clean(res.body.s, res.body.len);
        out->retry_after = parse_retry_after(res.retry_after);
        if (res.status == 400 && strstr(out->body, "stream_options") && jobj(body, "stream_options")) {
            a->no_stream_options = true;
            *retry_plain = true;
        }
    } else if (in.streaming && st->fail_body) {
        out->kind = CALL_STREAM_FAILURE;
        out->code = st->fail_code ? xstrdup(st->fail_code) : NULL;
        out->body = xstrdup(st->fail_body);
        out->retry_after = parse_retry_after(res.retry_after);
    } else if (in.streaming) {
        if (!st->done && !st->finish) {
            out->kind = CALL_INTERRUPTED;
            out->body = xstrdup("the stream ended before its final chunk");
            out->problem = xstrdup("the connection was cut before the reply was finished");
        } else {
            out->kind = CALL_OK;
            chat_stream_reply(st, &out->reply);
        }
    } else {
        /* A server that ignored "stream" answers with one JSON document, which must be a finished response. */
        cJSON *data = cJSON_Parse(in.raw.s);
        const cJSON *choice = cJSON_GetArrayItem(jobj(data, "choices"), 0);
        if (!data) {
            char *why = json_error(in.raw.s);
            out->kind = CALL_UNREADABLE;
            out->body = fmt("the API returned a response that could not be parsed (%s)", why ? why : "not JSON");
            free(why);
        } else if (!cJSON_IsObject(data)) {
            out->kind = CALL_INTERRUPTED;
            out->body = xstrdup("the API returned something else than a response object");
        } else if (jget_truthy(data, "error")) {
            out->kind = CALL_STREAM_FAILURE;
            out->body = wrap_error(jobj(data, "error"), &out->code);
        } else if (!cJSON_IsObject(jobj(choice, "message")) || !jobj(choice, "finish_reason")
                   || cJSON_IsNull(jobj(choice, "finish_reason"))) {
            char *text = json_dump(data, JF_ASCII), *cut = utf8_clip(text, 500);
            out->kind = CALL_INTERRUPTED;
            out->body = fmt("the API returned an unfinished response: %s", cut);
            free(text);
            free(cut);
        } else {
            out->kind = CALL_OK;
            reply_from_json(data, &out->reply);
        }
        if (out->kind == CALL_INTERRUPTED && !out->problem)
            out->problem = xstrdup("the connection was cut before the reply was finished");
        cJSON_Delete(data);
    }
    if (out->body && !out->code && out->kind == CALL_HTTP) out->code = error_code(out->body);
    free(owned);
    free(url);
    free(auth);
    free(raw);
    cJSON_Delete(body);
    chat_stream_free(st);
    sb_free(&in.raw);
    http_result_free(&res);
}

void call_result_free(CallResult *r) {
    free(r->body);
    free(r->code);
    free(r->problem);
    cJSON_Delete(r->reply.message);
    free(r->reply.model);
    memset(r, 0, sizeof *r);
}

void chat_send(Agent *a, const char *token, CallResult *out) {
    bool retry_plain = false;
    memset(out, 0, sizeof *out);
    send_once(a, token, out, &retry_plain);
    if (retry_plain) {                      /* a server that does not know stream_options: asked again without */
        call_result_free(out);
        retry_plain = false;
        send_once(a, token, out, &retry_plain);
    }
}
