/* One ReAct loop; the model decides everything else, including what stays in its context.

   A run lives in a session directory (session.c, docs/sessions.md). transcript.json holds the messages sent to the
   model, rewritten after every turn; an edited file replaces the in-memory transcript before the next call
   (reverted, with the error shown, if the API rejects it). state.json holds the counters and the hash of the
   transcript as last written, which is how an edit is told apart from this process's own save. */
#include "barec.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#define RETRY_DELAY_S 0.5           /* the first wait; each retry doubles it */
#define MAX_WAIT_S 60.0
#define DEFAULT_RETRIES 5
#define NO_RESULT "[harness] this tool call has no result: the agent process stopped before it returned"
/* A server's answer to a tool call without a result. */
#define UNPAIRED "No tool output found for function call|must be followed by tool messages responding to each"
#define CONTEXT_OVERFLOW "context[_ ](length|window)|exceeds.*context (window|length)|maximum context|" \
                 "prompt (is )?too long|input token count.*exceeds|maximum prompt length|" \
                 "exceeded model token limit|context window exceeds|reduce the length of the messages|" \
                 "exceeds the available context size|exceeded the model's context size"

static const char *const NON_RETRYABLE[] = {
    "invalid_api_key", "authentication_error", "permission_error", "invalid_request_error", "context_length_exceeded",
    "model_not_found", NULL};

static bool non_retryable(const char *code) {
    for (int i = 0; code && NON_RETRYABLE[i]; i++)
        if (!strcmp(code, NON_RETRYABLE[i])) return true;
    return false;
}

long long meta_int(const Agent *a, const char *key) {
    return (long long)jnum(a->meta, key, 0);
}

void meta_add(Agent *a, const char *key, double by) {
    jset_num(a->meta, key, jnum(a->meta, key, 0) + by);
}

static const cJSON *cfg(const Agent *a, const char *key) {
    return jobj(a->cfg, key);
}

/* ---- files ----------------------------------------------------------------------------------------------------- */
Agent *agent_new(const char *root) {
    Agent *a = xmalloc(sizeof *a);
    memset(a, 0, sizeof *a);
    a->h = xstrdup(root);
    a->out_dir = path_join(root, "log/outputs");
    a->cfg = default_config();
    a->items = cJSON_CreateArray();
    a->prompt = xstrdup("");
    a->lock_fd = -1;
    a->log_to_stderr = true;
    a->with_context = true;
    cJSON *m = a->meta = cJSON_CreateObject();
    cJSON_AddNumberToObject(m, "turn", 0);
    cJSON_AddNumberToObject(m, "t0", now_s());
    cJSON_AddStringToObject(m, "status", "running");
    cJSON_AddNullToObject(m, "finish_summary");
    static const char *const counters[] = {"model_calls", "input_tokens", "cached_tokens", "output_tokens",
                                           "reasoning_tokens", "last_context_tokens", "model_latency_s",
                                           "throttle_waits", "throttle_wait_s", "tool_calls", "bash_calls",
                                           "transcript_edits", NULL};
    for (int i = 0; counters[i]; i++) cJSON_AddNumberToObject(m, counters[i], 0);
    cJSON_AddStringToObject(m, "transcript_sha", "");
    cJSON_AddStringToObject(m, "version", BAREC_VERSION);
    cJSON_AddNullToObject(m, "auth");
    struct passwd *pw = getpwuid(getuid());
    const char *named = getenv("LOGNAME");
    if (!named || !*named) named = getenv("USER");
    a->user = xstrdup(named && *named ? named : pw ? pw->pw_name : "the current user");
    return a;
}

void agent_free(Agent *a) {
    if (!a) return;
    agent_close(a);
    free(a->h);
    free(a->out_dir);
    free(a->prompt);
    free(a->user);
    cJSON_Delete(a->cfg);
    cJSON_Delete(a->meta);
    cJSON_Delete(a->items);
    sl_free(&a->notes);
    free(a->io_error);
    free(a);
}

void agent_observe(Agent *a, const char *kind, cJSON *data) {
    if (a->observer) a->observer(a->observer_ctx, kind, data);
    cJSON_Delete(data);
}

void agent_log(Agent *a, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    char msg[8192];
    vsnprintf(msg, sizeof msg, format, ap);
    va_end(ap);
    char stamp[16];
    time_t t = time(NULL);
    struct tm tm = {0};
    localtime_r(&t, &tm);
    strftime(stamp, sizeof stamp, "%H:%M:%S", &tm);
    char *line = fmt("%s %s\n", stamp, msg);
    if (a->log_to_stderr) fputs(line, stderr);
    free(line);
}

static cJSON *one(const char *key, const char *value) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, key, value);
    return o;
}

void agent_load_config(Agent *a) {
    char *path = path_join(a->h, "config.json"), *raw = read_file(path, NULL);
    free(path);
    if (!raw) return;
    cJSON *data = cJSON_ParseWithOpts(raw, NULL, true);
    char *why = NULL;
    if (!data) why = json_error(raw);
    else if (!cJSON_IsObject(data)) why = xstrdup("config.json must be a JSON object");
    free(raw);
    if (why || !data) {
        /* valid JSON with a wrong value is not a syntax error, and the note must not send the model looking for one */
        sl_take(&a->notes, fmt(data ? "[harness] config.json could not be used (%s); the previous settings stay in "
                                      "effect."
                                    : "[harness] config.json is not valid JSON (%s); the previous settings stay in "
                                      "effect.",
                               why ? why : "invalid JSON"));
        free(why);
        cJSON_Delete(data);
        return;
    }
    cJSON *merged = default_config();
    const cJSON *field;
    cJSON_ArrayForEach(field, data) jset(merged, field->string, cJSON_Duplicate(field, true));
    if (!jget_truthy(data, "api_key_env")) jset(merged, "api_key_env", cJSON_CreateNull());
    cJSON_Delete(data);
    cJSON_Delete(a->cfg);
    a->cfg = merged;
}

static void load_prompt(Agent *a) {
    /* Not kept in the session: the prompt is the binary's, plus a note when a person is there. */
    char *raw = fmt("%s%s", PROMPT_MD, jget_truthy(a->meta, "interactive") ? INTERACTIVE_NOTE : "");
    /* The prompt names the transcript by its real path, wherever this session lives. */
    char *transcript = path_join(a->h, "transcript.json");
    char *named = str_replace(raw, "{transcript_path}", transcript);
    char *whole = str_replace(named, "{image_part}", "an image_url part");
    free(a->prompt);
    a->prompt = whole;
    free(named);
    free(transcript);
    free(raw);
}

