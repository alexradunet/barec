/* barec's folders, the person's settings, and what is asked of the model server about itself. */
#include "barec.h"

#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

/* $BAREC_HOME keeps everything in one folder (tests, a portable install). Otherwise the XDG variable, if it is an
   absolute path as the specification requires, else the default under the account's home. */
static char *barec_dir(const char *xdg_var, const char *fallback) {
    const char *named = getenv("BAREC_HOME"), *xdg = getenv(xdg_var);
    if (named && *named) return xstrdup(named);
    if (xdg && *xdg == '/') return path_join(xdg, "barec");
    const char *home = getenv("HOME");
    struct passwd *pw = home && *home ? NULL : getpwuid(getuid());
    char *base = path_join(home && *home ? home : pw ? pw->pw_dir : "/", fallback), *out = path_join(base, "barec");
    free(base);
    return out;
}

/* Where config.json is, and the vault when none is set. Not created until something is saved. */
char *config_dir(void) {
    return barec_dir("XDG_CONFIG_HOME", ".config");
}

/* What the program writes: sessions. Sessions under it are written with the default umask: the directory keeps other
   accounts out. */
char *state_dir(void) {
    char *path = barec_dir("XDG_STATE_HOME", ".local/state");
    struct stat st;
    if (stat(path, &st) != 0) mkdir_p(path, 0700);
    else if (st.st_mode & 077) chmod(path, 0700);
    return path;
}

static char *settings_path(void) {
    char *home = config_dir(), *out = path_join(home, "config.json");
    free(home);
    return out;
}

/* The person's value for a setting is copied into every new session, where one of the wrong type would quietly mean
   something else. NULL when all are usable; null is always allowed, and settings that are not read from this file are
   not looked at. */
static char *settings_type_error(const char *path, const cJSON *data) {
    static const char *const wanted[] = {[ST_STR] = "a string", [ST_NUM] = "a number", [ST_BOOL] = "true or false"};
    for (const Setting *s = SETTINGS; s->key; s++) {
        const cJSON *v = s->user ? jobj(data, s->key) : NULL;
        if (!v || cJSON_IsNull(v) || s->type == ST_ANY) continue;
        bool ok = s->type == ST_STR ? cJSON_IsString(v) : s->type == ST_NUM ? cJSON_IsNumber(v) : cJSON_IsBool(v);
        if (!ok)
            return fmt("%s: \"%s\" must be %s. Fix it, or move the file away to start from the defaults.", path, s->key,
                       wanted[s->type]);
    }
    return NULL;
}

cJSON *read_settings(char **error) {
    char *path = settings_path();
    cJSON *data = NULL;
    if (!path_exists(path)) {
        data = cJSON_CreateObject();
    } else {
        char *text = read_file(path, NULL);
        if (!text) {
            if (error) *error = fmt("%s cannot be read.", path);
        } else if (!(data = cJSON_ParseWithOpts(text, NULL, true))) {
            size_t line, col, chars;
            json_locate(text, cJSON_GetErrorPtr(), &line, &col, &chars);
            if (error)
                *error = fmt("%s is not valid JSON (line %zu, column %zu). Fix it, or move the file away to start "
                             "from the defaults.", path, line, col);
        } else if (!cJSON_IsObject(data)) {
            cJSON_Delete(data);
            data = NULL;
            if (error)
                *error = fmt("%s must hold a JSON object ({...}). Fix it, or move the file away to start from the "
                             "defaults.", path);
        }
        char *wrong = data ? settings_type_error(path, data) : NULL;
        if (wrong) {
            cJSON_Delete(data);
            data = NULL;
            if (error) *error = wrong;
            else free(wrong);
        }
        free(text);
    }
    free(path);
    return data;
}

cJSON *load_settings(void) {
    char *error = NULL;
    cJSON *data = read_settings(&error);
    free(error);
    return data ? data : cJSON_CreateObject();
}

/* The "vault" of config.json as a path: absolute, or under the account's home when it starts with "~/". NULL when it
   is not set, and with *error set when it cannot be used: going on without it would be a session that has silently
   lost its memory and instructions. Read apart from SETTINGS, as it belongs to the machine, not to a session. */
