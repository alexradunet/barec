/* Sessions on disk, and the context the first message carries (environment, AGENTS.md, skills).

   A session is a directory under the vault's sessions/<host>/, or without a vault the state folder's sessions/, see
   docs/sessions.md. A machine writes only into its own folder; another machine's sessions it lists, and carries on in
   copies of its own. A session holds:
     lock              held by the one process that has the session open, for as long as it does
     config.json       its settings
     state.json        where it was left: identity, title, counters, status and the transcript's hash
     transcript.json   the conversation, which the model and the person may edit
     log/              the last transcript the server accepted, and the full output of each command */
#include "barec.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

/* Appended to the system prompt in interactive sessions only; headless runs use prompt.md unchanged. */
const char INTERACTIVE_NOTE[] =
    "\nThis is an interactive session with a person. A reply without a tool call ends your turn and is "
    "shown to them; their next message continues the session.\n";
static const char *const PROJECT_FILES[] = {"AGENTS.md", "CLAUDE.md", NULL};   /* per directory, the first there */

/* The config.json a session started in cwd now would get: the defaults that differ per session, the person's
   settings, the overrides of the command line. */
cJSON *new_config(const char *cwd, bool interactive, const cJSON *overrides) {
    cJSON *settings = load_settings(), *c = default_config();
    jset_str(c, "workdir", cwd);
    jset(c, "model", cJSON_CreateNull());           /* unless the person set one, asked of the server below */
    for (const Setting *s = SETTINGS; s->key; s++)
        if (s->user && jobj(settings, s->key)) jset(c, s->key, cJSON_Duplicate(jobj(settings, s->key), true));
    if (interactive) {
        jset(c, "max_turns", cJSON_CreateNull());       /* no turn cap: the person can interrupt any time */
    }
    const cJSON *field;
    cJSON_ArrayForEach(field, overrides) jset(c, field->string, cJSON_Duplicate(field, true));
    if (!jget_truthy(c, "model")) {
        /* Ask the server which model to use once, when the session starts. */
        const char *base = jstr(c, "api_base");
        char *key = config_api_key(c, NULL), *model = base ? probe_first_model(base, key) : NULL;
        jset_str(c, "model", model ? model : "default");
        free(key);
        free(model);
    }
    /* A window smaller than the default limit (in characters, ~4 per token) would fill with one command's output.
       Decided here, into the session's config, so a resumed session behaves as it started; a set value wins. */
    double window = jnum(c, "context_window", 0);
    if (!jobj(settings, "tool_output_max_chars") && !jobj(overrides, "tool_output_max_chars") && window > 0
        && window < jnum(c, "tool_output_max_chars", 0))
        jset_num(c, "tool_output_max_chars", window);
    cJSON_Delete(settings);
    return c;
}

/* ---- the folder: lock, state, transcript ----------------------------------------------------------------------- */
/* The lock is a file of its own that is never replaced: a lock on a file that a rename swaps out would lock nothing. */
int session_lock(const char *dir, int *fd, char **error) {
    char *path = path_join(dir, LOCK_FILE);
    int f = open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0666), rc = 0;
    if (f < 0) {
        *error = fmt("cannot open %s: %s", path, strerror(errno));
        rc = EXIT_ERROR;
    } else if (flock(f, LOCK_EX | LOCK_NB) != 0) {
        int e = errno;
        close(f);
        if (e == EWOULDBLOCK) *error = fmt("session %s is open in another barec; close it there first", path_base(dir));
        else *error = fmt("cannot lock %s: %s", path, strerror(e));
        rc = e == EWOULDBLOCK ? EXIT_BUSY : EXIT_ERROR;
    } else {
        *fd = f;
    }
    free(path);
    return rc;
}

void session_unlock(int *fd) {
    if (*fd < 0) return;
    flock(*fd, LOCK_UN);
    close(*fd);
    *fd = -1;
}

/* Whether dir can be opened, and if not, why: an earlier barec kept its state in a journal this one does not read. */
char *session_unsupported(const char *dir) {
    char *state = path_join(dir, STATE_FILE), *journal = path_join(dir, "journal.jsonl"), *why = NULL;
    if (!is_file(state))
        why = is_file(journal) ? fmt("session %s was written by an earlier barec (it has journal.jsonl and no %s); "
                                     "this version cannot open it, and leaves its folder as it is", path_base(dir),
                                     STATE_FILE)
                               : fmt("%s is not a barec session (it has no %s)", dir, STATE_FILE);
    free(state);
    free(journal);
    return why;
}

cJSON *state_load(const char *dir, char **error) {
    char *path = path_join(dir, STATE_FILE);
    size_t len = 0;
    char *raw = read_file(path, &len);
    cJSON *data = NULL;
    if (!raw) {
        *error = fmt("cannot read %s: %s", path, strerror(errno));
    } else if (strlen(raw) != len || !(data = cJSON_ParseWithOpts(raw, NULL, true)) || !cJSON_IsObject(data)) {
        cJSON_Delete(data);
        data = NULL;
        *error = fmt("%s is damaged: it is not a JSON object", path);
    }
    free(raw);
    free(path);
    return data;
}