void agent_append_note(Agent *a, const char *text) {
    cJSON_AddItemToArray(a->items, chat_user(text));
}

static void flush_notes(Agent *a) {
    if (!a->notes.n) return;
    char *text = sl_join(&a->notes, "\n");
    agent_append_note(a, text);
    free(text);
    sl_free(&a->notes);
}

/* ---- saving ----------------------------------------------------------------------------------------------------
   transcript.json and state.json are each replaced whole by a rename, but a save of both is two renames. So a save
   first records in state.json what it is about to do (a "pending" entry with the transcript's old and new hashes),
   then replaces transcript.json, then writes state.json without the entry. Opening finds out from the transcript's
   hash which of the two happened. Between those saves, state.json also keeps the items of the turn under way (the
   "tail"): the model's reply with its calls is in it before any command runs, and each result after it. */

/* A storage failure is kept with its file and cause for whoever reports the outcome. */
static int io_failed(Agent *a, char *error) {
    free(a->io_error);
    a->io_error = error;
    return -1;
}

static cJSON *state_now(Agent *a) {
    cJSON *st = cJSON_Duplicate(a->meta, true);
    jset_bool(st, "transcript_edit_pending", a->edited_pending);
    cJSON *it = a->items->child;
    for (int i = 0; it && i < a->saved_len; i++) it = it->next;
    if (it) {
        cJSON *tail = cJSON_AddArrayToObject(st, "tail");
        for (; it; it = it->next) cJSON_AddItemToArray(tail, cJSON_Duplicate(it, true));
    }
    return st;
}

int agent_save_meta(Agent *a) {
    cJSON *st = state_now(a);
    char *error = NULL;
    int rc = state_save(a->h, st, &error) == 0 ? 0 : io_failed(a, error);
    cJSON_Delete(st);
    return rc;
}

/* The conversation as transcript.json holds it. */
static char *transcript_text(const Agent *a) {
    cJSON *wrap = cJSON_CreateObject();
    cJSON_AddItemReferenceToObject(wrap, "items", a->items);
    char *text = json_dump(wrap, JF_INDENT), *raw = fmt("%s\n", text);
    cJSON_Delete(wrap);
    free(text);
    return raw;
}

/* Keeps raw as the transcript to go back to when the server refuses an edit; -1 with *error. */
static int save_last_good(const Agent *a, const char *raw, size_t len, char **error) {
    char *last = path_join(a->h, LAST_GOOD), *logs = path_dir(last);
    int rc = mkdir_p(logs, 0777) == 0 && write_file_atomic(last, raw, len) == 0 ? 0 : -1;
    if (rc != 0) *error = fmt("could not save %s: %s", last, strerror(errno));
    free(logs);
    free(last);
    return rc;
}

int agent_save_transcript(Agent *a, bool good) {
    char *raw = transcript_text(a), *path = path_join(a->h, "transcript.json");
    char sha[65], *error = NULL;
    size_t len = strlen(raw);
    sha256_hex(raw, len, sha);
    /* An edited transcript becomes "last good" only once the API has accepted it; a crashed turn never does. */
    bool keep = good && !a->edited_pending;
    cJSON *st = state_now(a), *pending = cJSON_AddObjectToObject(st, "pending");
    cJSON_AddStringToObject(pending, "old", a->sha);
    cJSON_AddStringToObject(pending, "new", sha);
    cJSON_AddNumberToObject(pending, "items", cJSON_GetArraySize(a->items));
    cJSON_AddBoolToObject(pending, "last_good", keep);
    int rc = state_save(a->h, st, &error) == 0 ? 0 : io_failed(a, error);
    cJSON_Delete(st);
    if (rc == 0 && write_file_atomic(path, raw, len) != 0) {
        /* The recorded sha stays that of the file on disk: otherwise the old file would look like a person's edit and
           replace this turn in memory. */
        rc = io_failed(a, fmt("could not save %s: %s", path, strerror(errno)));
    } else if (rc == 0) {
        a->saved_bytes = (long)len;
        memcpy(a->sha, sha, sizeof sha);
        a->saved_len = cJSON_GetArraySize(a->items);
        jset_str(a->meta, "transcript_sha", a->sha);
        jset_num(a->meta, "transcript_items", a->saved_len);
        if (keep && save_last_good(a, raw, len, &error) != 0) rc = io_failed(a, error);
        if (rc == 0) rc = agent_save_meta(a);
    }
    free(path);
    free(raw);
    return rc;
}

/* In state.json while an edit waits for the server's verdict: how many items came from the edited file. Those after
   them (the person's message, this turn's calls and results) are not part of the edit and outlive its refusal. */
#define EDITED_ITEMS "transcript_edited_items"

static int edited_items(const Agent *a) {
    return (int)jnum(a->meta, EDITED_ITEMS, cJSON_GetArraySize(a->items));
}

static cJSON *num_or_null(bool has, double value) {
    return has ? cJSON_CreateNumber(value) : cJSON_CreateNull();
}

/* Takes items, an edited transcript, as the conversation. Items in memory past what was last written (this turn's
   model output and tool results, when the edit happened mid-turn through bash) are kept after them. */
static void adopt(Agent *a, cJSON *items, int before, const char *when, size_t bytes) {
    int total = cJSON_GetArraySize(a->items), tail = total > a->saved_len ? total - a->saved_len : 0;
    int after = cJSON_GetArraySize(items);
    while (cJSON_GetArraySize(a->items) > a->saved_len) {
        cJSON *moved = cJSON_DetachItemFromArray(a->items, a->saved_len);
        cJSON_AddItemToArray(items, moved);
    }
    cJSON_Delete(a->items);
    a->items = items;
    a->saved_len = after;
    a->edited_pending = true;
    jset_num(a->meta, EDITED_ITEMS, after);
    meta_add(a, "transcript_edits", 1);
    char *kept = tail ? fmt("; the %d items of the current turn were appended after them", tail) : xstrdup("");
    sl_take(&a->notes, fmt("[harness] loaded your edited transcript.json (%d -> %d items%s).", before, after, kept));
    free(kept);
    cJSON *f = cJSON_CreateObject();
    cJSON_AddStringToObject(f, "when", when);
    cJSON_AddNumberToObject(f, "items_before", before);
    cJSON_AddNumberToObject(f, "items_after", after);
    cJSON_AddNumberToObject(f, "tail", tail);
    cJSON_AddNumberToObject(f, "bytes_before", (double)a->saved_bytes);
    cJSON_AddNumberToObject(f, "bytes_after", (double)bytes);
    a->saved_bytes = (long)bytes;
    agent_observe(a, "transcript_edit", f);
}