static char *vault_setting(const cJSON *settings, char **error) {
    const cJSON *v = jobj(settings, "vault");
    if (!v || cJSON_IsNull(v)) return NULL;
    const char *named = cJSON_IsString(v) ? v->valuestring : "", *home = getenv("HOME");
    char *path = NULL;
    if (*named == '/') path = xstrdup(named);
    else if (!strncmp(named, "~/", 2) && home && *home == '/') path = path_join(home, named + 2);
    if (path && is_dir(path)) return path;
    char *file = settings_path();
    if (error)
        *error = path ? fmt("%s: the \"vault\" folder %s does not exist. Create it, or fix the path.", file, path)
                      : fmt("%s: \"vault\" must be a folder's absolute path, or start with \"~/\".", file);
    free(file);
    free(path);
    return NULL;
}

/* This machine's name for its folder of sessions in the vault: $BAREC_HOST, else the hostname up to its first dot
   (Android's is often "localhost", hence the variable). NULL, with *error when error is not NULL, when it cannot name
   a folder of its own. */
char *host_name(char **error) {
    const char *named = getenv("BAREC_HOST");
    char buf[256] = "";
    if (named && *named) {
        if (snprintf(buf, sizeof buf, "%s", named) >= (int)sizeof buf) buf[0] = 0;     /* too long for a name */
    } else if (gethostname(buf, sizeof buf - 1) == 0) {
        buf[strcspn(buf, ".")] = 0;
    }
    if (*buf && !strchr(buf, '/') && *buf != '.') return xstrdup(buf);
    if (error)
        *error = named && *named
                     ? fmt("BAREC_HOST \"%s\" cannot name a folder: it must not hold a \"/\", start with \".\" or be "
                           "longer than 255 bytes.", named)
                     : xstrdup("This machine's hostname cannot name its folder of sessions in the vault: set "
                               "BAREC_HOST to a name for it.");
    return NULL;
}

int vault_check(const cJSON *settings, char **error) {
    char *wrong = NULL, *vault = vault_setting(settings, &wrong), *host = vault ? host_name(&wrong) : NULL;
    free(vault);
    free(host);
    if (!wrong) return 0;
    *error = wrong;
    return -1;
}

/* The vault config.json names, or NULL. */
static char *vault_named(void) {
    cJSON *settings = load_settings();
    char *path = vault_setting(settings, NULL);
    cJSON_Delete(settings);
    return path;
}

char *vault_dir(void) {
    char *path = vault_named();
    return path ? path : config_dir();
}

/* sessions/ in the vault, which holds one folder per machine; NULL when no vault is set. */
char *sessions_root(void) {
    char *vault = vault_named(), *out = vault ? path_join(vault, "sessions") : NULL;
    free(vault);
    return out;
}

/* This machine's sessions: its own folder of the vault's sessions/, which only it writes, so that a synced vault
   never has two machines writing one file; without a vault, the state folder's sessions/. */
char *sessions_dir(void) {
    char *root = sessions_root();
    if (!root) {
        char *home = state_dir(), *out = path_join(home, "sessions");
        free(home);
        return out;
    }
    char *host = host_name(NULL), *out = path_join(root, host ? host : "localhost");  /* main refused a bad name */
    mkdir(root, 0700);          /* readable by this account only, like the state folder; a failure shows on writing */
    mkdir(out, 0700);
    free(host);
    free(root);
    return out;
}

/* A read-modify-write of config.json under its lock, so two barec processes saving at once both keep their change. */
static int edit_settings(void (*edit)(cJSON *data, void *arg), void *arg, char **error) {
    char *home = config_dir(), *lock = path_join(home, "config.lock"), *path = settings_path();
    mkdir_p(home, 0700);
    int fd = open(lock, O_CREAT | O_RDWR, 0600), rc = -1;
    if (fd >= 0) flock(fd, LOCK_EX);
    cJSON *data = read_settings(error);          /* never written over a file that could not be read */
    if (data) {
        edit(data, arg);
        rc = json_save(path, data, JF_INDENT);
        if (rc != 0 && error) *error = fmt("%s could not be written.", path);
        cJSON_Delete(data);
    }
    if (fd >= 0) {
        flock(fd, LOCK_UN);
        close(fd);
    }
    free(home);
    free(lock);
    free(path);
    return rc;
}