int state_save(const char *dir, const cJSON *state, char **error) {
    char *path = path_join(dir, STATE_FILE);
    int rc = json_save(path, state, JF_INDENT);
    if (rc != 0) *error = fmt("cannot write %s: %s", path, strerror(errno));
    free(path);
    return rc;
}

/* What a new session holds before its first turn: where and how it was started. */
cJSON *session_identity(const char *cwd, bool interactive, bool project) {
    char created[40], sid[33];
    time_t now = time(NULL);
    struct tm tm = {0};
    localtime_r(&now, &tm);
    strftime(created, sizeof created, "%Y-%m-%dT%H:%M:%S%z", &tm);
    random_hex(sid, 32);
    cJSON *info = cJSON_CreateObject();
    cJSON_AddStringToObject(info, "session_id", sid);
    cJSON_AddStringToObject(info, "cwd", cwd);
    cJSON_AddStringToObject(info, "created", created);
    cJSON_AddBoolToObject(info, "interactive", interactive);
    cJSON_AddBoolToObject(info, "project", project);
    return info;
}

/* The one reader of a transcript, for opening, edits, forks and fold: {"items": [...]} or a bare list of message
   objects, and nothing after it. NULL with *why (the words the model and the person are shown) otherwise. */
cJSON *transcript_parse(const char *raw, size_t len, char **why) {
    *why = NULL;
    if (strlen(raw) != len) {
        *why = xstrdup("it contains a NUL byte");
        return NULL;
    }
    cJSON *data = cJSON_ParseWithOpts(raw, NULL, true);
    if (!data) {
        *why = json_error(raw);
        if (!*why) *why = xstrdup("invalid JSON");
        return NULL;
    }
    if (cJSON_IsObject(data) && !jobj(data, "items")) {
        cJSON_Delete(data);
        *why = xstrdup("it has no \"items\" list");
        return NULL;
    }
    cJSON *items = transcript_items(data);
    bool ok = items != NULL;
    const cJSON *it;
    cJSON_ArrayForEach(it, items) ok = ok && cJSON_IsObject(it) && jstr(it, "role");
    if (!ok) {
        cJSON_Delete(items);
        *why = xstrdup("expected {\"items\": [ {...}, ... ]}");
        return NULL;
    }
    return items;
}

/* The item list of a parsed transcript; takes ownership of data. */
cJSON *transcript_items(cJSON *data) {
    if (cJSON_IsArray(data)) return data;
    cJSON *items = cJSON_IsObject(data) ? cJSON_DetachItemFromObjectCaseSensitive(data, "items") : NULL;
    cJSON_Delete(data);
    if (cJSON_IsArray(items)) return items;
    cJSON_Delete(items);
    return NULL;
}

cJSON *transcript_load(const char *path) {
    size_t len = 0;
    char *raw = read_file(path, &len), *why = NULL;
    cJSON *items = raw ? transcript_parse(raw, len, &why) : NULL;
    free(why);
    free(raw);
    return items;
}

/* ---- making one ------------------------------------------------------------------------------------------------- */
/* A session is built in a folder that lists and lookups skip, and renamed to its name only once every file it needs
   is written: a failure leaves no half-made session behind. */
static char *new_folder(char **sid, char **error) {
    char stamp[32], hex[7];
    time_t now = time(NULL);
    struct tm tm = {0};
    localtime_r(&now, &tm);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
    random_hex(hex, 6);
    char *root = sessions_dir(), *tmp = NULL;
    *sid = fmt("%s-%s", stamp, hex);
    if (mkdir_p(root, 0777) != 0) {
        *error = fmt("cannot write %s: %s", root, strerror(errno));
    } else {
        tmp = fmt("%s/.new-%s", root, *sid);
        if (mkdir(tmp, 0777) != 0) {
            *error = fmt("cannot write %s: %s", tmp, strerror(errno));
            free(tmp);
            tmp = NULL;
        }
    }
    free(root);
    return tmp;
}

static int write_bytes(const char *dir, const char *name, const char *data, size_t n, char **error) {
    char *path = path_join(dir, name), *parent = path_dir(path);
    int rc = mkdir_p(parent, 0777) == 0 ? write_file_atomic(path, data, n) : -1;
    if (rc != 0) *error = fmt("cannot write %s: %s", path, strerror(errno));
    free(parent);
    free(path);
    return rc;
}