/* Adopt transcript.json if it is no longer what this session last wrote. */
void agent_load_transcript_if_edited(Agent *a, const char *when) {
    char *path = path_join(a->h, "transcript.json");
    size_t len = 0;
    char *raw = read_file(path, &len), sha[65], *why = NULL;
    free(path);
    if (!raw) return;
    sha256_hex(raw, len, sha);
    if (!strcmp(sha, a->sha)) {
        free(raw);
        return;
    }
    cJSON *items = transcript_parse(raw, len, &why);
    memcpy(a->sha, sha, sizeof sha);
    if (why) {
        sl_take(&a->notes, fmt("[harness] transcript.json was edited but could not be loaded (%s); the previous "
                               "transcript is used.", why));
        free(why);
    } else {
        adopt(a, items, a->saved_len, when, len);
    }
    free(raw);
}

/* A save that was cut short: the transcript's hash says whether it was replaced. Anything else is a change nobody can
   attribute, and the session is not opened on a guess. */
static int reconcile(Agent *a, cJSON *pending, cJSON **tail, char **error) {
    char *path = path_join(a->h, "transcript.json"), sha[65] = "";
    size_t len = 0;
    char *raw = read_file(path, &len);
    if (raw) sha256_hex(raw, len, sha);
    const char *old = jstr(pending, "old") ? jstr(pending, "old") : "", *new = jstr(pending, "new");
    int rc = 0;
    if (raw && new && !strcmp(sha, new)) {
        jset_str(a->meta, "transcript_sha", sha);
        jset_num(a->meta, "transcript_items", jnum(pending, "items", 0));
        cJSON_Delete(*tail);                        /* the new transcript holds it */
        *tail = NULL;
        if (jget_truthy(pending, "last_good")) rc = save_last_good(a, raw, len, error);
    } else if (strcmp(sha, old)) {
        *error = fmt("a save of session %s was cut short, and transcript.json has changed since, so barec cannot tell "
                     "which conversation is current. Check %s (%s is the last one the server accepted), then remove "
                     "\"pending\" from %s/%s to open it", path_base(a->h), path, LAST_GOOD, a->h, STATE_FILE);
        rc = -1;
    }
    free(raw);
    free(path);
    return rc;
}

/* The conversation as it was left: the file, compared with the hash saved with it, then the turn that was under way.
   A file changed while the session was closed is an edit like any other; one that cannot be read stops the open
   rather than starting empty. Takes tail. */
static int load_transcript(Agent *a, cJSON *tail, char **error) {
    cJSON_Delete(a->items);
    a->items = tail ? tail : cJSON_CreateArray();
    a->saved_len = 0;
    char *path = path_join(a->h, "transcript.json"), *why = NULL;
    size_t len = 0;
    errno = 0;
    char *raw = read_file(path, &len);
    int rc = 0;
    if (!raw && errno == ENOENT && !*a->sha) {
        /* a session that has not had its first message yet */
    } else if (!raw) {
        *error = fmt("cannot read %s: %s", path, strerror(errno ? errno : EIO));
        rc = -1;
    } else {
        cJSON *items = transcript_parse(raw, len, &why);
        char sha[65];
        sha256_hex(raw, len, sha);
        if (!items) {
            *error = fmt("%s cannot be read (%s). Fix it, or copy %s over it", path, why, LAST_GOOD);
            rc = -1;
        } else if (!strcmp(sha, a->sha)) {
            a->saved_len = cJSON_GetArraySize(items);
            a->saved_bytes = (long)len;
            while (a->items->child) cJSON_AddItemToArray(items, cJSON_DetachItemViaPointer(a->items, a->items->child));
            cJSON_Delete(a->items);
            a->items = items;
        } else {
            adopt(a, items, (int)jnum(a->meta, "transcript_items", 0), "while closed", len);
            memcpy(a->sha, sha, sizeof sha);
        }
    }
    free(why);
    free(raw);
    free(path);
    return rc;
}

/* Give tool calls left without a result (a crash mid-turn) an error result, so the next request is valid. */
static int repair_tool_pairs(Agent *a) {
    const cJSON *own = cJSON_GetArrayItem(a->items, edited_items(a)), *it;
    int added = chat_pair_calls(a->items, NO_RESULT);
    if (added) {
        if (a->edited_pending) {                    /* results put among the edited items moved where they end */
            int edited = 0;
            for (it = a->items->child; it && it != own; it = it->next) edited++;
            jset_num(a->meta, EDITED_ITEMS, edited);
        }
        sl_take(&a->notes, fmt("[harness] %d tool call(s) had no result because the agent process stopped "
                               "before they returned; each got an error result. Re-run them if still needed.", added));
        if (agent_save_transcript(a, true) != 0) return -1;
    }
    return added;
}

/* Takes the session's lock, held until agent_close, and loads where it was left. */
int agent_open(Agent *a, char **error) {
    *error = session_unsupported(a->h);
    if (*error) return EXIT_ERROR;
    int rc = session_lock(a->h, &a->lock_fd, error);
    if (rc != 0) return rc;
    cJSON *state = state_load(a->h, error);
    if (!state) {
        agent_close(a);
        return EXIT_ERROR;
    }
    cJSON *pending = cJSON_DetachItemFromObjectCaseSensitive(state, "pending");
    cJSON *tail = cJSON_DetachItemFromObjectCaseSensitive(state, "tail");
    const cJSON *field;
    cJSON_ArrayForEach(field, state) jset(a->meta, field->string, cJSON_Duplicate(field, true));
    cJSON_Delete(state);
    if (!cJSON_IsArray(tail)) {
        cJSON_Delete(tail);
        tail = NULL;
    }
    bool settle = pending != NULL;
    rc = settle ? reconcile(a, pending, &tail, error) : 0;
    cJSON_Delete(pending);
    a->edited_pending = jget_truthy(a->meta, "transcript_edit_pending");
    snprintf(a->sha, sizeof a->sha, "%s", jstr(a->meta, "transcript_sha") ? jstr(a->meta, "transcript_sha") : "");
    agent_load_config(a);
    load_prompt(a);
    if (rc != 0 || load_transcript(a, tail, error) != 0) {
        if (rc != 0) cJSON_Delete(tail);
        agent_close(a);
        return EXIT_ERROR;
    }
    /* a save that was cut short is settled now, on disk too */
    if ((settle && agent_save_meta(a) != 0) || repair_tool_pairs(a) < 0) {
        *error = xstrdup(a->io_error);
        agent_close(a);
        return EXIT_ERROR;
    }
    return 0;
}