typedef struct {
    const char *key;
    cJSON *value;
} Change;

static void put_setting(cJSON *data, void *arg) {
    Change *c = arg;
    jset(data, c->key, c->value);
    c->value = NULL;
}

int save_setting(const char *key, cJSON *value, char **error) {
    Change c = {key, value};
    int rc = edit_settings(put_setting, &c, error);
    cJSON_Delete(c.value);                       /* still ours when the file could not be read */
    return rc;
}

/* ---- global display preferences -------------------------------------------------------------------------------
   These deliberately do not go through SETTINGS: a terminal's colors are not session state and must not be sent to
   the model. A null value clears an inherited override; an omitted value leaves it alone. */
static char **display_slot(DisplayConfig *config, const char *key) {
#define ROLE_SLOT(role) if (!strcmp(key, #role)) return &config->role;
    COLOR_ROLES(ROLE_SLOT)
#undef ROLE_SLOT
    return NULL;
}

static void display_colors_clear(DisplayConfig *config) {
#define ROLE_CLEAR(role) free(config->role), config->role = NULL;
    COLOR_ROLES(ROLE_CLEAR)
#undef ROLE_CLEAR
}

void display_config_init(DisplayConfig *config) {
    memset(config, 0, sizeof *config);
    config->theme = DISPLAY_THEME_AUTO;
}

void display_config_free(DisplayConfig *config) {
    display_colors_clear(config);
    config->theme = DISPLAY_THEME_AUTO;
}

/* SGR parameters are data, not terminal text: digits and semicolons only, so a config value cannot inject a control
   sequence. The accepted forms include 34, 1;34, 38;5;75 and 38;2;10;20;30. */
static bool display_sgr(const char *text) {
    size_t len = strlen(text), parts = 0;
    if (!len || len > 63) return false;
    unsigned value = 0;
    bool digit = false;
    for (const char *p = text;; p++) {
        if (*p >= '0' && *p <= '9') {
            digit = true;
            value = value * 10 + (unsigned)(*p - '0');
            if (value > 255) return false;
            continue;
        }
        if (!digit || (*p && *p != ';') || (*p == ';' && !p[1])) return false;
        if (++parts > 8) return false;
        if (!*p) return true;
        value = 0;
        digit = false;
    }
}

static int display_theme(const char *text) {
    if (!strcmp(text, "auto")) return DISPLAY_THEME_AUTO;
    if (!strcmp(text, "dark")) return DISPLAY_THEME_DARK;
    if (!strcmp(text, "light")) return DISPLAY_THEME_LIGHT;
    return -1;
}

static int display_invalid(char **error, const char *what, const char *why) {
    if (error) *error = *what ? fmt("display.%s %s", what, why) : fmt("display %s", why);
    return -1;
}

static int display_validate(DisplayConfig *config, const cJSON *object, char **error) {
    if (!cJSON_IsObject(object)) return display_invalid(error, "", "must be an object");
    const cJSON *field;
    cJSON_ArrayForEach(field, object) {
        if (strcmp(field->string, "theme") && strcmp(field->string, "colors"))
            return display_invalid(error, field->string, "is not a display setting");
    }
    const cJSON *theme = jobj(object, "theme");
    if (theme && !cJSON_IsNull(theme) &&
        (!cJSON_IsString(theme) || display_theme(theme->valuestring) < 0))
        return display_invalid(error, "theme", "must be auto, dark or light");
    const cJSON *colors = jobj(object, "colors");
    if (!colors || cJSON_IsNull(colors)) return 0;
    if (!cJSON_IsObject(colors)) return display_invalid(error, "colors", "must be an object");
    cJSON_ArrayForEach(field, colors) {
        if (!display_slot(config, field->string))
            return display_invalid(error, field->string, "is not a color role");
        if (cJSON_IsNull(field)) continue;
        if (!cJSON_IsString(field) || !display_sgr(field->valuestring))
            return display_invalid(error, field->string, "must be 1-8 numeric SGR parameters separated by semicolons");
    }
    return 0;
}