/* Renames tmp to its session name; the session's path, or NULL with *error after removing tmp. Takes tmp. */
static char *publish(char *tmp, const char *sid, char **error) {
    char *root = sessions_dir(), *d = path_join(root, sid), *lock = path_join(tmp, LOCK_FILE);
    int fd = open(lock, O_CREAT | O_WRONLY | O_CLOEXEC, 0666);
    if (fd < 0 || close(fd) != 0) *error = fmt("cannot write %s: %s", lock, strerror(errno));
    else if (rename(tmp, d) != 0) *error = fmt("cannot write %s: %s", d, strerror(errno));
    if (*error) {
        rm_rf(tmp);
        free(d);
        d = NULL;
    }
    free(lock);
    free(root);
    free(tmp);
    return d;
}

char *session_create(const char *cwd, bool interactive, const cJSON *overrides, bool project, char **error) {
    char *sid = NULL, *tmp = new_folder(&sid, error);
    if (!tmp) {
        free(sid);
        return NULL;
    }
    cJSON *config = new_config(cwd, interactive, overrides);
    /* Decided once, when the session starts: a folder the person has not said they trust keeps its AGENTS.md and
       project skills out of the context, wherever the session was started from. */
    if (!project) jset_bool(config, "project_instructions", false);
    else if (!jobj(config, "project_instructions")) cJSON_AddBoolToObject(config, "project_instructions",
                                                                           trust_level(cwd) == 1);
    char *text = json_dump(config, JF_INDENT), *raw = fmt("%s\n", text);
    cJSON *state = session_identity(cwd, interactive, project);
    char *d = NULL;
    if (!jget_truthy(config, "api_base")) *error = xstrdup(NO_SERVER);
    if (!*error && write_bytes(tmp, "config.json", raw, strlen(raw), error) == 0 && state_save(tmp, state, error) == 0)
        d = publish(tmp, sid, error);
    else {
        rm_rf(tmp);
        free(tmp);
    }
    cJSON_Delete(state);
    cJSON_Delete(config);
    free(text);
    free(raw);
    free(sid);
    return d;
}

/* Copies dir's file name into tmp, when dir has it. */
static int copy_in(const char *dir, const char *tmp, const char *name, char **error) {
    char *from = path_join(dir, name);
    size_t len = 0;
    char *raw = is_file(from) ? read_file(from, &len) : NULL;
    int rc = 0;
    if (is_file(from) && !raw) {
        *error = fmt("cannot read %s: %s", from, strerror(errno));
        rc = -1;
    } else if (raw) {
        rc = write_bytes(tmp, name, raw, len, error);
    }
    free(raw);
    free(from);
    return rc;
}

/* Whether dir is another machine's session, in its folder of the vault's sessions/: one this machine only reads. */
bool session_foreign(const char *dir) {
    char *parent = path_dir(dir), *own = sessions_dir();
    bool foreign = strcmp(parent, own) != 0 && is_dir(dir);
    free(parent);
    free(own);
    return foreign;
}

/* The state a copy of dir starts from: dir's, with an identity of its own. A branch is a conversation of its own,
   "(branch)" in its title; otherwise the copy carries on another machine's session and says which. */
static void copy_state(cJSON *state, const char *dir, bool branch) {
    cJSON *own = session_identity(jstr(state, "cwd") ? jstr(state, "cwd") : "", false, false);
    if (branch) cJSON_DeleteItemFromObjectCaseSensitive(state, "continues");
    else jset_str(state, "continues", path_base(dir));          /* its folder's name, as lists and --resume know it */
    jset(state, "session_id", cJSON_Duplicate(jobj(own, "session_id"), true));
    jset(state, "created", cJSON_Duplicate(jobj(own, "created"), true));
    cJSON_Delete(own);
    jset_str(state, "status", "idle");
    jset(state, "finish_summary", cJSON_CreateNull());
    if (!branch) return;
    const char *title = jget_truthy(state, "title") ? jstr(state, "title") : NULL;
    char *first = title ? NULL : first_user_text(dir);
    const char *base = title ? title : *first ? first : "Untitled";
    char *named = ends_with(base, "(branch)") ? xstrdup(base) : fmt("%s (branch)", base);
    jset_str(state, "title", named);
    free(named);
    free(first);
}

/* A new session in this machine's folder holding dir's conversation, settings, counters and recovery copy. The full
   outputs of earlier commands are not copied: the transcript keeps pointing at dir's. held is dir's lock when the
   caller has it open, else -1 and it is taken here; another machine's session is not locked, as a lock there would
   keep out no one but this machine, and it is only read. NULL with *error and *code. */