void agent_close(Agent *a) {
    session_unlock(&a->lock_fd);
}

void agent_on_stream(Agent *a, int event, const char *delta) {
    if (!a->observer || event == STREAM_REASONING_END) return;
    static const char *const kinds[] = {"text", "reasoning", "", "stream_end"};
    cJSON *data = cJSON_CreateObject();
    if (delta) cJSON_AddStringToObject(data, "delta", delta);
    agent_observe(a, kinds[event], data);
}

/* ---- model ----------------------------------------------------------------------------------------------------- */
static void model_error(ModelError *e, int status, const char *body) {
    e->status = status;
    e->body = xstrdup(body ? body : "");
    e->code = error_code(e->body);
    e->retried_s = 0;
}

static void model_error_free(ModelError *e) {
    free(e->body);
    free(e->code);
    memset(e, 0, sizeof *e);
}

static char *model_error_text(const ModelError *e) {
    char *cut = utf8_clip(e->body, 2000), *out = e->status ? fmt("HTTP %d: %s", e->status, cut) : xstrdup(cut);
    free(cut);
    return out;
}

static bool overflow(const ModelError *e) {
    if (re_search("rate limit|too many requests|throttl", e->body)) return false;
    return e->status == 413 || (e->code && !strcmp(e->code, "context_length_exceeded"))
        || re_search(CONTEXT_OVERFLOW, e->body);
}

static bool image_input_error(const char *body) {
    return re_search("invalid_image(_[a-z]+)?|invalid image|image data.*(invalid|valid image|decode)", body);
}

static bool rejects_transcript_edit(const ModelError *e) {
    if (e->status == 400) return true;
    char *message = error_detail(e->body);
    bool out = false;
    if (e->status == 422) {
        /* Only content-schema diagnostics identify the edited history, not tool definitions or model settings. */
        out = re_search("(^|[^a-z0-9_])(messages|input)(\\[[0-9]+\\]|\\.[0-9]+)(\\.content)?([[:space:]]|:|$)", message)
              && re_search("(missing field|invalid type|unknown variant|unknown field)", message);
    }
    free(message);
    return out;
}

static bool local_host(const Agent *a) {
    char *host = url_host(jstr(a->cfg, "api_base"));
    bool local = !strcmp(host, "localhost") || !strcmp(host, "::1") || !strcmp(host, "0.0.0.0")
                 || starts_with(host, "127.");
    free(host);
    return local;
}

static int max_retries(const Agent *a) {
    const cJSON *v = cfg(a, "max_retries");
    double n = cJSON_IsNumber(v) ? v->valuedouble : DEFAULT_RETRIES;
    return n < 0 ? 0 : n > 100 ? 100 : (int)n;
}

/* Exponential with jitter, so parallel runs do not retry in step, or the server's own Retry-After; either way at most
   a minute, since a run nobody watches must not sleep for whatever a header says. */
static double retry_delay(int attempt, double retry_after) {
    double wait = retry_after >= 0 ? retry_after
                  : RETRY_DELAY_S * pow(2, attempt > 16 ? 16 : attempt) * (0.9 + 0.2 * rand() / (double)RAND_MAX);
    return wait > MAX_WAIT_S ? MAX_WAIT_S : wait;
}

/* Returns false when the person stopped the turn while it waited. */
static bool cancellable_sleep(double seconds) {
    double until = mono_s() + seconds;
    while (!g_cancel) {
        double left = until - mono_s();
        if (left <= 0) return true;
        sleep_s(left < 0.05 ? left : 0.05);
    }
    return false;
}


static cJSON *cut_details(void) {
    return one("reason", "length");
}

static void send_once(Agent *a, const char *token, CallResult *r) {
    double t1 = now_s();
    a->response_started = false;
    chat_send(a, token, r);
    if (r->kind == CALL_OK) r->reply.latency_s = now_s() - t1;
}

/* The failure a result that is not a reply stands for. */
static void failure_of(const CallResult *r, ModelError *e) {
    bool answered = r->kind == CALL_HTTP || r->kind == CALL_STREAM_FAILURE || r->kind == CALL_UNREADABLE;
    model_error(e, r->kind == CALL_HTTP ? r->status : answered ? 200 : 0, answered ? r->body : r->problem);
    free(e->code);
    e->code = r->code ? xstrdup(r->code) : NULL;
}

/* Whether another attempt can get another answer: none came, the reply broke off, or the server is busy or failing.
   Some servers report an overflow as a 5xx; resending cannot make it fit. */
static bool retryable(Agent *a, const CallResult *r, const ModelError *e) {
    if (r->kind == CALL_NETWORK) return r->net != NET_TLS && !(r->net == NET_REFUSED && local_host(a));
    if (r->net == NET_TOO_LARGE) return false;      /* asked again, the server would send as much again */
    if (r->kind == CALL_INTERRUPTED || r->kind == CALL_UNREADABLE) return true;
    if (r->kind == CALL_HTTP && r->status != 429 && r->status < 500) return false;
    return !non_retryable(e->code) && !overflow(e) && !image_input_error(e->body)
           && !(a->edited_pending && rejects_transcript_edit(e));
}

static char *retry_reason(const CallResult *r) {
    if (r->kind == CALL_HTTP) return fmt("HTTP %d", r->status);
    if (r->kind == CALL_STREAM_FAILURE) return fmt("the stream failed (%s)", r->code ? r->code : "no error code");
    if (r->kind == CALL_UNREADABLE) return xstrdup("the response could not be read");
    return xstrdup(r->problem ? r->problem : "no answer");
}

/* api_base as it may be shown: a user:password@ in it must not reach an error, the log or the output. */
static char *shown_url(const char *url) {
    if (!url) return xstrdup("");
    const char *from = strstr(url, "://");
    from = from ? from + 3 : url;
    const char *at = strchr(from, '@'), *end = from + strcspn(from, "/?#");
    if (!at || at > end) return xstrdup(url);
    return fmt("%.*s%s", (int)(from - url), url, at + 1);
}