int display_config_apply(DisplayConfig *config, const cJSON *object, char **error) {
    if (error) *error = NULL;
    if (display_validate(config, object, error) != 0) return -1;
    const cJSON *theme = jobj(object, "theme");
    if (theme) config->theme = cJSON_IsNull(theme) ? DISPLAY_THEME_AUTO : display_theme(theme->valuestring);
    const cJSON *colors = jobj(object, "colors");
    if (!colors) return 0;
    if (cJSON_IsNull(colors)) {
        display_colors_clear(config);
        return 0;
    }
    const cJSON *field;
    cJSON_ArrayForEach(field, colors) {
        char **slot = display_slot(config, field->string);
        char *copy = cJSON_IsNull(field) ? NULL : xstrdup(field->valuestring);
        free(*slot);
        *slot = copy;
    }
    return 0;
}

static cJSON *display_defaults_read(const char *path, char **error) {
    char *raw = read_file(path, NULL);
    if (!raw) {
        if (error) *error = fmt("%s cannot be read.", path);
        return NULL;
    }
    cJSON *data = cJSON_ParseWithOpts(raw, NULL, true);
    if (!data) {
        char *why = json_error(raw);
        if (error) *error = fmt("%s: %s", path, why ? why : "invalid JSON");
        free(why);
    } else if (!cJSON_IsObject(data)) {
        if (error) *error = fmt("%s: display defaults must be a JSON object", path);
        cJSON_Delete(data);
        data = NULL;
    }
    free(raw);
    return data;
}

int display_config_load(DisplayConfig *config, const cJSON *user_settings, char **error) {
    if (error) *error = NULL;
    display_config_init(config);
    const char *path = getenv("BAREC_DISPLAY_DEFAULTS");
    if (path && *path) {
        if (*path != '/') {
            if (error) *error = xstrdup("BAREC_DISPLAY_DEFAULTS must be an absolute path");
            goto fail;
        }
        cJSON *defaults = display_defaults_read(path, error);
        if (!defaults) goto fail;
        char *why = NULL;
        int rc = display_config_apply(config, defaults, &why);
        cJSON_Delete(defaults);
        if (rc != 0) {
            if (error) *error = fmt("%s: %s", path, why ? why : "invalid display defaults");
            free(why);
            goto fail;
        }
        free(why);
    }
    const cJSON *display = jobj(user_settings, "display");
    if (display) {
        char *why = NULL;
        if (display_config_apply(config, display, &why) != 0) {
            char *settings = settings_path();
            if (error) *error = fmt("%s: %s", settings, why ? why : "invalid display settings");
            free(settings);
            free(why);
            goto fail;
        }
        free(why);
    }
    return 0;
fail:
    display_config_free(config);
    return -1;
}

/* THE settings table. A setting is one row here and nothing else: default_config, the keys a person's config.json may
   set for new sessions, the command-line flags and the flags a resumed session ignores are all derived from it.
   def is the default as text (NULL: null); workdir's is replaced by the folder barec runs in. */
const Setting SETTINGS[] = {
    /* key                          type     default                     user   flag             fixed */
    {"model",                       ST_STR,  "default",                  true,  "--model",       false},
    {"api_base",                    ST_STR,  NULL,                       true,  "--api-base",    true},
    {"api_key_env",                 ST_STR,  NULL,                       true,  "--api-key-env", true},
    {"stream",                      ST_BOOL, "true",                     false, NULL,            false},
    {"max_output_tokens",           ST_NUM,  NULL,                       true,  NULL,            false},
    {"workdir",                     ST_STR,  ".",                        false, NULL,            false},
    {"bash_timeout_s",              ST_NUM,  "120",                      true,  NULL,            false},
    {"tool_output_max_chars",       ST_NUM,  "40000",                    true,  NULL,            false},
    {"status_line",                 ST_BOOL, "true",                     false, NULL,            false},
    {"max_turns",                   ST_NUM,  "1000",                     false, NULL,            false},
    {"context_window",              ST_NUM,  NULL,                       true,  NULL,            false},
    {"fold_hint_percent",           ST_NUM,  "50",                       true,  NULL,            false},
    {"reasoning_effort",            ST_STR,  NULL,                       true,  "--effort",      false},
    {"send_reasoning",              ST_ANY,  "auto",                     true,  NULL,            false},
    {"show_thinking",               ST_BOOL, "true",                     true,  NULL,            false},
    {"request_extra",               ST_ANY,  NULL,                       true,  NULL,            false},
    {"max_retries",                 ST_NUM,  "5",                        true,  NULL,            false},
    {"stream_idle_timeout_ms",      ST_NUM,  "300000",                   true,  NULL,            false},
    {NULL, ST_ANY, NULL, false, NULL, false},
};