static char *copy_session(const char *dir, int held, bool branch, char **error, int *code) {
    *code = EXIT_ERROR;
    char *why = session_unsupported(dir);
    if (why) {
        *error = why;
        return NULL;
    }
    int fd = held;
    if (held < 0 && !session_foreign(dir) && (*code = session_lock(dir, &fd, error)) != 0) return NULL;
    *code = EXIT_ERROR;
    cJSON *state = state_load(dir, error);
    char *sid = NULL, *tmp = NULL, *d = NULL;
    char *path = path_join(dir, "transcript.json"), *raw = NULL;
    size_t len = 0;
    if (state && is_file(path)) {
        raw = read_file(path, &len);
        cJSON *items = raw ? transcript_parse(raw, len, &why) : NULL;
        if (!raw) *error = fmt("cannot read %s: %s", path, strerror(errno));
        else if (!items) *error = fmt("%s cannot be read (%s)", path, why);
        cJSON_Delete(items);
        free(why);
    }
    if (state && !*error && (tmp = new_folder(&sid, error))) {
        copy_state(state, dir, branch);
        if (copy_in(dir, tmp, "config.json", error) == 0 && (!raw || write_bytes(tmp, "transcript.json", raw, len,
                                                                                    error) == 0)
            && copy_in(dir, tmp, LAST_GOOD, error) == 0 && state_save(tmp, state, error) == 0)
            d = publish(tmp, sid, error);
        else {
            rm_rf(tmp);
            free(tmp);
        }
    }
    if (held < 0) session_unlock(&fd);
    cJSON_Delete(state);
    free(raw);
    free(path);
    free(sid);
    return d;
}

char *session_fork(const char *dir, int held, char **error, int *code) {
    return copy_session(dir, held, true, error, code);
}

/* ---- finding and listing --------------------------------------------------------------------------------------- */
/* A first line too long to be a title, ended at a word with an ellipsis: cut mid-word, it reads as a fault. */
static char *clip_title(const char *line) {
    const size_t limit = 80;
    if (utf8_len(line) <= limit) return xstrdup(line);
    char *cut = utf8_clip(line, limit - 1), *space = strrchr(cut, ' ');
    /* text without spaces (Chinese, a path) is cut where it is */
    if (space && utf8_len(cut) - utf8_len(space) > limit / 2) *space = 0;
    for (size_t n = strlen(cut); n && strchr(" ,;:-", cut[n - 1]); n--) cut[n - 1] = 0;
    char *out = fmt("%s\xe2\x80\xa6", cut);
    free(cut);
    return out;
}

/* The person's first words in the session, without the context block that precedes them. */
char *first_user_text(const char *dir) {
    char *path = path_join(dir, "transcript.json");
    cJSON *items = transcript_load(path);
    free(path);
    const cJSON *it;
    char *out = NULL;
    cJSON_ArrayForEach(it, items) {
        const char *role = jstr(it, "role");
        if (!role || strcmp(role, "user")) continue;
        char *text = chat_text(jobj(it, "content"));
        const char *from = text, *at;
        while ((at = strstr(from, "</context>"))) from = at + strlen("</context>");
        char *body = str_strip(from);
        body[strcspn(body, "\r\n")] = 0;
        out = clip_title(body);
        free(body);
        free(text);
        break;
    }
    cJSON_Delete(items);
    return out ? out : xstrdup("");
}

/* What a session's state says, read without its lock: a list must not wait for, or disturb, a session that is open.
   The title falls back to the transcript's first message, which means parsing the whole transcript: done only when
   the title will be shown. */
static bool read_info(const char *dir, SessionInfo *out, bool titled) {
    memset(out, 0, sizeof *out);
    char *error = NULL, *path = path_join(dir, STATE_FILE);
    cJSON *meta = is_file(path) ? state_load(dir, &error) : NULL;
    free(error);
    if (!meta) {
        free(path);
        return false;
    }
    out->id = xstrdup(path_base(dir));
    out->path = xstrdup(dir);
    out->host = xstrdup("");
    out->cwd = xstrdup(jstr(meta, "cwd") ? jstr(meta, "cwd") : "");
    out->created = xstrdup(jstr(meta, "created") ? jstr(meta, "created") : "");
    out->interactive = jget_truthy(meta, "interactive");
    /* whether the folder it ran in was a project the person chose to work in */
    out->has_project = !jobj(meta, "project") || jtruthy(jobj(meta, "project"));
    out->turns = (long long)jnum(meta, "turn", 0);
    out->model_calls = (long long)jnum(meta, "model_calls", 0);
    out->input_tokens = (long long)jnum(meta, "input_tokens", 0);
    out->updated = file_mtime(path);
    /* when the person last sent a message: what lists are ordered by, so a session does not move while it works */
    out->asked = jnum(meta, "asked", 0);
    if (out->asked == 0) out->asked = out->updated;
    const char *title = jget_truthy(meta, "title") ? jstr(meta, "title") : NULL;
    out->title = title ? xstrdup(title) : titled ? first_user_text(dir) : xstrdup("");
    out->meta = meta;
    free(path);
    return true;
}

bool session_info(const char *dir, SessionInfo *out) {
    return read_info(dir, out, true);
}

void session_info_free(SessionInfo *s) {
    free(s->id);
    free(s->path);
    free(s->host);
    free(s->cwd);
    free(s->title);
    free(s->created);
    cJSON_Delete(s->meta);
    memset(s, 0, sizeof *s);
}