/* A server on this machine that refuses the connection is not running; waiting does not start it. */
static void nothing_listening(Agent *a, ModelError *e) {
    char *url = shown_url(jstr(a->cfg, "api_base")), *netloc = url_netloc(url);
    char *text = fmt("nothing is listening at %s (the connection was refused). That address is on this machine: "
                     "start the server there, or point api_base at the right port", netloc);
    model_error_free(e);
    model_error(e, 0, text);
    free(text);
    free(netloc);
    free(url);
}

/* 0 with *reply; 1 with *err; -1 when the person stopped the turn. */
static int call_model(Agent *a, Reply *reply, ModelError *err) {
    if (!jget_truthy(a->cfg, "api_base")) {         /* a session's config.json that was edited, or cannot be used */
        model_error_free(err);
        model_error(err, 0, NO_SERVER);
        return 1;
    }
    int limit = max_retries(a);
    double waited = 0;
    CallResult r = {0};
    for (int attempt = 0;; attempt++) {
        if (g_cancel) break;
        char *bad_key = NULL, *token = config_api_key(a->cfg, &bad_key);
        jset_str(a->meta, "auth", token ? "api_key" : "none");
        if (bad_key) {
            model_error_free(err);
            model_error(err, 0, bad_key);
            free(bad_key);
            return 1;
        }
        call_result_free(&r);
        send_once(a, token, &r);
        free(token);
        if (r.kind == CALL_CANCELLED || g_cancel) break;
        if (r.kind == CALL_OK) {
            *reply = r.reply;
            memset(&r.reply, 0, sizeof r.reply);
            call_result_free(&r);
            model_error_free(err);                  /* an earlier attempt's failure */
            return 0;
        }
        model_error_free(err);
        failure_of(&r, err);
        if (attempt >= limit || !retryable(a, &r, err)) {
            if (r.kind == CALL_NETWORK && r.net == NET_REFUSED && local_host(a)) nothing_listening(a, err);
            err->retried_s = waited;
            char *text = model_error_text(err);
            agent_log(a, "model call failed: %s", text);
            free(text);
            call_result_free(&r);
            return 1;
        }
        double wait = retry_delay(attempt, r.retry_after);
        char *reason = retry_reason(&r), *detail = err->status ? error_detail(err->body) : xstrdup("");
        char *cut = utf8_clip(detail, 2000);
        agent_log(a, "model call failed (%s); retrying in %.1fs (retry %d of %d)", reason, wait, attempt + 1, limit);
        cJSON *d = one("reason", reason);
        cJSON_AddItemToObject(d, "status", num_or_null(err->status > 0, err->status));
        cJSON_AddNumberToObject(d, "wait_s", wait);
        cJSON_AddNumberToObject(d, "attempt", attempt + 1);
        cJSON_AddNumberToObject(d, "max_retries", limit);
        cJSON_AddStringToObject(d, "detail", cut);
        agent_observe(a, "retry", d);
        free(reason);
        free(detail);
        free(cut);
        if (!cancellable_sleep(wait)) break;
        waited += wait;
        if (r.status == 429 || r.status >= 500) {
            meta_add(a, "throttle_waits", 1);
            meta_add(a, "throttle_wait_s", wait);
        }
    }
    call_result_free(&r);
    return -1;
}

/* A failed model call in words the person can act on: who answered, what it means, the service's own message, and
   what to do. */
static char *failure_text(Agent *a, const ModelError *e) {
    char *host = url_host(jstr(a->cfg, "api_base"));
    if (!*host) {
        free(host);
        host = xstrdup("the service");
    }
    char *raw = e->status ? error_detail(e->body) : xstrdup(e->body);
    size_t n = strlen(raw);
    bool ended = n && strchr(".!?", raw[n - 1]);
    const char *space = strrchr(raw, ' ');
    bool link = starts_with(space ? space + 1 : raw, "http://") || starts_with(space ? space + 1 : raw, "https://");
    /* a sentence ends with a full stop, unless it ends with a link, which the stop would break when clicked */
    char *detail = ended || link ? xstrdup(raw) : fmt("%s.", raw);
    char *retried = e->retried_s >= 0.5 ? fmt(", still after retrying for %.0fs", e->retried_s) : xstrdup("");
    const char *env = jstr(a->cfg, "api_key_env");
    const char *model = jstr(a->cfg, "model") ? jstr(a->cfg, "model") : "unset";
    int s = e->status;
    char *out;
    if (s == 0) out = fmt("No answer from %s%s: %s", host, retried, detail);
    else if (s == 401 && !(env && *env))
        out = fmt("%s asked for an API key and none was sent (HTTP 401): %s Name the variable that holds the key for "
                  "this address with --api-key-env (or \"api_key_env\" in config.json).", host, detail);
    else if (s == 401)
        out = fmt("%s did not accept the API key (HTTP 401): %s Check the key in $%s.", host, detail, env);
    else if (s == 403) out = fmt("%s refused the request (HTTP 403): %s", host, detail);
    else if (s == 404)
        out = fmt("%s does not know the model %s or the address (HTTP 404): %s Pick another model with --model, or "
                  "check api_base.", host, model, detail);
    else if (s == 413) out = fmt("The request is too large for %s (HTTP 413): %s", host, detail);
    else if (s == 429) out = fmt("%s is limiting requests from this account (HTTP 429)%s: %s", host, retried, detail);
    else if (s >= 500) out = fmt("%s is failing (HTTP %d)%s: %s", host, s, retried, detail);
    else if (s == 200) out = fmt("%s sent a reply that could not be read%s: %s", host, retried, detail);
    else out = fmt("%s answered HTTP %d: %s", host, s, detail);
    free(host);
    free(raw);
    free(detail);
    free(retried);
    return out;
}

/* The model decides what stays in its context, but one that never looks at the meter runs into the end of it. So it
   is told once each time the context grows past fold_hint_percent of the window: again only after it was brought
   below. */
static void hint_to_fold(Agent *a, double before, double now) {
    double window = jnum(a->cfg, "context_window", 0), mark = window * jnum(a->cfg, "fold_hint_percent", 50) / 100;
    const cJSON *wanted = cfg(a, "status_line");    /* folding cuts at status lines */
    if (mark <= 0 || before >= mark || now < mark || (wanted && !jtruthy(wanted))) return;
    /* said calmly: told only that the run stops when it is full, a model took 22% for nearly full */
    sl_take(&a->notes, fmt("[harness] the context is %.0f%% full%s. If finished turns are no longer needed in full, "
                           "you can fold them into a summary (the context skill says how).", floor(now / window * 100),
                           now < window * 0.75 ? "; there is still room" : ""));
}

