/* barec in C: one loop, one bash tool, a transcript the model edits. Everything is declared here. */
#ifndef BAREC_H
#define BAREC_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <signal.h>
#include <stdio.h>
#include <strings.h>
#include <sys/types.h>

#include "../vendor/cJSON.h"

#define BAREC_VERSION "0.3.0"

/* ---- util.c ---------------------------------------------------------------------------------------------------- */
typedef struct {
    char *s;
    size_t len, cap;
} sb;

void sb_init(sb *b);
void sb_free(sb *b);
void sb_add(sb *b, const char *data, size_t n);
void sb_adds(sb *b, const char *text);
void sb_addc(sb *b, char c);
void sb_addf(sb *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
char *sb_take(sb *b);
char *fmt(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
char *vfmt(const char *fmt, va_list ap) __attribute__((format(printf, 1, 0)));
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
void *xmalloc(size_t n);
void *xrealloc(void *p, size_t n);
void *xreallocarray(void *p, size_t n, size_t size);  /* n * size, aborting on overflow */

typedef struct {
    char **v;
    size_t n, cap;
} strlist;

void sl_add(strlist *l, const char *s);
void sl_take(strlist *l, char *s);
void sl_free(strlist *l);
char *sl_join(const strlist *l, const char *sep);
bool sl_has(const strlist *l, const char *s);
void sl_sort(strlist *l);

double now_s(void);
double mono_s(void);
void sleep_s(double seconds);

bool starts_with(const char *s, const char *prefix);
bool ends_with(const char *s, const char *suffix);
char *str_replace(const char *s, const char *what, const char *with);
char *str_strip(const char *s);
char *str_lower(const char *s);
const char *ci_find(const char *hay, const char *needle);
bool re_search(const char *pattern, const char *text);          /* POSIX extended, case-insensitive */
bool has_word(const char *text, const char *word);
char *group_digits(long long n);                                /* 1234567 -> "1,234,567" */
char *shell_quote(const char *s);

size_t utf8_len(const char *s);
size_t utf8_offset(const char *s, size_t chars);                /* byte offset of the chars-th code point */
char *utf8_clip(const char *s, size_t chars);
char *utf8_clean(const char *data, size_t n);                   /* invalid bytes become U+FFFD */

void sha256_hex(const void *data, size_t n, char out[65]);
void random_hex(char *out, size_t hex_chars);                  /* at most 128; out holds hex_chars + 1 */

char *read_file(const char *path, size_t *len);
int write_file(const char *path, const void *data, size_t n);
int write_file_atomic(const char *path, const void *data, size_t n);
int mkdir_p(const char *path, mode_t mode);
bool path_exists(const char *path);
bool is_dir(const char *path);
bool is_file(const char *path);
double file_mtime(const char *path);
long long file_size(const char *path);
int rm_rf(const char *path);
int copy_file(const char *from, const char *to);
char *path_join(const char *a, const char *b);
char *path_dir(const char *path);
const char *path_base(const char *path);
char *real_path(const char *path);
int list_dir(const char *path, strlist *names);                 /* sorted; without . and .. */
long long dir_bytes(const char *path);
char *which(const char *name);

#define JF_INDENT 1                 /* json.dumps(indent=1) */
#define JF_TIGHT 2                  /* separators (",", ":") */
#define JF_ASCII 4                  /* ensure_ascii=True */
char *json_dump(const cJSON *v, int flags);
cJSON *json_load_file(const char *path);
int json_save(const char *path, const cJSON *v, int flags);     /* atomic; indent=1 plus newline when JF_INDENT */
const char *jstr(const cJSON *obj, const char *key);            /* NULL unless a string */
double jnum(const cJSON *obj, const char *key, double fallback);
bool jtruthy(const cJSON *v);                                   /* Python truthiness */
bool jget_truthy(const cJSON *obj, const char *key);
cJSON *jobj(const cJSON *obj, const char *key);
void jset(cJSON *obj, const char *key, cJSON *value);           /* replace keeping position, or append */
void jset_str(cJSON *obj, const char *key, const char *value);
void jset_num(cJSON *obj, const char *key, double value);
void jset_bool(cJSON *obj, const char *key, bool value);

typedef struct {
    const char *cwd;
    double timeout_s;               /* 0: none */
    bool new_group;
    bool cancellable;               /* g_cancel kills it: -3 */
} run_opts;

const char *tmp_dir(void);                                      /* $TMPDIR when set and not empty, else /tmp */
const char *editor_command(const char *fallback);               /* $VISUAL, else $EDITOR, else fallback */

/* Starting a child. in, out and err are descriptors to become its 0, 1 and 2: -1 leaves the parent's, SPAWN_NULL (in
   only) is /dev/null. envp is a NULL-terminated NAME=VALUE list built beforehand; NULL passes the parent's. */
#define SPAWN_NULL (-2)
typedef struct {
    const char *cwd;
    bool new_group;                 /* setsid: the child leads its own process group */
    int in, out, err;
    char *const *envp;
} spawn_opts;
#define SPAWN_OPTS {.in = -1, .out = -1, .err = -1}
enum { SPAWN_CHDIR = 1, SPAWN_EXEC };

/* Starts file (found on PATH when it has no slash) with argv. Returns the pid, or -1 with errno set and *stage (may be
   NULL) saying whether the chdir or the exec failed. Every descriptor above 2 is closed in the child. */
pid_t spawn_child(const char *file, char *const argv[], const spawn_opts *opts, int *stage);

/* Runs argv, capturing stdout and stderr. Returns the exit status, -1 when it could not start, -2 on timeout, -3
   when the person stopped it. */
int run_capture(char *const argv[], const run_opts *opts, sb *out, sb *err);
/* For a forked child before exec: close every descriptor from lowfd up, except keep (-1: none). Async-signal-safe. */
void close_from(int lowfd, int keep);

extern volatile sig_atomic_t g_cancel;                          /* the person stopped the turn */

/* ---- sse.c ----------------------------------------------------------------------------------------------------- */
typedef void (*sse_cb)(void *ctx, const char *event, const char *data);
typedef struct {
    sb line, data;
    char *event;
    sse_cb cb;
    void *ctx;
} sse_parser;

void sse_init(sse_parser *p, sse_cb cb, void *ctx);
/* False when one event passes MAX_ANSWER_BYTES: the rest is not to be fed. */
bool sse_feed(sse_parser *p, const char *data, size_t n);
void sse_finish(sse_parser *p);
void sse_free(sse_parser *p);

/* ---- http.c ---------------------------------------------------------------------------------------------------- */
enum { NET_OK = 0, NET_REFUSED, NET_DNS, NET_TIMEOUT, NET_CONNECT, NET_CUT, NET_TLS, NET_OTHER, NET_CANCELLED,
       NET_TOO_LARGE };
/* The most of an answer that is held as one piece: a whole body, or one event of a stream. Far above any real reply,
   and low enough that a server sending without end stops the transfer, not barec for lack of memory. */
#define MAX_ANSWER_BYTES (32 << 20)

typedef struct {
    int net;                        /* NET_* */
    long status;
    sb body;                        /* the whole body unless on_data took it */
    char *content_type;
    char *retry_after;
    char *error;                    /* curl's words for a failed transfer */
    bool started;                   /* a final (not 1xx) status line arrived */
} http_result;

typedef struct {
    const char *url;
    const char **headers;           /* NULL-terminated "Name: value" */
    const char *body;               /* POST when set, else GET */
    double timeout_s;               /* whole transfer; 0: none */
    double idle_timeout_s;          /* without a byte; 0: none */
    bool cancellable;               /* g_cancel aborts it */
    /* Called with body bytes of a 2xx answer; false ends the transfer as NET_TOO_LARGE. */
    bool (*on_data)(void *ctx, const char *data, size_t n);
    void *ctx;
} http_request;

void http_perform(const http_request *req, http_result *res);
void http_result_free(http_result *res);
cJSON *http_get_json(const char *url, const char *bearer, double timeout_s, char **error);
double parse_retry_after(const char *value);                    /* whole seconds only; -1 when absent */

/* ---- config.c -------------------------------------------------------------------------------------------------- */
char *config_dir(void);   /* config.json, and what vault_dir() holds when no vault is set */
char *state_dir(void);    /* sessions/, builtin-skills/ */
char *sessions_dir(void);  /* this machine's sessions: <vault>/sessions/<host>/, else <state>/sessions/ */
char *sessions_root(void); /* <vault>/sessions/, every machine's folder of sessions; NULL without a vault */
char *host_name(char **error);  /* $BAREC_HOST, else the short hostname; NULL (and *error) when no folder can have it */
/* The person's config.json: {} when absent; NULL with *error set when it cannot be used. */
cJSON *read_settings(char **error);
cJSON *load_settings(void);
/* What the person and the model write for every session: SOUL.md, AGENTS.md, memory/, skills/. The "vault" of
   config.json, else config_dir(). vault_check says at startup whether it can be used: -1 with *error set if not. */
char *vault_dir(void);
int vault_check(const cJSON *settings, char **error);
int save_setting(const char *key, cJSON *value, char **error);  /* takes value */

/* THE color roles: each is a key of display.colors, a field of DisplayConfig and one of Palette. A new role is one row
   here and, in the same place, a value in each of render.c's PALETTES, which the compiler asks for. */
#define COLOR_ROLES(X)                                                                                                \
    X(user)                                                                                                           \
    X(chrome)                                                                                                         \
    X(rail)                                                                                                           \
    X(add)                                                                                                            \
    X(del)                                                                                                            \
    X(reply)                                                                                                          \
    X(tool)

/* Display preferences are global, unlike SETTINGS: they never enter a session's config or the model's context. */
enum { DISPLAY_THEME_AUTO, DISPLAY_THEME_DARK, DISPLAY_THEME_LIGHT };
typedef struct {
    int theme;
#define ROLE_FIELD(role) char *role;                            /* owned; NULL keeps the built-in palette value */
    COLOR_ROLES(ROLE_FIELD)
#undef ROLE_FIELD
} DisplayConfig;
/* Initialize before apply/load; free releases every color string. load initializes config itself. */
void display_config_init(DisplayConfig *config);
void display_config_free(DisplayConfig *config);
/* Validate and layer one display object over an initialized config. On error, config is unchanged and *error is
   allocated. */
int display_config_apply(DisplayConfig *config, const cJSON *object, char **error);
/* Built-ins, then $BAREC_DISPLAY_DEFAULTS (a JSON display object), then the user's config.json display object. */
int display_config_load(DisplayConfig *config, const cJSON *user_settings, char **error);

typedef struct {
    const char *key;
    enum { ST_STR, ST_NUM, ST_BOOL, ST_ANY } type;
    const char *def;            /* the default as text; NULL is null */
    bool user;                  /* a new session may take it from the person's config.json */
    const char *flag;           /* the command-line flag that sets it for one session */
    bool fixed;                 /* a resumed session keeps its own, and ignores the flag */
} Setting;
/* Said when api_base is not set: there is no default server. */
#define NO_SERVER "no model server is set: give its address with --api-base URL, or set api_base in config.json"
extern const Setting SETTINGS[];                                /* ends with key NULL; see config.c */
cJSON *setting_default(const Setting *s);                  /* a new value */
const Setting *setting_for_flag(const char *flag);
int take_flag(cJSON *overrides, int argc, char **argv, int *i);
cJSON *default_config(void);
void drop_fixed_overrides(cJSON *overrides, strlist *flags);
char *window_warning(const cJSON *cfg);
char *git_root(const char *cwd);
/* The repository root of cwd, or its real path outside one; *here (may be NULL) gets the real path of cwd. */
char *project_root(const char *cwd, char **here);
int trust_level(const char *cwd);                               /* 1 trusted, 0 untrusted, -1 not said */
int set_trust(const char *cwd, bool trusted, char **error);
char *probe_first_model(const char *api_base, const char *key);
/* api_base with any trailing slashes dropped, then path. */
char *api_url(const char *api_base, const char *path);
/* The ids GET <api_base>/models lists, in any of the shapes servers answer; false (with *error) when unreadable. */
bool fetch_models(const char *api_base, const char *key, double timeout_s, strlist *ids, char **error);
/* The key in the variable api_key_env names, without the whitespace around it (a file it was read from ends in a
   newline); the caller frees it. NULL when there is none, or with *error (may be NULL) when it could end the header it
   goes in. */
char *config_api_key(const cJSON *cfg, char **error);

/* ---- agent.c, chat.c, bash.c ----------------------------------------------------------------------------------- */
typedef struct Agent Agent;
typedef void (*observer_fn)(void *ctx, const char *kind, const cJSON *data);

struct Agent {
    char *h, *out_dir;
    char *io_error;                 /* the last storage failure: the file and the cause */
    cJSON *cfg, *meta, *items;
    char *prompt;
    char sha[65];
    int saved_len;
    long saved_bytes;
    bool edited_pending, log_to_stderr, no_stream_options, response_started;
    strlist notes;
    char *user;
    observer_fn observer;
    void *observer_ctx;
    int lock_fd;
    bool with_context;              /* a new session's first message starts with context_block (true but in tests) */
};

typedef struct {                    /* how a submitted message ended, for the front end to show */
    const char *status;             /* done, error, interrupted, context_full, stopped_max_turns */
    char *summary;                  /* the reply, or what stopped the turn; malloc'd */
    int exit;                       /* exit_status_of(status) */
} Outcome;

typedef struct {                    /* a model call that failed for good */
    int status;
    char *body, *code;
    double retried_s;
} ModelError;

enum { CALL_OK = 0, CALL_HTTP, CALL_STREAM_FAILURE, CALL_INTERRUPTED, CALL_NETWORK, CALL_UNREADABLE, CALL_CANCELLED };
typedef struct {                    /* what a model call answered */
    cJSON *message;                 /* the assistant message, as it goes into the transcript */
    char *model;
    bool cut;                       /* finish_reason "length": the reply stopped at the token limit */
    double input, cached, output, reasoning;                    /* tokens */
    double latency_s;
} Reply;

typedef struct {
    int kind;
    int status;
    char *body, *code, *problem;
    double retry_after;             /* -1: none */
    int net;
    Reply reply;
} CallResult;

Agent *agent_new(const char *root);
void agent_free(Agent *a);
/* Takes the session's lock until agent_close and loads it: 0, or EXIT_BUSY / EXIT_ERROR with *error. */
int agent_open(Agent *a, char **error);
void agent_close(Agent *a);
void agent_load_config(Agent *a);
void agent_log(Agent *a, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void agent_observe(Agent *a, const char *kind, cJSON *data);    /* takes data */
int agent_save_transcript(Agent *a, bool good);         /* 0, or -1 after reporting why */
int agent_save_meta(Agent *a);
void agent_load_transcript_if_edited(Agent *a, const char *when);
void agent_append_note(Agent *a, const char *text);
char *agent_status_line(Agent *a);
/* Exit statuses of a headless run (docs/usage.md). */
enum { EXIT_DONE = 0, EXIT_ERROR = 1, EXIT_LIMIT = 2, EXIT_USAGE = 64, EXIT_BUSY = 75, EXIT_INTERRUPTED = 130 };
int exit_status_of(const char *status);     /* the exit status for the status a turn ended with */
/* On an open session, text as the next message (after the context block when it is the first); runs the turn. Both
   front ends come through here. Returns out->exit. */
int agent_submit(Agent *a, const char *text, Outcome *out);
int agent_set_title(Agent *a, const char *title);
long long meta_int(const Agent *a, const char *key);
void meta_add(Agent *a, const char *key, double by);
cJSON *tool_specs(const char *user);                            /* the request's "tools" */
/* Where call k of this turn writes its output. */
char *tool_output_path(Agent *a, int k);
/* The timeout a bash call runs with, or why it cannot run. */
char *bash_timeout(const cJSON *cfg, const cJSON *args, long *seconds);
char *tool_bash(Agent *a, const cJSON *args, long timeout, int k, bool *cancelled);
char *truncate_middle(const char *text, long limit, const char *full_path);
char *error_detail(const char *body);
char *error_code(const char *body);
char *json_error(const char *text);                             /* where it is not JSON; NULL when valid */
void json_locate(const char *text, const char *at, size_t *line, size_t *col, size_t *chars);
char *url_host(const char *url);                                /* lowercased, without port */
char *url_netloc(const char *url);
enum { STREAM_TEXT, STREAM_REASONING, STREAM_REASONING_END, STREAM_END };
void agent_on_stream(Agent *a, int event, const char *delta);

cJSON *chat_user(const char *text);
cJSON *chat_tool_result(const char *call_id, const char *output);
cJSON *chat_body(Agent *a);
/* A streamed reply as its bytes arrive: feed (false: an event too large), end, then the reply it adds up to. The text
   is shown through a's observer as it comes. */
typedef struct chat_stream chat_stream;
chat_stream *chat_stream_new(Agent *a);
bool chat_stream_feed(chat_stream *st, const char *data, size_t n);
void chat_stream_end(chat_stream *st);
void chat_stream_reply(chat_stream *st, Reply *out);
void chat_stream_free(chat_stream *st);
void chat_send(Agent *a, const char *token, CallResult *out);
cJSON *chat_open_calls(const cJSON *items);                     /* array of id strings */
int chat_pair_calls(cJSON *items, const char *text);
int chat_strip_images(cJSON *items);
int chat_strip_reasoning(cJSON *items);
char *chat_text(const cJSON *content);
void call_result_free(CallResult *r);

/* ---- session.c ------------------------------------------------------------------------------------------------- */
typedef struct {
    char *id, *path, *cwd, *title, *created;
    char *host;                     /* in a list: the machine whose folder it is in; "" for this one */
    bool interactive, has_project;
    long long turns, model_calls, input_tokens;
    double updated, asked;
    cJSON *meta;
} SessionInfo;

cJSON *new_config(const char *cwd, bool interactive, const cJSON *overrides);
#define LOCK_FILE "lock"
#define STATE_FILE "state.json"
#define LAST_GOOD "log/transcript.last_good.json"
/* Each returns 0, or EXIT_BUSY / EXIT_ERROR with *error (malloc'd) saying why. */
int session_lock(const char *dir, int *fd, char **error);
void session_unlock(int *fd);
char *session_unsupported(const char *dir);                     /* why dir cannot be opened, or NULL */
cJSON *state_load(const char *dir, char **error);
int state_save(const char *dir, const cJSON *state, char **error);
cJSON *session_identity(const char *cwd, bool interactive, bool project);
/* A new session, published only once complete; NULL with *error. */
char *session_create(const char *cwd, bool interactive, const cJSON *overrides, bool project, char **error);
/* A copy of dir as a new session; held is dir's lock when the caller holds it, else -1. NULL with *error, *code. */
char *session_fork(const char *dir, int held, char **error, int *code);
bool session_foreign(const char *dir);                          /* another machine's: this one only reads it */
/* The session to open for dir: dir itself when it is this machine's; else this machine's copy that carries it on,
   made now unless one is there already. NULL with *error, *code. */
char *session_adopt(const char *dir, char **error, int *code);
bool session_info(const char *dir, SessionInfo *out);
void session_info_free(SessionInfo *s);
/* Sessions with a turn, newest first. cwd NULL: every folder's. Returns a malloc'd array. */
SessionInfo *session_list(const char *cwd, bool interactive_only, size_t *n);
void session_list_free(SessionInfo *list, size_t n);
char *session_find(const char *prefix);
/* The newest session that ran in cwd (any folder when NULL), or NULL. */
char *session_latest(const char *cwd, bool interactive_only);
/* Opens the session --resume ID, or --resume / -c ("latest here"), asks for. *dir stays NULL when a new one is to be
   started. Returns 1 after printing the error when ID matches no single session; see ends that message. */
int session_pick(const char *cwd, bool interactive_only, bool cont, const char *resume, const char *see, char **dir);
/* The one transcript reader: {"items": [...]} or a bare list of messages. NULL with *why when it is neither. */
cJSON *transcript_parse(const char *raw, size_t len, char **why);
cJSON *transcript_items(cJSON *data);                           /* takes ownership of data */
cJSON *transcript_load(const char *path);                       /* NULL when unreadable or not a transcript */
extern const char INTERACTIVE_NOTE[];
char *first_user_text(const char *dir);
char *context_block(const char *cwd, bool project);

typedef struct {
    char *name, *description, *path;
    bool model_invocation;
    bool builtin;                   /* compiled into the binary, not replaced by a file of the same name */
} Skill;
Skill *skills_find(const char *cwd, bool project, size_t *n);
void skills_free(Skill *s, size_t n);
void skill_dirs(const char *cwd, bool project, strlist *out);
bool project_files_present(const char *cwd);

/* ---- repl.c, main.c -------------------------------------------------------------------------------------------- */
/* ---- markdown.c -------------------------------------------------------------------------------------------------- */
typedef struct {
    bool color;
    const char *accent, *rail;      /* SGR parameters: headings, code spans and markers; rails and rules */
    const char *base, *mark;        /* the reply's own text color, and the mark each of its lines starts with */
    int width;                      /* of the terminal, 0 when unknown */
} MdLook;
char *markdown_render(const char *text, size_t n, const MdLook *look);  /* terminal text, ending in a newline */

/* ---- render.c -------------------------------------------------------------------------------------------------- */
enum { TOOLS_BRIEF, TOOLS_TAIL, TOOLS_FULL };    /* how much of a command's output is shown */
/* What was shown last, so that one blank line separates what the person sent, thinking, the reply, each command. */
enum { BLOCK_NONE, BLOCK_USER, BLOCK_THINK, BLOCK_TEXT, BLOCK_TOOL, BLOCK_TOOL_DONE, BLOCK_NOTE };

typedef struct {
#define ROLE_FIELD(role) const char *role;
    COLOR_ROLES(ROLE_FIELD)
#undef ROLE_FIELD
} Palette;

typedef struct {                    /* strip_feed's place in a text that comes in pieces; zeroed at its start */
    int state, tail;                /* CF_* in render.c; bytes the UTF-8 character still needs */
    bool c2;                        /* 0xc2 came: a C1 control or a character, as the next byte says */
} ControlFilter;

typedef struct {
    FILE *out;
    const DisplayConfig *display;   /* borrowed: it must outlive the renderer */
    Palette palette;
    bool color, midline, thinking;
    bool interactive;               /* the margin-aligned scrolling REPL, not another front end */
    bool said;                      /* reply text was shown since this was last cleared */
    int theme;                      /* the palette when color is on: 16 colors, 256 on dark, 256 on light */
    bool theme_auto, wide;          /* may OSC 11 choose dark/light; whether those palettes exist */
    int tools;                      /* TOOLS_*; only what the person sees: the model's copy is whole */
    bool show_thinking;
    bool live;                      /* may draw the working row, which is erased before the next output */
    bool animate;                   /* the working row spins and counts the seconds; render_stop ends that */
    const char *busy;               /* the working row on screen, or NULL */
    double busy_since;
    int block;                      /* BLOCK_* */
    bool fresh;                     /* the block has shown nothing yet: blank lines it starts with are dropped */
    int newlines;                   /* at the end of what was shown; 2 or more: a blank line is already there */
    bool markdown;                  /* the reply is drawn from its Markdown, a block at a time */
    sb md;                          /* reply text not drawn yet: the block still coming */
    sb held;                        /* raw text not shown yet: spaces and the word still coming after them */
    int col;                        /* columns of raw text shown on this line */
    size_t md_scan;                 /* in md: the start of the first line not looked at */
    char md_fence;                  /* in a fenced code block: its character, ` or ~ */
    size_t md_fence_len;
    bool md_blank;                  /* the last line looked at was blank */
    bool md_drawing;
    ControlFilter filter;           /* of the raw reply or thinking being streamed */
} Renderer;

void render_init(Renderer *r, FILE *out, const DisplayConfig *display);
void render_set_theme(Renderer *r, int theme);
enum { OSC11_INVALID = -1, OSC11_INCOMPLETE = 0, OSC11_DARK = 1, OSC11_LIGHT = 2 };
/* One incremental xterm OSC 11 reply; non-NULL *used gets its length when a complete reply returns dark or light. */
int osc11_theme(const char *data, size_t len, size_t *used);
void render_event(void *ctx, const char *kind, const cJSON *data);     /* an observer_fn */
void render_close_line(Renderer *r);
void render_write(Renderer *r, const char *text);
void render_dim(Renderer *r, const char *text);
void render_busy(Renderer *r, const char *label);
void render_stop(Renderer *r);
void render_pad(Renderer *r);       /* one blank line, unless one is there */
void render_shown(Renderer *r);     /* a line was written past the renderer */
char *render_user_mark(const Renderer *r, bool for_readline);         /* what starts a line the person typed */
void strip_feed(ControlFilter *f, const char *text, size_t n, sb *out);
char *strip_controls(const char *s);
void render_markdown_flush(Renderer *r);    /* draws the reply text held back, if any */
char *edit_note(const cJSON *data);

bool is_command(const char *word);
int run_command(int argc, char **argv, const cJSON *overrides);
void command_usage(FILE *out);                                  /* the subcommands, one line each */
int run_interactive(const char *cwd, const char *first, cJSON *overrides, bool cont, const char *resume, bool fork,
                    const DisplayConfig *display);
extern const char PROMPT_MD[];
extern const unsigned int PROMPT_MD_LEN;
extern const char SKILL_CONTEXT_MD[];   /* skills/context/SKILL.md */
extern const char SKILL_MEMORY_MD[];    /* skills/memory/SKILL.md */
char *kfmt(double n);
char *status_text(Agent *a);
void install_sigint(void);

#endif