static int newest_first(const void *a, const void *b) {
    double x = ((const SessionInfo *)a)->asked, y = ((const SessionInfo *)b)->asked;
    return x < y ? 1 : x > y ? -1 : 0;
}

/* The folders that hold sessions: this machine's first, then, in a vault, every other machine's. */
static void session_folders(strlist *out) {
    char *own = sessions_dir(), *root = sessions_root();
    sl_add(out, own);
    strlist hosts = {0};
    if (root) list_dir(root, &hosts);
    for (size_t i = 0; i < hosts.n; i++) {
        char *d = path_join(root, hosts.v[i]);
        if (hosts.v[i][0] != '.' && strcmp(d, own) != 0 && is_dir(d)) sl_take(out, d);
        else free(d);
    }
    sl_free(&hosts);
    free(own);
    free(root);
}

typedef struct {
    const char *cwd;                /* NULL: any folder's */
    bool interactive_only, titled;
    SessionInfo *v;
    size_t n;
} Found;

/* Adds the sessions of one machine's folder (host "" for this machine's) that f asks for. */
static void list_folder(const char *root, const char *host, Found *f) {
    strlist names = {0};
    list_dir(root, &names);
    f->v = xreallocarray(f->v, f->n + names.n + 1, sizeof *f->v);
    for (size_t i = 0; i < names.n; i++) {
        if (names.v[i][0] == '.') continue;         /* one being made */
        char *d = path_join(root, names.v[i]);
        SessionInfo s;
        if (is_dir(d) && read_info(d, &s, false)) {
            bool keep = s.turns > 0 && (!f->cwd || !strcmp(s.cwd, f->cwd)) && (s.interactive || !f->interactive_only);
            if (keep && f->titled && !*s.title) {
                free(s.title);
                s.title = first_user_text(d);
            }
            free(s.host);
            s.host = xstrdup(host);
            if (keep) f->v[f->n++] = s;
            else session_info_free(&s);
        }
        free(d);
    }
    sl_free(&names);
}

/* Whether copy carries on orig, another machine's session, and orig has had no message since it was copied: then
   the copy is where the conversation is, and orig need not be listed or copied again. */
static bool carries_on(const SessionInfo *copy, const SessionInfo *orig) {
    const char *from = jstr(copy->meta, "continues");
    return from && !strcmp(from, orig->id) && copy->asked >= orig->asked;
}

/* Leaves out the sessions of other machines that a session listed carries on. */
static void drop_carried_on(Found *f) {
    size_t kept = 0;
    for (size_t i = 0; i < f->n; i++) {
        bool carried = false;
        for (size_t j = 0; j < f->n && !carried && *f->v[i].host; j++) carried = carries_on(&f->v[j], &f->v[i]);
        if (carried) session_info_free(&f->v[i]);
        else f->v[kept++] = f->v[i];
    }
    f->n = kept;
}

static SessionInfo *list_sessions(const char *cwd, bool interactive_only, size_t *n, bool titled) {
    Found f = {.cwd = cwd, .interactive_only = interactive_only, .titled = titled};
    strlist folders = {0};
    session_folders(&folders);
    for (size_t i = 0; i < folders.n; i++) list_folder(folders.v[i], i ? path_base(folders.v[i]) : "", &f);
    drop_carried_on(&f);
    qsort(f.v, f.n, sizeof *f.v, newest_first);
    sl_free(&folders);
    *n = f.n;
    return f.v ? f.v : xreallocarray(NULL, 1, sizeof *f.v);
}

SessionInfo *session_list(const char *cwd, bool interactive_only, size_t *n) {
    return list_sessions(cwd, interactive_only, n, true);
}

void session_list_free(SessionInfo *list, size_t n) {
    for (size_t i = 0; i < n; i++) session_info_free(&list[i]);
    free(list);
}

char *session_latest(const char *cwd, bool interactive_only) {
    size_t n = 0;
    SessionInfo *found = list_sessions(cwd, interactive_only, &n, false);
    char *dir = n ? xstrdup(found[0].path) : NULL;
    session_list_free(found, n);
    return dir;
}

int session_pick(const char *cwd, bool interactive_only, bool cont, const char *resume, const char *see, char **dir) {
    *dir = NULL;
    if (resume && *resume) {
        *dir = session_find(resume);
        if (!*dir) {
            fprintf(stderr, "No single session matches '%s'%s.\n", resume, see);
            return 1;
        }
        return 0;
    }
    if (cont || resume) {
        *dir = session_latest(cwd, interactive_only);
        if (!*dir) fputs("No earlier session in this directory; starting a new one.\n", stderr);
    }
    return 0;
}