static void account(Agent *a, const Reply *reply) {
    double inp = reply->input, cached = reply->cached, out = reply->output, reasoning = reply->reasoning;
    meta_add(a, "input_tokens", inp);
    meta_add(a, "cached_tokens", cached);
    meta_add(a, "output_tokens", out);
    meta_add(a, "reasoning_tokens", reasoning);
    meta_add(a, "model_calls", 1);
    hint_to_fold(a, jnum(a->meta, "last_context_tokens", 0), inp);
    jset_num(a->meta, "last_context_tokens", inp);
    double latency = reply->latency_s;
    jset_num(a->meta, "model_latency_s", round((jnum(a->meta, "model_latency_s", 0) + latency) * 10) / 10);
    cJSON *f = cJSON_CreateObject();
    jset_str(f, "model", reply->model);
    cJSON_AddItemToObject(f, "request_model", cJSON_Duplicate(cfg(a, "model"), true));
    cJSON_AddStringToObject(f, "status", reply->cut ? "incomplete" : "completed");
    cJSON_AddNumberToObject(f, "input_tokens", inp);
    cJSON_AddNumberToObject(f, "cached_tokens", cached);
    cJSON_AddNumberToObject(f, "output_tokens", out);
    cJSON_AddNumberToObject(f, "reasoning_tokens", reasoning);
    cJSON_AddNumberToObject(f, "latency_s", round(latency * 10) / 10);
    cJSON_AddItemToObject(f, "incomplete", reply->cut ? cut_details() : cJSON_CreateNull());
    agent_observe(a, "usage", f);
}

/* ---- loop ------------------------------------------------------------------------------------------------------ */
char *agent_status_line(Agent *a) {
    const cJSON *m = a->meta;
    char *w = jget_truthy(a->cfg, "context_window") ? group_digits((long long)jnum(a->cfg, "context_window", 0)) : NULL;
    char *window = w ? fmt(" / %s", w) : xstrdup("");
    char *used = group_digits(meta_int(a, "last_context_tokens")), *in = group_digits(meta_int(a, "input_tokens"));
    char *cached = group_digits(meta_int(a, "cached_tokens")), *out = group_digits(meta_int(a, "output_tokens"));
    char *line = fmt("[harness] turn %lld | context %s%s tokens | total in %s (cached %s) out %s | %.1f min elapsed",
                     meta_int(a, "turn"), used, window, in, cached, out, (now_s() - jnum(m, "t0", now_s())) / 60);
    free(w);
    free(window);
    free(used);
    free(in);
    free(cached);
    free(out);
    return line;
}

/* Where the turn ended, saved with the conversation. */
static int finish(Agent *a, const char *status, const char *summary) {
    jset_str(a->meta, "status", status);
    jset_str(a->meta, "finish_summary", summary);
    agent_log(a, "finished: %s after %lld turns", status, meta_int(a, "turn"));
    return agent_save_transcript(a, true);
}

/* The person stopped the turn. Close tool calls left without a result so the transcript stays valid. */
static int interrupted(Agent *a) {
    cJSON *open = chat_open_calls(a->items);
    const cJSON *id;
    cJSON_ArrayForEach(id, open)
        cJSON_AddItemToArray(a->items, chat_tool_result(cJSON_IsString(id) ? id->valuestring : NULL,
                                                        "[interrupted by the user before this finished]"));
    cJSON_Delete(open);
    sl_add(&a->notes, "[harness] the user interrupted your previous turn.");
    g_cancel = 0;
    return agent_save_transcript(a, true);
}

/* Why a tool call cannot run as given, or NULL. Streamed tool inputs can arrive truncated or mistyped. */
static char *invalid_arguments(Agent *a, const char *name, const cJSON *args, long *timeout) {
    if (!cJSON_IsObject(args)) return fmt("%s: arguments must be a JSON object; nothing was run", name);
    if (strcmp(name, "bash")) return NULL;
    if (!cJSON_IsString(jobj(args, "command"))) {
        char *text = json_dump(args, JF_ASCII), *cut = utf8_clip(text, 500);
        char *out = fmt("%s: missing or invalid argument(s) command; nothing was run. Received: %s", name, cut);
        free(text);
        free(cut);
        return out;
    }
    return bash_timeout(a->cfg, args, timeout);
}

static char *context_full(Agent *a) {
    char *w = jget_truthy(a->cfg, "context_window") ? group_digits((long long)jnum(a->cfg, "context_window", 0)) : NULL;
    char *window = w ? fmt(" of %s", w) : xstrdup(""), *last = group_digits(meta_int(a, "last_context_tokens"));
    char *out = fmt("the context no longer fits the model's window%s tokens (last request: %s tokens before this turn)",
                    window, last);
    free(w);
    free(window);
    free(last);
    return out;
}

static const char *done(char **summary, const char *status, char *text) {
    *summary = text;
    return status;
}

/* A state that could not be kept ends the turn: nothing more is sent or run on top of it, and a command is never run
   again to make up for a lost result. */
static const char *unsaved(Agent *a, char **summary, bool ran) {
    return done(summary, "error", fmt(ran ? "%s. The command ran, but its result could not be saved; it is not run "
                                            "again, and nothing more was sent or run"
                                          : "%s. Nothing more was sent or run", a->io_error));
}

/* The one place that says how each way a turn ends is reported to the shell: finished 0, error 1, a limit 2 (the
   task is not finished but a rerun or a bigger limit may finish it), interrupted 130. */
int exit_status_of(const char *status) {
    if (!status || !strcmp(status, "interrupted")) return EXIT_INTERRUPTED;
    if (!strcmp(status, "done")) return EXIT_DONE;
    if (!strcmp(status, "stopped_max_turns") || !strcmp(status, "context_full")) return EXIT_LIMIT;
    return EXIT_ERROR;
}

/* what is one finished sentence, so every format here is a literal the compiler checks. */
static void add_note(Agent *a, const char *what, const char *body, size_t limit) {
    char *cut = utf8_clip(body, limit), *note = fmt("[harness] %s Error: %s", what, cut);
    agent_append_note(a, note);
    free(note);
    free(cut);
}

/* The server refused the edited transcript: the last accepted one (restored, taken) replaces the edited items, and
   what was added after them stays, in order, before the note. */