cJSON *setting_default(const Setting *s) {
    if (!s->def) return cJSON_CreateNull();
    if (s->type == ST_BOOL) return cJSON_CreateBool(!strcmp(s->def, "true"));
    if (s->type == ST_NUM) return cJSON_CreateNumber(strtod(s->def, NULL));
    return cJSON_CreateString(s->def);
}

const Setting *setting_for_flag(const char *flag) {
    for (const Setting *s = SETTINGS; s->key; s++)
        if (s->flag && !strcmp(s->flag, flag)) return s;
    return NULL;
}

cJSON *default_config(void) {
    cJSON *c = cJSON_CreateObject();
    char cwd[PATH_MAX];
    for (const Setting *s = SETTINGS; s->key; s++) {
        bool here = !strcmp(s->key, "workdir");
        cJSON_AddItemToObject(c, s->key, here ? cJSON_CreateString(getcwd(cwd, sizeof cwd) ? cwd : ".")
                                              : setting_default(s));
    }
    return c;
}

/* The flag at argv[*i], if it is one of the settings' flags, into overrides together with its value (an empty value
   leaves the setting alone). 0: not such a flag; 1: taken, *i is on the value; -1: the value is missing. */
int take_flag(cJSON *overrides, int argc, char **argv, int *i) {
    const Setting *s = setting_for_flag(argv[*i]);
    if (!s) return 0;
    if (*i + 1 >= argc) return -1;
    const char *value = argv[++*i];
    if (*value) jset_str(overrides, s->key, value);
    return 1;
}

/* A resumed session keeps the API it started with: take those flags' settings out of the overrides and return the
   flags that were given. */
void drop_fixed_overrides(cJSON *overrides, strlist *flags) {
    for (const Setting *s = SETTINGS; s->key; s++) {
        if (!s->fixed || !jobj(overrides, s->key)) continue;
        sl_add(flags, s->flag);
        cJSON_DeleteItemFromObjectCaseSensitive(overrides, s->key);
    }
}

/* The nearest folder from real up that holds a .git, or NULL when none does. */
static char *git_top(const char *real) {
    char *dir = xstrdup(real);
    for (;;) {
        char *git = path_join(dir, ".git"), *up = path_dir(dir);
        bool here = path_exists(git), end = !strcmp(up, dir);
        free(git);
        if (here || end) {
            free(up);
            if (here) return dir;
            free(dir);
            return NULL;
        }
        free(dir);
        dir = up;
    }
}

/* Git's last answer: one session start asks for the same folder several times, and each question is a process. root is
   NULL when cwd was outside any repository. Both strings are owned here and live until the next answer, or exit. */
static struct {
    char *cwd, *root;
} git_answer;

static bool same_root(const char *a, const char *b) {
    return a && b ? !strcmp(a, b) : a == b;
}

/* A repository's own .git/config can name a command (core.fsmonitor) that git would run in a folder nobody has
   looked at yet. */
static int git_ask(const char *cwd, char **root) {
    char *argv[] = {"git", "-c", "core.fsmonitor=false", "rev-parse", "--show-toplevel", NULL};
    run_opts opts = {.cwd = cwd, .timeout_s = 5};
    sb out;
    sb_init(&out);
    *root = NULL;
    int rc = run_capture(argv, &opts, &out, NULL);
    if (rc == 0) {
        *root = str_strip(out.s);
        if (!**root) {
            free(*root);
            *root = NULL;
        }
    }
    sb_free(&out);
    return rc;
}

/* An answer is kept only when the .git folders on disk explain it, and used only while they still do: a repository
   made or removed during a session is seen, and a git that failed for a reason of its own is asked again. */