char *session_find(const char *prefix) {
    strlist folders = {0}, names = {0};
    session_folders(&folders);
    char *found = NULL;
    int matches = 0;
    for (size_t f = 0; f < folders.n; f++) {
        list_dir(folders.v[f], &names);
        for (size_t i = 0; i < names.n; i++) {
            if (names.v[i][0] == '.' || !starts_with(names.v[i], prefix)) continue;
            char *d = path_join(folders.v[f], names.v[i]);
            if (is_dir(d)) {
                matches++;
                free(found);
                found = d;
            } else {
                free(d);
            }
        }
        sl_free(&names);
    }
    sl_free(&folders);
    if (matches != 1) {
        free(found);
        return NULL;
    }
    return found;
}

/* The session of this machine that carries on dir, another machine's, or NULL. */
static char *carried_on_here(const char *dir) {
    SessionInfo orig;
    if (!read_info(dir, &orig, false)) return NULL;
    char *own = sessions_dir(), *out = NULL;
    Found f = {0};
    list_folder(own, "", &f);
    const SessionInfo *best = NULL;
    for (size_t i = 0; i < f.n; i++)
        if (carries_on(&f.v[i], &orig) && (!best || f.v[i].asked > best->asked)) best = &f.v[i];
    if (best) out = xstrdup(best->path);
    session_list_free(f.v, f.n);
    session_info_free(&orig);
    free(own);
    return out;
}

char *session_adopt(const char *dir, char **error, int *code) {
    if (!session_foreign(dir)) return xstrdup(dir);
    char *here = carried_on_here(dir);
    return here ? here : copy_session(dir, -1, false, error, code);
}

/* ---- context for the first message ----------------------------------------------------------------------------- */
static bool under(const char *root, const char *dir) {
    size_t n = strlen(root);
    return !strcmp(root, dir) || (!strncmp(root, dir, n) && (dir[n] == '/' || (n && root[n - 1] == '/')));
}

/* AGENTS.md (or CLAUDE.md) from the repository root down to cwd, outermost first. */
static void project_files(const char *cwd, strlist *out) {
    char *here, *root = project_root(cwd, &here);
    strlist dirs = {0};
    sl_add(&dirs, here);
    char *p = path_dir(here);
    while (under(root, p) && strcmp(p, dirs.v[dirs.n - 1])) {
        sl_add(&dirs, p);
        char *up = path_dir(p);
        free(p);
        p = up;
    }
    free(p);
    for (size_t i = dirs.n; i-- > 0;) {
        for (int k = 0; PROJECT_FILES[k]; k++) {
            char *f = path_join(dirs.v[i], PROJECT_FILES[k]);
            if (is_file(f)) {
                sl_take(out, f);
                break;
            }
            free(f);
        }
    }
    sl_free(&dirs);
    free(root);
    free(here);
}

static char *environment(const char *cwd) {
    struct utsname u;
    uname(&u);
    const char *shell = getenv("SHELL");
    char date[16];
    time_t now = time(NULL);
    struct tm tm = {0};
    localtime_r(&now, &tm);
    strftime(date, sizeof date, "%Y-%m-%d", &tm);
    sb b;
    sb_init(&b);
    if (!strcmp(u.sysname, "Darwin")) {
        char *argv[] = {"sw_vers", "-productVersion", NULL};
        sb out;
        sb_init(&out);
        run_capture(argv, NULL, &out, NULL);
        char *version = str_strip(out.s ? out.s : "");
        sb_addf(&b, "cwd: %s\nos: macOS %s (%s)\n", cwd, version, u.machine);
        free(version);
        sb_free(&out);
    } else {
        sb_addf(&b, "cwd: %s\nos: %s %s (%s)\n", cwd, u.sysname, u.release, u.machine);
    }
    sb_addf(&b, "shell: %s (commands run in bash -lc)\ndate: %s", path_base(shell && *shell ? shell : "sh"), date);
    char *root = git_root(cwd);
    if (root) sb_addf(&b, "\ngit repository: %s", root);
    free(root);
    return sb_take(&b);
}

static char *read_text(const char *path, size_t max_bytes) {
    size_t len = 0;
    char *raw = read_file(path, &len);
    if (!raw) return NULL;
    char *clean = utf8_clean(raw, max_bytes && len > max_bytes ? max_bytes : len);
    free(raw);
    return clean;
}

static char *collapse_spaces(const char *s) {
    sb b;
    sb_init(&b);
    for (const char *p = s; *p; p++) {
        if (isspace((unsigned char)*p)) {
            if (b.len && b.s[b.len - 1] != ' ') sb_addc(&b, ' ');
        } else {
            sb_addc(&b, *p);
        }
    }
    if (b.len && b.s[b.len - 1] == ' ') b.s[--b.len] = 0;
    return sb_take(&b);
}

static void strip_quotes(char *s) {
    size_t n = strlen(s), a = 0;
    while (a < n && (s[a] == '"' || s[a] == '\'')) a++;
    while (n > a && (s[n - 1] == '"' || s[n - 1] == '\'')) n--;
    memmove(s, s + a, n - a);
    s[n - a] = 0;
}