static void take_back_edit(Agent *a, cJSON *restored, const ModelError *e) {
    int edited = edited_items(a);
    cJSON *own;
    while ((own = cJSON_DetachItemFromArray(a->items, edited))) cJSON_AddItemToArray(restored, own);
    cJSON_Delete(a->items);
    a->items = restored;
    a->edited_pending = false;
    char *cut = utf8_clip(e->body, 1500);
    char *note = fmt("[harness] the API rejected your edited transcript (HTTP %d); the last accepted "
                     "transcript was restored. Error: %s", e->status, cut);
    agent_append_note(a, note);
    free(note);
    free(cut);
}

/* The server accepted the edited transcript as it was sent, so a later edit it refuses goes back to this one. */
static int accept_edit(Agent *a) {
    char *raw = transcript_text(a), *error = NULL;
    int rc = save_last_good(a, raw, strlen(raw), &error) == 0 ? 0 : io_failed(a, error);
    free(raw);
    a->edited_pending = false;
    return rc;
}

/* A model call that failed for good. Either the conversation is repaired, saved, and the model is called again
   (NULL), or the turn ends with a status and *summary. Transport retries are not decided here: call_model made them. */
static const char *after_failure(Agent *a, const ModelError *e, char **summary) {
    char *last_good = path_join(a->h, LAST_GOOD);
    cJSON *restored = NULL;
    const char *status = NULL;
    int repaired = 0;
    if (e->status == 400 && (has_word(e->body, "effort") || has_word(e->body, "reasoning_effort"))) {
        /* An effort validation error cannot be repaired by rewriting the conversation. */
        status = done(summary, "error", failure_text(a, e));
    } else if (overflow(e)) {
        status = done(summary, "context_full", context_full(a));
    } else if (a->edited_pending && rejects_transcript_edit(e) && is_file(last_good)
               && !(restored = transcript_load(last_good))) {
        /* saying it was restored when it was not would leave the model working from a false premise */
        char *why = failure_text(a, e);
        status = done(summary, "error", fmt("%s The last transcript the server accepted (%s) could not be read, so "
                                            "nothing was restored.", why, last_good));
        free(why);
    } else if (restored) {
        take_back_edit(a, restored, e);
    } else if (e->status == 400 && re_search(UNPAIRED, e->body) && (repaired = repair_tool_pairs(a))) {
        if (repaired < 0) status = unsaved(a, summary, false);
        free(last_good);
        return status;                              /* repair_tool_pairs saved it */
    } else if ((((e->status == 400 || e->status == 422)
                 && (has_word(e->body, "image") || has_word(e->body, "vision") || has_word(e->body, "multimodal")
                     || image_input_error(e->body)))
                || (e->status == 200 && image_input_error(e->body)))
               && chat_strip_images(a->items)) {
        /* A rejected image part poisons every later request: drop the attachments and keep going. */
        if (e->status == 400 || e->status == 422) {
            char *what = fmt("the API rejected an attached image (HTTP %d), so every image attached so far was "
                             "removed from your transcript. Inspect such files with bash before viewing them.",
                             e->status);
            add_note(a, what, e->body, 1000);
            free(what);
        }
    } else if (e->status == 400 && re_search("reasoning|encrypted|thinking|signature|thought", e->body)
               && chat_strip_reasoning(a->items)) {
        add_note(a, "the API rejected earlier reasoning items (HTTP 400), so they were removed from your transcript.",
                 e->body, 1000);
    } else {
        status = done(summary, "error", failure_text(a, e));
    }
    free(last_good);
    if (!status && agent_save_transcript(a, true) != 0) status = unsaved(a, summary, false);
    return status;
}

/* Runs the calls of one reply in order, each result saved before the next starts. 0 when all ran; -1 when the
   person stopped it; -2 when a result could not be saved (*ran: after a command ran). */
static int run_calls(Agent *a, const cJSON *calls, bool *ran) {
    int k = 0;
    const cJSON *call;
    cJSON_ArrayForEach(call, calls) {
        k++;
        if (g_cancel) return -1;
        const cJSON *fn = jobj(call, "function");
        const char *name = jstr(fn, "name") && *jstr(fn, "name") ? jstr(fn, "name") : "(no name)";
        const char *raw = jget_truthy(fn, "arguments") && jstr(fn, "arguments") ? jstr(fn, "arguments") : "{}";
        /* trailing text after the object is an error the model must see, not something quietly dropped */
        cJSON *args = cJSON_ParseWithOpts(raw, NULL, true);
        char *result = NULL;
        long timeout = 0;
        if (!args) {
            char *why = json_error(raw);
            result = fmt("%s: arguments are not valid JSON (%s)", name, why ? why : "invalid JSON");
            free(why);
            args = cJSON_CreateObject();
        } else {
            result = invalid_arguments(a, name, args, &timeout);
        }
        meta_add(a, "tool_calls", 1);
        bool bash = !strcmp(name, "bash"), runs = bash && !result, stopped = false;
        cJSON *d = one("name", name);
        cJSON_AddItemToObject(d, "args", cJSON_Duplicate(args, true));
        /* where the command's output is being written, for a display to show it as it comes */
        char *out = runs ? tool_output_path(a, k) : NULL;
        cJSON_AddItemToObject(d, "output", out ? cJSON_CreateString(out) : cJSON_CreateNull());
        free(out);
        agent_observe(a, "tool_start", d);
        if (!result) result = bash ? tool_bash(a, args, timeout, k, &stopped) : fmt("unknown tool %s", name);
        if (stopped) {
            cJSON_Delete(args);
            free(result);
            return -1;
        }
        cJSON_AddItemToArray(a->items, chat_tool_result(jstr(call, "id"), result));
        d = one("name", name);
        cJSON_AddItemToObject(d, "args", args);
        cJSON_AddStringToObject(d, "result", result);
        agent_observe(a, "tool_result", d);
        free(result);
        agent_load_transcript_if_edited(a, "mid-turn");     /* edited by the command: keep the edit */
        if (agent_save_meta(a) != 0) {                      /* the rest of the batch does not run */
            *ran = runs;
            return -2;
        }
    }
    return 0;
}

/* Call the model and run its tools until the turn ends: check the limit, take up edits, call the model, handle a
   failure or an empty reply, run the calls, save, and finish or go round again. Returns the status with *summary
   malloc'd; NULL when the person stopped the turn. */