char *git_root(const char *cwd) {
    char *real = real_path(cwd), *top = git_top(real), *root = NULL;
    if (git_answer.cwd && !strcmp(git_answer.cwd, real) && same_root(git_answer.root, top)) {
        free(real);
        return top;
    }
    int rc = git_ask(real, &root);
    if (rc >= 0 && same_root(root, top)) {
        free(git_answer.cwd);
        free(git_answer.root);
        git_answer.cwd = real;
        git_answer.root = top;
        return root;
    }
    free(real);
    free(top);
    return root;
}

char *project_root(const char *cwd, char **here) {
    char *real = real_path(cwd), *root = git_root(real);
    if (!root) root = xstrdup(real);
    if (here) *here = real;
    else free(real);
    return root;
}

int trust_level(const char *cwd) {
    cJSON *settings = load_settings();
    char *key = project_root(cwd, NULL);
    const char *level = jstr(jobj(settings, "projects"), key);
    int out = !level ? -1 : !strcmp(level, "trusted") ? 1 : !strcmp(level, "untrusted") ? 0 : -1;
    free(key);
    cJSON_Delete(settings);
    return out;
}

static void put_trust(cJSON *data, void *arg) {
    Change *c = arg;
    if (!cJSON_IsObject(jobj(data, "projects"))) jset(data, "projects", cJSON_CreateObject());
    jset(jobj(data, "projects"), c->key, c->value);
    c->value = NULL;
}

int set_trust(const char *cwd, bool trusted, char **error) {
    char *key = project_root(cwd, NULL);         /* runs git: worked out before the lock is taken */
    Change c = {key, cJSON_CreateString(trusted ? "trusted" : "untrusted")};
    int rc = edit_settings(put_trust, &c, error);
    cJSON_Delete(c.value);
    free(key);
    return rc;
}

char *api_url(const char *api_base, const char *path) {
    char *base = xstrdup(api_base ? api_base : "");
    size_t n = strlen(base);
    while (n && base[n - 1] == '/') base[--n] = 0;
    char *url = fmt("%s%s", base, path);
    free(base);
    return url;
}

/* What barec tells the person, never the model, about a context window below the recommended size; NULL when it is
   large enough or not known. */
char *window_warning(const cJSON *cfg) {
    double window = jnum(cfg, "context_window", 0);
    if (window <= 0 || window >= 131072) return NULL;
    char *w = group_digits((long long)window);
    char *text = fmt("context window %s tokens: barec is meant for 128k or more; small windows fill quickly", w);
    free(w);
    return text;
}

/* The API answers {"data": [...]}; some servers answer a bare array or {"models": [...]} instead,
   whose rows may carry "name" or "model" instead of "id". */
bool fetch_models(const char *api_base, const char *key, double timeout_s, strlist *ids, char **error) {
    char *url = api_url(api_base, "/models");
    cJSON *data = http_get_json(url, key, timeout_s, error);
    free(url);
    if (!data) return false;
    const cJSON *rows = cJSON_IsArray(data) ? data : jobj(data, "data"), *row;
    if (!cJSON_IsArray(rows)) rows = jobj(data, "models");
    cJSON_ArrayForEach(row, rows) {
        const char *id = cJSON_IsString(row) ? row->valuestring : jstr(row, "id") ? jstr(row, "id")
                         : jstr(row, "name") ? jstr(row, "name") : jstr(row, "model");
        if (id && *id) sl_add(ids, id);
    }
    cJSON_Delete(data);
    return true;
}

char *probe_first_model(const char *api_base, const char *key) {
    strlist ids = {0};
    char *first = fetch_models(api_base, key, 2.0, &ids, NULL) && ids.n ? xstrdup(ids.v[0]) : NULL;
    sl_free(&ids);
    return first;
}

char *config_api_key(const cJSON *cfg, char **error) {
    const char *env = jstr(cfg, "api_key_env"), *value = env && *env ? getenv(env) : NULL;
    char *key = str_strip(value ? value : "");
    bool bad = false;
    for (const char *p = key; *p; p++) bad = bad || (unsigned char)*p < 0x20 || *p == 0x7f;
    if (*key && !bad) return key;
    if (bad && error)
        *error = fmt("the API key in $%s has a line break or another control character in it; nothing was sent", env);
    free(key);
    return NULL;
}