/* The `key: value` lines between the two `---` lines that open a SKILL.md; a value may be quoted, or run over
   indented lines after `>` or `|`. Nothing else of YAML is read. Returns an object of strings. */
static cJSON *front_matter(const char *text) {
    cJSON *out = cJSON_CreateObject();
    const char *p = text + (starts_with(text, "\xEF\xBB\xBF") ? 3 : 0);   /* a byte order mark some editors write */
    char *key = NULL;
    for (int n = 0; *p; n++) {
        size_t len = strcspn(p, "\n");
        char *line = xstrndup(p, len), *bare = str_strip(line);
        p += len + (p[len] == '\n');
        bool stop = false;
        if (n == 0) {
            stop = strcmp(bare, "---") != 0;
        } else if (!strcmp(bare, "---")) {
            stop = true;
        } else if (key && (line[0] == ' ' || line[0] == '\t')) {
            char *joined = fmt("%s %s", jstr(out, key) ? jstr(out, key) : "", bare), *whole = str_strip(joined);
            jset_str(out, key, whole);
            free(joined);
            free(whole);
        } else {
            char *colon = strchr(line, ':');
            if (colon) {
                *colon = 0;
                char *name = str_strip(line), *value = str_strip(colon + 1);
                if (*name && *name != '#') {
                    free(key);
                    key = xstrdup(name);
                    bool block = !strcmp(value, ">") || !strcmp(value, "|") || !strcmp(value, ">-")
                                 || !strcmp(value, "|-");
                    if (block) value[0] = 0;
                    else strip_quotes(value);
                    jset_str(out, key, value);
                }
                free(name);
                free(value);
            }
        }
        free(line);
        free(bare);
        if (stop) break;
    }
    free(key);
    return out;
}

/* Where skills are looked for: the person's own, then (in a folder they trust) the repository's and cwd's. */
void skill_dirs(const char *cwd, bool project, strlist *out) {
    char *vault = vault_dir();
    sl_take(out, path_join(vault, "skills"));
    free(vault);
    if (!project) return;
    char *here, *root = project_root(cwd, &here);
    const char *bases[2] = {root, here};
    for (int i = 0; i < 2; i++) {
        if (i && !strcmp(bases[0], bases[1])) break;
        sl_take(out, path_join(bases[i], ".agents/skills"));
        sl_take(out, path_join(bases[i], ".barec/skills"));
    }
    free(root);
    free(here);
}

/* One SKILL.md, read into the list under its name; a later one of the same name replaces an earlier one. Takes path. */
static void skill_add(Skill **found, size_t *n, char *path, const char *dirname, const char *raw, bool builtin) {
    char *head = utf8_clip(raw, 8000);
    cJSON *meta = front_matter(head);
    const char *name = jget_truthy(meta, "name") ? jstr(meta, "name") : dirname;
    char *spaced = collapse_spaces(jstr(meta, "description") ? jstr(meta, "description") : "");
    char *off = str_lower(jstr(meta, "disable-model-invocation") ? jstr(meta, "disable-model-invocation") : "");
    Skill s = {xstrdup(name), utf8_clip(spaced, 500), path,
               strcmp(off, "true") && strcmp(off, "yes") && strcmp(off, "1"), builtin};
    size_t at = 0;
    while (at < *n && strcmp((*found)[at].name, s.name)) at++;
    if (at < *n) {
        free((*found)[at].name);
        free((*found)[at].description);
        free((*found)[at].path);
    } else {
        *found = xreallocarray(*found, *n + 1, sizeof **found);
        (*n)++;
    }
    (*found)[at] = s;
    free(off);
    free(spaced);
    cJSON_Delete(meta);
    free(head);
}

/* The skills compiled into the binary. The model reads a skill by its path, so each is kept as a file under the
   state folder, rewritten only when this binary's copy differs from what is there. */
static const struct {
    const char *name, *text;
} BUILTIN_SKILLS[] = {{"context", SKILL_CONTEXT_MD}, {"memory", SKILL_MEMORY_MD}};

/* The person is told once per process: skills are looked for several times while a session starts. */
static void builtin_skill_unwritten(const char *path, int cause) {
    static bool told;
    if (!told)
        fprintf(stderr, "barec: cannot write %s: %s; a built-in skill that cannot be written is left out\n", path,
                strerror(cause));
    told = true;
}

/* The path of the skill's file, or NULL when it could not be written: the model is never sent to a file that is not
   there, or that holds another version's text. */
static char *builtin_skill_file(const char *name, const char *text) {
    char *home = state_dir(), *dir = fmt("%s/builtin-skills/%s", home, name), *path = path_join(dir, "SKILL.md");
    char *old = is_file(path) ? read_text(path, 0) : NULL;
    if ((!old || strcmp(old, text))
        && (mkdir_p(dir, 0700) != 0 || write_file_atomic(path, text, strlen(text)) != 0)) {
        builtin_skill_unwritten(path, errno);
        free(path);
        path = NULL;
    }
    free(old);
    free(dir);
    free(home);
    return path;
}