static const char *run_turn(Agent *a, char **summary) {
    long long start_turn = meta_int(a, "turn");
    int empty_replies = 0;
    for (;;) {
        double max_turns = jget_truthy(a->cfg, "max_turns") ? jnum(a->cfg, "max_turns", 0) : 1e9;
        if ((double)(meta_int(a, "turn") - start_turn) >= floor(max_turns)) {
            char *shown = json_dump(cfg(a, "max_turns"), 0), *text = fmt("max_turns=%s reached", shown);
            free(shown);
            return done(summary, "stopped_max_turns", text);
        }
        if (g_cancel) return NULL;
        agent_load_transcript_if_edited(a, "before the call");
        flush_notes(a);
        meta_add(a, "turn", 1);
        if (agent_save_meta(a) != 0) return unsaved(a, summary, false);
        Reply answer = {0};
        ModelError exc = {0};
        int rc = call_model(a, &answer, &exc);
        if (rc != 0) {
            const char *status = rc < 0 ? NULL : after_failure(a, &exc, summary);
            model_error_free(&exc);
            if (rc < 0 || status) return status;
            continue;
        }
        if (a->edited_pending && accept_edit(a) != 0) {
            cJSON_Delete(answer.message);
            free(answer.model);
            return unsaved(a, summary, false);
        }
        account(a, &answer);
        cJSON *msg = answer.message;
        bool incomplete = answer.cut;
        free(answer.model);
        if (!cJSON_IsObject(msg)) {
            cJSON_Delete(msg);
            msg = cJSON_CreateObject();
            cJSON_AddStringToObject(msg, "role", "assistant");
            cJSON_AddStringToObject(msg, "content", "");
        }
        cJSON *calls = cJSON_Duplicate(jobj(msg, "tool_calls"), true);
        int ncalls = cJSON_GetArraySize(calls);
        char *reply = chat_text(jobj(msg, "content")), *stripped = str_strip(reply);
        bool empty = !ncalls && !*stripped && !incomplete;
        free(stripped);
        if (empty) {
            /* A completed request can still contain no answer. Retried without adding empty assistant turns or
               extra notes to the context; usage keeps every attempt. */
            cJSON_Delete(msg);
            cJSON_Delete(calls);
            free(reply);
            if (agent_save_meta(a) != 0) return unsaved(a, summary, false);
            if (++empty_replies >= 3)
                return done(summary, "error",
                            xstrdup("the model returned no assistant text or tool calls in 3 consecutive responses; "
                                    "no final answer was received"));
            agent_log(a, "model returned no assistant text or tool calls; retrying in %gs (%d/2)", RETRY_DELAY_S,
                      empty_replies);
            cJSON *d = one("reason", "the model sent an empty reply");
            cJSON_AddNullToObject(d, "status");
            cJSON_AddNumberToObject(d, "wait_s", RETRY_DELAY_S);
            cJSON_AddNumberToObject(d, "attempt", empty_replies);
            cJSON_AddNumberToObject(d, "max_retries", 2);
            cJSON_AddStringToObject(d, "layer", "empty");
            agent_observe(a, "retry", d);
            if (!cancellable_sleep(RETRY_DELAY_S)) return NULL;
            continue;
        }
        empty_replies = 0;
        cJSON_AddItemToArray(a->items, msg);
        if (incomplete) {
            cJSON *reason = cut_details();
            char *details = json_dump(reason, JF_ASCII);
            cJSON_Delete(reason);
            sl_take(&a->notes, fmt("[harness] the model response was cut off: %s", details));
            free(details);
        }
        if (*reply) agent_observe(a, "assistant", one("text", reply));
        bool ran = false;
        /* the calls are on disk before any of them runs */
        int calls_rc = ncalls && agent_save_meta(a) != 0 ? -2 : run_calls(a, calls, &ran);
        cJSON_Delete(calls);
        if (calls_rc != 0) {
            free(reply);
            return calls_rc == -1 ? NULL : unsaved(a, summary, ran);
        }
        agent_load_transcript_if_edited(a, "mid-turn");     /* edited through bash during this turn: keep the edit */
        flush_notes(a);                                     /* so transcript.json is exactly what the next call sends */
        char *line = agent_status_line(a);
        const cJSON *wanted = cfg(a, "status_line");
        if (!wanted || jtruthy(wanted)) agent_append_note(a, line);
        int saved = agent_save_transcript(a, true);
        agent_log(a, "%s | %d tool calls | %d items", line + 10, ncalls, cJSON_GetArraySize(a->items));
        free(line);
        if (saved != 0) {
            free(reply);
            return unsaved(a, summary, false);
        }
        /* A reply cut off by the output limit is not the model's decision to stop: it gets another call. */
        if (!ncalls && !incomplete) return done(summary, "done", reply);
        free(reply);
    }
}

int agent_set_title(Agent *a, const char *title) {
    jset_str(a->meta, "title", title);
    return agent_save_meta(a);
}

/* The one way a message reaches the model, for both front ends: on an open session, text becomes the next message
   (after the context block, when it is the first) and the turn runs until the model replies or something stops it. */
int agent_submit(Agent *a, const char *text, Outcome *out) {
    char *summary = NULL;
    const char *status = NULL;
    if (!g_cancel) {
        bool first = !cJSON_GetArraySize(a->items);
        /* a new session's first item is the task; notes come after it, with the call */
        if (!first) {
            agent_load_transcript_if_edited(a, "between turns");    /* e.g. edited by the person with /edit */
            flush_notes(a);
        }
        const char *where = jstr(a->cfg, "workdir") ? jstr(a->cfg, "workdir") : ".";
        bool trusted = !cJSON_IsFalse(cfg(a, "project_instructions"));
        char *context = first && a->with_context ? context_block(where, trusted) : xstrdup("");
        char *message = fmt("%s%s", context, text);
        cJSON_AddItemToArray(a->items, chat_user(message));
        free(message);
        free(context);
        jset_str(a->meta, "status", "running");
        jset_num(a->meta, "asked", now_s());
        agent_log(a, "turn %lld: model=%s, %d items", meta_int(a, "turn") + 1,
                  jstr(a->cfg, "model") ? jstr(a->cfg, "model") : "", cJSON_GetArraySize(a->items));
        status = agent_save_transcript(a, true) != 0 ? unsaved(a, &summary, false) : run_turn(a, &summary);
    }
    if (!status)
        status = interrupted(a) == 0 ? done(&summary, "interrupted", xstrdup("interrupted by the user"))
                                     : unsaved(a, &summary, false);
    if (finish(a, status, summary) != 0 && strcmp(status, "error")) {
        /* the outcome is what was kept, not what the turn reached */
        free(summary);
        status = unsaved(a, &summary, false);
    }
    out->status = status;
    out->summary = summary;
    out->exit = exit_status_of(status);
    return out->exit;
}
