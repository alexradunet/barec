/* The interactive session: a readline prompt in a terminal that scrolls. The reply streams as it comes, each command
   the model runs gets a line and the end of its output, Ctrl-C stops the turn, Ctrl-D leaves. */
#include "barec.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <readline/history.h>
#include <readline/readline.h>

typedef struct {
    char *dir, *cwd;
    Agent *a;
    Renderer r;
    char *prompt;                   /* the person's mark, for readline */
    bool show_stats;                /* the model, context and tokens under each turn */
    bool quit;
    const cJSON *overrides;         /* the flags, for the sessions /new, /resume and /fork open */
} Repl;

/* The text may hold a server's error, a reply or a title: only its words reach the terminal. */
static void say(Repl *r, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void say(Repl *r, const char *format, ...) {
    render_close_line(&r->r);
    va_list ap;
    va_start(ap, format);
    char *text = vfmt(format, ap), *clean = strip_controls(text);
    va_end(ap);
    render_write(&r->r, clean);
    free(clean);
    fputc('\n', r->r.out);
    r->r.midline = false;
    render_shown(&r->r);
    fflush(r->r.out);
    free(text);
}

static void dim(Repl *r, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void dim(Repl *r, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    char *text = vfmt(format, ap);
    va_end(ap);
    render_dim(&r->r, text);
    free(text);
}

/* ---- the prompt ------------------------------------------------------------------------------------------------ */
static char *g_line;                /* readline's callback has no argument of its own */
static bool g_have_line;
static sb g_pending;
static size_t g_pending_at;
static rl_getc_func_t *g_default_getc;
static char g_osc_candidate[128];
static size_t g_osc_len, g_osc_hold_len;
static bool g_filter_osc;
#define OSC_PREFIX_LEN (sizeof "\x1b]11;rgb:" - 1)

static void on_line(char *line) {
    rl_callback_handler_remove();   /* or readline draws the prompt again before the turn's output */
    g_line = line;
    g_have_line = true;
}

static struct termios g_termios;    /* the terminal as barec found it */

/* readline is told not to catch signals (Ctrl-C is ours), so it no longer puts the terminal back when one ends barec:
   do it here, then die of the signal as before (the handler is reset, and the signal is held until it returns). */
static void on_fatal(int sig) {
    signal(sig, SIG_DFL);
    tcsetattr(0, TCSANOW, &g_termios);
    raise(sig);
}

static void restore_terminal_on_exit(void) {
    if (tcgetattr(0, &g_termios) != 0) return;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_fatal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

/* A line from the person; NULL at the end of input (Ctrl-D), or at Ctrl-C when *stopped is given (it is set then).
   Otherwise Ctrl-C drops what is typed. */
static char *read_line(const char *prompt, bool *stopped) {
    g_have_line = false;
    g_line = NULL;
    rl_callback_handler_install(prompt, on_line);
    while (!g_have_line) {
        if (g_cancel && stopped) {
            g_cancel = 0;
            *stopped = true;
            rl_callback_handler_remove();
            fputs("^C\n", rl_outstream);
            return NULL;
        }
        if (g_cancel) {
            g_cancel = 0;
            bool empty = rl_end == 0;
            rl_replace_line("", 0);
            fputs(empty ? "^C  (Ctrl-D or /quit leaves)\n" : "^C\n", rl_outstream);
            rl_on_new_line();
            rl_redisplay();
            continue;
        }
        if (g_pending_at < g_pending.len) {
            rl_callback_read_char();
            continue;
        }
        struct pollfd p = {0, POLLIN, 0};
        if (poll(&p, 1, -1) < 0) continue;      /* interrupted: look at g_cancel */
        rl_callback_read_char();
    }
    if (g_line && *g_line && !stopped) add_history(g_line);
    return g_line;
}

/* ---- terminal background query ---------------------------------------------------------------------------------
   OSC 11 shares the terminal's input queue with readline. Save unrelated bytes and feed them back through readline's
   own input function; never use stdio read-ahead here, which could consume a whole typed-ahead line. */
static void replay_candidate(const char *candidate, size_t len) {
    /* A long match is a terminal reply, not a command; short mismatches are ordinary escape keys. */
    if (len < OSC_PREFIX_LEN) sb_add(&g_pending, candidate, len);
}

static void filter_replay_invalid(void) {
    size_t from = g_osc_hold_len;
    if (from < OSC_PREFIX_LEN && g_osc_len > OSC_PREFIX_LEN) from = OSC_PREFIX_LEN;
    if (from > g_osc_len) from = g_osc_len;
    size_t esc = from;
    while (esc < g_osc_len && g_osc_candidate[esc] != '\x1b') esc++;
    if (esc == g_osc_len) {
        if (from < g_osc_len) sb_add(&g_pending, g_osc_candidate + from, g_osc_len - from);
        g_osc_len = g_osc_hold_len = 0;
        return;
    }
    if (esc > from) sb_add(&g_pending, g_osc_candidate + from, esc - from);
    size_t left = g_osc_len - esc;
    memmove(g_osc_candidate, g_osc_candidate + esc, left);
    g_osc_len = left;
    g_osc_hold_len = 0;                        /* the new Escape is input, not the held probe fragment */
    int theme = osc11_theme(g_osc_candidate, g_osc_len, NULL);
    if (theme == OSC11_INCOMPLETE) return;
    if (theme == OSC11_DARK || theme == OSC11_LIGHT) {
        g_osc_len = 0;
        return;
    }
    sb_add(&g_pending, g_osc_candidate, g_osc_len);   /* unmatched new sequence: replay all of it */
    g_osc_len = 0;
}

static void filter_byte(char c) {
    if (g_osc_len == sizeof g_osc_candidate) filter_replay_invalid();
    if (!g_osc_len && c != '\x1b') {
        sb_addc(&g_pending, c);
        return;
    }
    g_osc_candidate[g_osc_len++] = c;
    int theme = osc11_theme(g_osc_candidate, g_osc_len, NULL);
    if (theme == OSC11_INCOMPLETE) return;
    if (theme == OSC11_DARK || theme == OSC11_LIGHT) {
        g_osc_len = g_osc_hold_len = 0;        /* complete late reply: consume it */
        return;
    }
    filter_replay_invalid();
}

static int pending_getc(FILE *stream) {
    (void)stream;                              /* read(2), never stdio read-ahead */
    for (;;) {
        if (g_pending_at < g_pending.len) return (unsigned char)g_pending.s[g_pending_at++];
        g_pending_at = g_pending.len = 0;
        if (g_cancel) return READERR;
        struct pollfd p = {0, POLLIN, 0};
        int ready = poll(&p, 1, g_filter_osc && g_osc_len == 1 ? 100 : -1);
        if (ready < 0) {
            if (errno == EINTR) continue;
            return READERR;
        }
        if (!ready) {                          /* an unpaired Escape remains an Escape key */
            if (g_osc_len == 1) {
                if (!g_osc_hold_len) sb_addc(&g_pending, g_osc_candidate[0]);
                g_osc_len = g_osc_hold_len = 0;
            }
            continue;
        }
        char c;
        ssize_t n = read(0, &c, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return READERR;
        if (!n) return EOF;
        if (!g_filter_osc) return (unsigned char)c;
        filter_byte(c);
    }
}

static void pending_start(void) {
    sb_init(&g_pending);
    g_pending_at = g_osc_len = g_osc_hold_len = 0;
    g_filter_osc = false;
    g_default_getc = rl_getc_function;
    rl_getc_function = pending_getc;
}

static void pending_stop(void) {
    rl_getc_function = g_default_getc;
    g_default_getc = NULL;
    g_pending_at = g_osc_len = g_osc_hold_len = 0;
    g_filter_osc = false;
    sb_free(&g_pending);
}

static int terminal_write(int fd, const char *text, size_t len) {
    size_t at = 0;
    while (at < len) {
        ssize_t n = write(fd, text + at, len - at);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        at += (size_t)n;
    }
    return 0;
}

static void hold_query_fragment(const char *candidate, size_t len) {
    if (!len) return;
    if (len > sizeof g_osc_candidate) {
        replay_candidate(candidate, len);
        g_osc_hold_len = 0;
        return;
    }
    memcpy(g_osc_candidate, candidate, len);
    g_osc_len = g_osc_hold_len = len;
}

static void read_terminal_theme(Renderer *r) {
    char candidate[128], c = 0;
    size_t used = 0;
    double deadline = mono_s() + 0.20;
    for (;;) {
        double left = deadline - mono_s();
        if (g_cancel || left <= 0) break;
        struct pollfd p = {0, POLLIN, 0};
        int ready = poll(&p, 1, (int)(left * 1000) + 1);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (!ready) break;
        ssize_t n = read(0, &c, 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        if (!used && c != '\x1b') {                  /* unrelated input: abort and replay it */
            sb_addc(&g_pending, c);
            return;
        }
        if (used == sizeof candidate) {              /* bounded even for a malformed endless reply */
            replay_candidate(candidate, used);
            return;
        }
        candidate[used++] = c;
        int theme = osc11_theme(candidate, used, NULL);
        if (theme == OSC11_INCOMPLETE) continue;
        if (theme == OSC11_DARK || theme == OSC11_LIGHT) {
            render_set_theme(r, theme == OSC11_LIGHT ? 2 : 1);
            used = 0;
            break;
        }
        replay_candidate(candidate, used);            /* malformed reply: fallback, never echo it */
        return;
    }
    hold_query_fragment(candidate, used);             /* keep a partial reply for the input filter */
}

static int query_terminal_theme(Repl *r) {
    if (!r->r.color || !r->r.theme_auto || !r->r.wide || g_cancel) return 0;
    if (g_pending_at < g_pending.len || g_osc_len) return 0;   /* preserve input already being edited */
    int out_fd = fileno(r->r.out);
    struct stat input_stat, output_stat;
    if (out_fd < 0 || !isatty(0) || !isatty(out_fd) || fstat(0, &input_stat) != 0 ||
        fstat(out_fd, &output_stat) != 0 || input_stat.st_rdev != output_stat.st_rdev) return 0;
    struct pollfd already = {0, POLLIN, 0};
    if (poll(&already, 1, 0) < 0) return 0;
    if (already.revents & (POLLIN | POLLHUP | POLLERR)) return 0;   /* typed-ahead input wins; leave it queued */
    struct termios saved, raw;
    if (tcgetattr(0, &saved) != 0) return 0;
    raw = saved;
    raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(0, TCSANOW, &raw) != 0) return 0;
    static const char query[] = "\x1b]11;?\x1b\\";
    if (fflush(r->r.out) == 0 && terminal_write(out_fd, query, sizeof query - 1) == 0) {
        g_filter_osc = true;                    /* also consume replies which arrive after the deadline */
        g_osc_len = g_osc_hold_len = 0;
        read_terminal_theme(&r->r);
    }
    return tcsetattr(0, TCSANOW, &saved) == 0 ? 0 : -1;
}

/* ---- @path mentions ---------------------------------------------------------------------------------------------
   The text typed reaches the model as typed: the model reads the file itself. These only help the person write it. */
static char *mention_match(const char *text, int state) {
    char *name = rl_filename_completion_function(text + 1, state);
    if (!name) return NULL;
    /* readline stats "@name", which is no file, so it would append a space where a folder wants its slash */
    struct stat st;
    bool folder = stat(name, &st) == 0 && S_ISDIR(st.st_mode);
    char *with_at = fmt("@%s%s", name, folder && !ends_with(name, "/") ? "/" : "");
    free(name);
    return with_at;
}

static char **complete_mention(const char *text, int start, int end) {
    (void)start;
    (void)end;
    if (text[0] != '@') return NULL;            /* any other word completes as readline does */
    rl_attempted_completion_over = 1;
    rl_completion_append_character = '\0';      /* after a folder's slash no space; after a file none is needed */
    return rl_completion_matches(text, mention_match);
}

/* ---- sessions -------------------------------------------------------------------------------------------------- */
static void close_session(Repl *r) {
    agent_free(r->a);
    r->a = NULL;
    free(r->dir);
    r->dir = NULL;
}

/* Switches to dir (taken) only once it is open: a session that cannot be opened leaves the current one as it was.
   0, or the exit status the failure would have at startup, after saying why. */
static int open_session(Repl *r, char *dir, const cJSON *overrides) {
    Agent *a = agent_new(dir);
    a->log_to_stderr = false;
    char *error = NULL;
    int rc = agent_open(a, &error);
    if (rc != 0) {
        say(r, "%s", error);
        free(error);
        agent_free(a);
        free(dir);
        return rc;
    }
    close_session(r);
    r->dir = dir;
    r->a = a;
    const cJSON *f;
    cJSON_ArrayForEach(f, overrides) jset(r->a->cfg, f->string, cJSON_Duplicate(f, true));
    r->a->observer = render_event;
    r->a->observer_ctx = &r->r;
    /* what the person sees follows the session's config; /thinking changes it for this run */
    r->r.show_thinking = jget_truthy(r->a->cfg, "show_thinking");
    return 0;
}

/* Another session keeps the API it started with, as a resumed one does at startup. */
static int open_existing(Repl *r, char *dir) {
    cJSON *own = cJSON_Duplicate(r->overrides, true);
    strlist ignored = {0};
    drop_fixed_overrides(own, &ignored);
    sl_free(&ignored);
    int rc = open_session(r, dir, own);
    cJSON_Delete(own);
    return rc;
}

/* A session of another folder: the commands the person runs, @ files, skills and trust follow the model there. The
   process folder moves too, as the @path completion is relative to it. */
static void follow_workdir(Repl *r) {
    const char *work = jstr(r->a->cfg, "workdir");
    char *here = work && *work ? realpath(work, NULL) : NULL, *now = realpath(r->cwd, NULL);
    if (work && *work && (!here || !now || strcmp(here, now))) {
        if (here && chdir(here) == 0) {
            free(r->cwd);
            r->cwd = xstrdup(here);
            say(r, "This session works in %s: commands and @ files are from there now.", here);
        } else {
            say(r, "This session worked in %s, which is gone: commands and @ files stay in %s.", work, r->cwd);
        }
    }
    free(here);
    free(now);
}

static bool trusted(const Repl *r) {
    return !cJSON_IsFalse(jobj(r->a->cfg, "project_instructions"));
}

static void banner(Repl *r, bool resumed) {
    const char *model = jstr(r->a->cfg, "model") ? jstr(r->a->cfg, "model") : "";
    say(r, "barec %s \xc2\xb7 %s \xc2\xb7 %s", BAREC_VERSION, model, r->cwd);
    if (resumed) {
        char *title = first_user_text(r->dir);
        dim(r, "resumed %s (%d items)%s%s", path_base(r->dir), cJSON_GetArraySize(r->a->items), *title ? ": " : "",
            title);
        free(title);
    } else {
        dim(r, "/help lists the commands; Ctrl-C stops the model, Ctrl-D leaves");
    }
    char *small = window_warning(r->a->cfg);
    if (small) dim(r, "%s", small);
    free(small);
}

/* ---- a turn ---------------------------------------------------------------------------------------------------- */
static void send(Repl *r, const char *text) {
    /* Keep typed-ahead lines canonical and buffered, but stop their kernel echo from colliding with the renderer. */
    struct termios saved, noecho;
    if (tcgetattr(0, &saved) != 0) {
        say(r, "Could not read terminal settings: %s", strerror(errno));
        return;
    }
    noecho = saved;
    noecho.c_lflag &= ~(tcflag_t)ECHO;
    if (tcsetattr(0, TCSANOW, &noecho) != 0) {
        say(r, "Could not disable terminal echo: %s", strerror(errno));
        return;
    }
    r->r.said = false;
    render_shown(&r->r);            /* the line the person typed */
    r->r.block = BLOCK_USER;
    g_cancel = 0;
    render_busy(&r->r, "working\xe2\x80\xa6");
    Outcome out;
    agent_submit(r->a, text, &out);
    g_cancel = 0;
    render_close_line(&r->r);
    bool quiet = !strcmp(out.status, "done") && (r->r.said || !out.summary || !*out.summary);
    if (!quiet || r->show_stats) render_pad(&r->r);
    if (!strcmp(out.status, "interrupted")) {
        say(r, "Interrupted \xc2\xb7 tell the model what to do instead");
    } else {
        if (strcmp(out.status, "done")) say(r, "%s: %s", out.status, out.summary ? out.summary : "");
        else if (!quiet) say(r, "%s", out.summary);                                    /* a reply not streamed */
        if (r->show_stats) {
            char *line = status_text(r->a);
            dim(r, "%s", line);
            free(line);
        }
    }
    int echo_error = tcsetattr(0, TCSANOW, &saved) == 0 ? 0 : errno;
    r->r.block = BLOCK_NONE;
    free(out.summary);
    if (echo_error) say(r, "Could not restore terminal echo: %s", strerror(echo_error));
}

/* ---- commands -------------------------------------------------------------------------------------------------- */
static void cmd_status(Repl *r, const char *arg) {
    (void)arg;
    const cJSON *c = r->a->cfg;
    const char *env = jstr(c, "api_key_env");
    char *line = status_text(r->a);
    say(r, "session  %s", r->dir);
    say(r, "folder   %s%s", r->cwd, trusted(r) ? "" : " (not trusted: its AGENTS.md and skills are left out)");
    say(r, "server   %s", jstr(c, "api_base") ? jstr(c, "api_base") : "");
    char *key = config_api_key(c, NULL);
    if (env && *env) say(r, "key      $%s (%s)", env, key ? "set" : "not set");
    else say(r, "key      none");
    free(key);
    say(r, "now      %s", line);
    free(line);
}

/* Runs `program path` with the terminal handed over until it ends; false when it did not run or failed. */
static bool run_on_file(const char *program, const char *path) {
    char *quoted = shell_quote(path), *command = fmt("%s %s", program, quoted);
    char *argv[] = {"sh", "-c", command, NULL};
    pid_t pid = spawn_child("/bin/sh", argv, NULL, NULL);
    int status = 0;
    while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    g_cancel = 0;
    free(command);
    free(quoted);
    return pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static void cmd_edit(Repl *r, const char *arg) {
    (void)arg;
    const char *editor = editor_command("vi");
    /* the file is written first when the session has none yet */
    char *path = path_join(r->dir, "transcript.json");
    if (!path_exists(path) && (agent_save_transcript(r->a, true) != 0 || agent_save_meta(r->a) != 0))
        say(r, "/edit: %s", r->a->io_error);
    else if (!run_on_file(editor, path)) say(r, "/edit failed: `%s` did not run", editor);
    else dim(r, "an edited transcript is loaded with your next message");
    free(path);
}

/* "  (desktop)" after a session of another machine's folder; "" for this machine's. */
static char *host_tag(const SessionInfo *s) {
    if (!*s->host) return xstrdup("");
    char *clean = strip_controls(s->host), *out = fmt("  (%s)", clean);    /* a folder synced from anywhere */
    free(clean);
    return out;
}

/* Another machine's session is carried on in a copy of this machine's: its folder is that machine's alone. Takes
   pick; what to open, or NULL after saying why there is nothing. */
static char *here_to_open(Repl *r, char *pick) {
    if (!session_foreign(pick)) return pick;
    char *error = NULL;
    int code = 0;
    char *copy = session_adopt(pick, &error, &code);
    if (!copy) say(r, "/resume failed: %s", error);
    else dim(r, "%s is another machine's: going on in this machine's copy, %s", path_base(pick), path_base(copy));
    free(error);
    free(pick);
    return copy;
}

static void cmd_resume(Repl *r, const char *arg) {
    size_t n = 0;
    SessionInfo *rows = session_list(r->cwd, true, &n);
    char *pick = NULL;
    if (*arg) {
        char *end = NULL;
        long k = strtol(arg, &end, 10);
        if (end && !*end && k >= 1 && (size_t)k <= n) pick = xstrdup(rows[k - 1].path);
        else pick = session_find(arg);
        if (!pick) say(r, "No single session matches %s.", arg);
    } else if (!n) {
        say(r, "No earlier session in this directory.");
    } else {
        for (size_t i = 0; i < n && i < 20; i++) {
            char when[32];
            time_t t = (time_t)rows[i].asked;
            struct tm tm = {0};
            localtime_r(&t, &tm);
            strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
            char *title = utf8_clip(*rows[i].title ? rows[i].title : "(untitled)", 60), *host = host_tag(&rows[i]);
            say(r, "%3zu  %s  %s%s%s", i + 1, when, title, host, !strcmp(rows[i].path, r->dir) ? "  (this one)" : "");
            free(host);
            free(title);
        }
        dim(r, "/resume N switches to one");
    }
    session_list_free(rows, n);
    if (!pick || !(pick = here_to_open(r, pick))) return;
    if (!strcmp(pick, r->dir)) {
        say(r, "That is this session.");
        free(pick);
        return;
    }
    if (open_existing(r, pick) != 0) return;
    follow_workdir(r);
    banner(r, true);
}

static void cmd_quit(Repl *r, const char *arg) {
    (void)arg;
    r->quit = true;
}

static void cmd_new(Repl *r, const char *arg) {
    (void)arg;
    char *error = NULL, *d = session_create(r->cwd, true, r->overrides, true, &error);
    if (!d) {
        say(r, "/new failed: %s", error);
        free(error);
    } else if (open_session(r, d, NULL) == 0) {
        banner(r, false);
    }
}

static void cmd_fork(Repl *r, const char *arg) {
    (void)arg;
    char *error = NULL;
    int code = 0;
    /* this process holds the session's lock: the copy is made under it, not by taking it again */
    char *copy = session_fork(r->dir, r->a->lock_fd, &error, &code);
    if (!copy) {
        say(r, "/fork failed: %s", error);
        free(error);
        return;
    }
    char *before = xstrdup(path_base(r->dir));
    if (open_existing(r, copy) == 0) {
        follow_workdir(r);
        say(r, "Forked %s into %s.", before, path_base(r->dir));
    }
    free(before);
}

static void cmd_rename(Repl *r, const char *arg) {
    if (!*arg) say(r, "/rename needs the title: /rename fix the login test");
    else if (agent_set_title(r->a, arg) == 0) say(r, "Renamed to %s", arg);
    else say(r, "/rename: %s", r->a->io_error);
}

/* What the person sees of the turns to come; the model's side does not change. */
static void cmd_thinking(Repl *r, const char *arg) {
    if (!*arg) r->r.show_thinking = !r->r.show_thinking;
    else if (!strcmp(arg, "on") || !strcmp(arg, "off")) r->r.show_thinking = !strcmp(arg, "on");
    else {
        say(r, "/thinking takes on, off or nothing (to switch)");
        return;
    }
    say(r, "Thinking is %s.", r->r.show_thinking ? "shown" : "hidden");
}

static void cmd_stats(Repl *r, const char *arg) {
    if (!*arg) r->show_stats = !r->show_stats;
    else if (!strcmp(arg, "on") || !strcmp(arg, "off")) r->show_stats = !strcmp(arg, "on");
    else {
        say(r, "/stats takes on, off or nothing (to switch)");
        return;
    }
    say(r, "The model, context and tokens are %s after each turn.", r->show_stats ? "shown" : "not shown");
}

static void cmd_markdown(Repl *r, const char *arg) {
    if (!*arg) r->r.markdown = !r->r.markdown;
    else if (!strcmp(arg, "on") || !strcmp(arg, "off")) r->r.markdown = !strcmp(arg, "on");
    else {
        say(r, "/markdown takes on, off or nothing (to switch)");
        return;
    }
    say(r, "Replies are shown %s.", r->r.markdown ? "formatted from their Markdown" : "as the model wrote them");
}

static void cmd_tools(Repl *r, const char *arg) {
    static const char *const names[] = {"brief", "tail", "full"};
    int pick = -1;
    for (int i = 0; i < 3; i++)
        if (!strcmp(arg, names[i])) pick = i;
    if (*arg && pick < 0) {
        say(r, "/tools takes brief, tail or full");
        return;
    }
    if (pick >= 0) r->r.tools = pick;
    static const char *const what[] = {"only the command", "the command and the end of its output",
                                       "the command and its output (a long one cut in the middle)"};
    say(r, "Commands: %s shows %s.", names[r->r.tools], what[r->r.tools]);
    if (pick < 0) dim(r, "/tools brief|tail|full changes it; the whole output is always in the session's outputs");
}

static void cmd_help(Repl *r, const char *arg);

/* THE table of the session's own commands: dispatch and /help come from it. */
static const struct ReplCommand {
    const char *name, *help;
    void (*run)(Repl *r, const char *arg);
} REPL_TABLE[] = {
    {"/fork", "copy this conversation into a new session and go on there", cmd_fork},
    {"/edit", "edit the model's transcript in $EDITOR; the edit is used from your next message", cmd_edit},
    {"/new", "start a new session in this directory", cmd_new},
    {"/resume", "switch to an earlier session of this directory (/resume N, or an ID)", cmd_resume},
    {"/rename", "give this session a title", cmd_rename},
    {"/status", "model, server, context and tokens of this session", cmd_status},
    {"/thinking", "show or hide the model's thinking (/thinking on|off)", cmd_thinking},
    {"/tools", "how much of each command's output to show: brief, tail or full", cmd_tools},
    {"/markdown", "show replies formatted from their Markdown or as written (/markdown on|off)", cmd_markdown},
    {"/stats", "show or hide the model, context and tokens after each turn (/stats on|off)", cmd_stats},
    {"/help", "commands and keys", cmd_help},
    {"/quit", "leave (Ctrl-D also works)", cmd_quit},
};
#define REPL_TABLE_N (sizeof REPL_TABLE / sizeof REPL_TABLE[0])

static void cmd_help(Repl *r, const char *arg) {
    (void)arg;
    for (size_t i = 0; i < REPL_TABLE_N; i++) say(r, "  %-9s %s", REPL_TABLE[i].name, REPL_TABLE[i].help);
    say(r, "  Ctrl-C stops the model; a line typed while it works is read when it is done; Ctrl-D leaves");
}

/* Returns false when the line was not one of the session's own commands. */
static bool command(Repl *r, const char *line) {
    size_t head = strcspn(line, " \t");
    char *name = xstrndup(line, head), *arg = str_strip(line + head);
    bool known = false;
    for (size_t i = 0; i < REPL_TABLE_N && !known; i++) {
        if (strcmp(name, REPL_TABLE[i].name)) continue;
        known = true;
        REPL_TABLE[i].run(r, arg);
    }
    free(name);
    free(arg);
    return known;
}

static void handle(Repl *r, const char *raw) {
    char *text = str_strip(raw);
    /* a line that begins with a space is a message whatever it starts with */
    bool literal = raw[0] == ' ' || raw[0] == '\t';
    if (!*text) {
    } else if (!literal && text[0] == '!') {
        /* the shortcut is gone; sending the line would hand the model a command the person meant to run */
        say(r, "No ! shortcut: run commands in your own shell (start the line with a space to send it as a message).");
    } else if (!literal && text[0] == '/' && command(r, text)) {
    } else if (!literal && text[0] == '/' && !strchr(text + 1, '/')) {
        say(r, "No command %.*s (/help lists them; start the line with a space to send it as a message).",
            (int)strcspn(text, " "), text);
    } else {
        send(r, text);
    }
    free(text);
}

/* The first time in a folder: whether the person trusts what is in it. 1 yes, 0 no, -1 backed out, -2 Ctrl-C. */
static int ask_trust(const char *cwd) {
    char *key = project_root(cwd, NULL);
    printf("Do you trust the files in this folder?\n  %s\n"
           "Either way, commands run with your permissions: barec has no sandbox. Use a container for code you do "
           "not trust.\n"
           "  y  yes, I trust this folder: its AGENTS.md and project skills are loaded\n"
           "  n  no: its AGENTS.md and project skills are left out\n", key);
    free(key);
    int answer = -1;
    bool stopped = false;
    char *line = read_line("[y/n] ", &stopped);
    if (stopped) return -2;
    if (line && (line[0] == 'y' || line[0] == 'Y')) answer = 1;
    else if (line && (line[0] == 'n' || line[0] == 'N')) answer = 0;
    free(line);
    if (answer >= 0) {
        char *error = NULL;
        if (set_trust(cwd, answer == 1, &error) != 0) fprintf(stderr, "%s\n", error ? error : "not saved");
        free(error);
    }
    return answer;
}

static int run_interactive_inner(const char *cwd, const char *first, cJSON *overrides, bool cont, const char *resume,
                                 bool fork, const DisplayConfig *display) {
    if (!isatty(0)) {
        fputs("The interactive session needs a terminal; use `barec -p \"<task>\"` for scripts.\n", stderr);
        return EXIT_USAGE;
    }
    char *d;
    if (session_pick(cwd, true, cont, resume, "", &d)) return EXIT_USAGE;
    bool resumed = d != NULL;
    if (d && (fork || session_foreign(d))) {        /* go on in a copy; the session picked stays as it was */
        char *error = NULL;
        int code = 0;
        char *copy = fork ? session_fork(d, -1, &error, &code) : session_adopt(d, &error, &code);
        if (copy && fork) fprintf(stderr, "Forked %s into %s.\n", path_base(d), path_base(copy));
        else if (copy) fprintf(stderr, "%s is another machine's: going on in this machine's copy, %s.\n", path_base(d),
                               path_base(copy));
        else fprintf(stderr, "Could not %s session %s: %s.\n", fork ? "fork" : "copy", path_base(d), error);
        free(error);
        free(d);
        d = copy;
        if (!d) return code;
    }
    rl_catch_signals = 0;           /* Ctrl-C is ours: it stops the turn, or clears the line */
    restore_terminal_on_exit();
    rl_outstream = stdout;
    rl_basic_word_break_characters = " \t\n";       /* so the @ stays part of the word being completed */
    rl_attempted_completion_function = complete_mention;
    if (!d) {
        int trust = trust_level(cwd) < 0 ? ask_trust(cwd) : 1;
        if (trust < 0) return trust == -2 ? EXIT_INTERRUPTED : 0;
        char *error = NULL;
        d = session_create(cwd, true, overrides, true, &error);
        if (!d) {
            fprintf(stderr, "barec: %s\n", error);
            free(error);
            return EXIT_ERROR;
        }
    } else {
        strlist flags = {0};
        drop_fixed_overrides(overrides, &flags);
        for (size_t i = 0; i < flags.n; i++) fprintf(stderr, "Ignored for a resumed session: %s.\n", flags.v[i]);
        sl_free(&flags);
    }
    Repl r;
    memset(&r, 0, sizeof r);
    r.cwd = xstrdup(cwd);
    r.overrides = overrides;
    render_init(&r.r, stdout, display);
    r.r.live = r.r.animate = true;
    r.r.interactive = true;
    if (query_terminal_theme(&r) != 0) {
        free(r.cwd);
        free(d);
        fputs("barec: could not restore the terminal after the background query\n", stderr);
        return EXIT_ERROR;
    }
    r.prompt = render_user_mark(&r.r, true);
    int rc = open_session(&r, d, resumed ? overrides : NULL);
    if (rc != 0) {
        free(r.prompt);
        free(r.cwd);
        return rc;
    }
    if (resumed) follow_workdir(&r);
    banner(&r, resumed);
    if (first && *first) {
        char *mark = render_user_mark(&r.r, false);
        fputs(mark, r.r.out);           /* apart from the text: say would drop its color */
        say(&r, "%s", first);
        free(mark);
        handle(&r, first);
    }
    while (!r.quit) {
        render_pad(&r.r);
        char *line = read_line(r.prompt, NULL);
        if (!line) {
            fputc('\n', stdout);
            break;
        }
        handle(&r, line);
        free(line);
    }
    rl_callback_handler_remove();
#ifdef RL_READLINE_VERSION
    rl_clear_history();
#else
    clear_history();
#endif
    render_stop(&r.r);
    close_session(&r);
    free(r.prompt);
    free(r.cwd);
    return 0;
}

int run_interactive(const char *cwd, const char *first, cJSON *overrides, bool cont, const char *resume, bool fork,
                    const DisplayConfig *display) {
    pending_start();
    int rc = run_interactive_inner(cwd, first, overrides, cont, resume, fork, display);
    pending_stop();
    return rc;
}