/* Skills as the Agent Skills format has them: a directory with a SKILL.md that opens with a name and a description.
   One entry per name: the person's replaces a built-in one, and the project's replaces the person's. */
Skill *skills_find(const char *cwd, bool project, size_t *n) {
    Skill *found = NULL;
    *n = 0;
    for (size_t i = 0; i < sizeof BUILTIN_SKILLS / sizeof *BUILTIN_SKILLS; i++) {
        char *path = builtin_skill_file(BUILTIN_SKILLS[i].name, BUILTIN_SKILLS[i].text);
        if (path) skill_add(&found, n, path, BUILTIN_SKILLS[i].name, BUILTIN_SKILLS[i].text, true);
    }
    strlist dirs = {0};
    skill_dirs(cwd, project, &dirs);
    for (size_t i = 0; i < dirs.n; i++) {
        strlist names = {0};
        if (is_dir(dirs.v[i])) list_dir(dirs.v[i], &names);
        for (size_t k = 0; k < names.n; k++) {
            char *f = fmt("%s/%s/SKILL.md", dirs.v[i], names.v[k]), *raw = is_file(f) ? read_text(f, 0) : NULL;
            if (!raw) {
                free(f);
                continue;
            }
            skill_add(&found, n, f, names.v[k], raw, false);
            free(raw);
        }
        sl_free(&names);
    }
    sl_free(&dirs);
    return found;
}

void skills_free(Skill *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        free(s[i].name);
        free(s[i].description);
        free(s[i].path);
    }
    free(s);
}

/* Whether an untrusted folder has instructions or skills of its own that are being left out. */
bool project_files_present(const char *cwd) {
    strlist files = {0};
    project_files(cwd, &files);
    bool any = files.n > 0;
    sl_free(&files);
    if (any) return true;
    size_t with = 0, without = 0;
    Skill *a = skills_find(cwd, true, &with), *b = skills_find(cwd, false, &without);
    any = with != without;
    for (size_t i = 0; !any && i < with; i++) any = strcmp(a[i].path, b[i].path) != 0;
    skills_free(a, with);
    skills_free(b, without);
    return any;
}

/* These come from the person, so trust does not gate them. */
static void context_file(const char *path, const char *tag, strlist *files, strlist *tags) {
    if (is_file(path)) {
        sl_add(files, path);
        sl_add(tags, tag);
    }
}

static void dir_file(const char *dir, const char *rel, const char *tag, strlist *files, strlist *tags) {
    char *path = path_join(dir, rel);
    context_file(path, tag, files, tags);
    free(path);
}

/* Environment and instructions, sent once at the start of a session as part of the first message: the person's
   persona and AGENTS.md, the project's AGENTS.md, the index of the model's memory, and where the skills are. Nothing
   is added for what is not there. */
char *context_block(const char *cwd, bool project) {
    const size_t max_chars = 40000;
    sb b;
    sb_init(&b);
    char *env = environment(cwd);
    sb_addf(&b, "<context>\n<environment>\n%s\n</environment>", env);
    free(env);
    strlist files = {0}, tags = {0};
    char *vault = vault_dir();
    dir_file(vault, "SOUL.md", "persona", &files, &tags);
    dir_file(vault, "AGENTS.md", "user_instructions", &files, &tags);
    if (project) {
        size_t before = files.n;
        project_files(cwd, &files);
        for (size_t i = before; i < files.n; i++) sl_add(&tags, "project_instructions");
    }
    dir_file(vault, "memory/MEMORY.md", "memory", &files, &tags);
    free(vault);
    for (size_t i = 0; i < files.n; i++) {
        char *text = read_text(files.v[i], 0);
        if (!text) continue;
        if (utf8_len(text) > max_chars) {
            char *cut = utf8_clip(text, max_chars);
            free(text);
            text = fmt("%s\n\xe2\x80\xa6[truncated; full file: %s]", cut, files.v[i]);
            free(cut);
        }
        char *body = str_strip(text);
        sb_addf(&b, "\n<%s path=\"%s\">\n%s\n</%s>", tags.v[i], files.v[i], body, tags.v[i]);
        free(body);
        free(text);
    }
    sl_free(&files);
    sl_free(&tags);
    size_t n = 0;
    Skill *found = skills_find(cwd, project, &n);
    bool listed = false;
    for (size_t i = 0; i < n; i++) {
        if (!found[i].model_invocation) continue;
        if (!listed)
            sb_adds(&b, "\n<skills>\nInstructions the person keeps for particular kinds of task, one file each. Read a "
                        "file when your task matches its description.");
        listed = true;
        sb_addf(&b, "\n- %s: %s (%s)", found[i].name, found[i].description, found[i].path);
    }
    if (listed) sb_adds(&b, "\n</skills>");
    skills_free(found, n);
    sb_adds(&b, "\n</context>\n\n");
    return sb_take(&b);
}
