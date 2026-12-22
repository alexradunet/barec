/* The test runner. `run-tests [-v] [-j N] [NAME...]` runs every test whose name contains one of the NAMEs (all when
   none is given), each in a forked child of its own with a fresh folder, N at a time. A child that crashes, trips a
   sanitizer or hangs fails its test and only that one. */
#include "t.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <regex.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef BAREC_ROOT
#error "BAREC_ROOT names the repository; the Makefile defines it"
#endif

#define TEST_TIMEOUT_S 120

typedef struct {
    const char *name, *file;
    t_fn fn;
} t_case;

static t_case *cases;
static size_t n_cases, cap_cases;
int t_failures;
static char *tmp_folder, *home_folder;

void t_register(const char *name, const char *file, t_fn fn) {
    if (n_cases == cap_cases) {
        cap_cases = cap_cases ? cap_cases * 2 : 64;
        cases = xrealloc(cases, cap_cases * sizeof *cases);
    }
    cases[n_cases++] = (t_case){name, file, fn};
}

/* ---- checks ---------------------------------------------------------------------------------------------------- */
void t_fail(const char *file, int line, const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    fprintf(stderr, "%s:%d: ", file, line);
    vfprintf(stderr, format, ap);
    fputc('\n', stderr);
    va_end(ap);
    t_failures++;
}

/* _exit, not exit: LeakSanitizer runs at exit and would report what the test itself never freed. Leaks in barec are
   found where it matters, in the binary the tests run. */
_Noreturn void t_stop(void) {
    fflush(NULL);
    _exit(t_failures ? 1 : 0);
}

bool t_str_eq(const char *file, int line, const char *got, const char *want) {
    if (got && want && !strcmp(got, want)) return true;
    t_fail(file, line, "strings differ\n--- want\n%s\n--- got\n%s\n---", want ? want : "(null)", got ? got : "(null)");
    return false;
}

bool t_contains(const char *file, int line, const char *hay, const char *needle, bool wanted) {
    bool has = hay && strstr(hay, needle);
    if (has == wanted) return true;
    t_fail(file, line, "%s \"%s\" in:\n%s\n---", wanted ? "missing" : "unexpected", needle, hay ? hay : "(null)");
    return false;
}

bool t_int_eq(const char *file, int line, const char *what, long long got, long long want) {
    if (got == want) return true;
    t_fail(file, line, "%s is %lld, want %lld", what, got, want);
    return false;
}

bool t_json_eq(const char *file, int line, const cJSON *got, const char *want) {
    cJSON *w = J(want);
    bool same = got && cJSON_Compare(got, w, true);
    if (!same) {
        char *g = got ? t_dump(got) : xstrdup("(none)"), *ws = t_dump(w);
        t_fail(file, line, "JSON differs\n--- want\n%s\n--- got\n%s\n---", ws, g);
        free(g);
        free(ws);
    }
    cJSON_Delete(w);
    return same;
}

cJSON *J(const char *text) {
    sb b;
    sb_init(&b);
    for (const char *p = text; *p; p++) {
        if (p[0] == '\\' && p[1] == '\'') sb_addc(&b, *++p);
        else sb_addc(&b, *p == '\'' ? '"' : *p);
    }
    cJSON *v = cJSON_Parse(b.s);
    if (!v) {
        fprintf(stderr, "J(): not JSON: %s\n", b.s);
        t_failures++;
        t_stop();
    }
    sb_free(&b);
    return v;
}

char *t_dump(const cJSON *v) {
    return json_dump(v, 0);
}

/* ---- folders --------------------------------------------------------------------------------------------------- */
const char *t_root(void) {
    return BAREC_ROOT;
}

const char *t_tmp(void) {
    return tmp_folder;
}

const char *t_home(void) {
    return home_folder;
}

char *t_path(const char *rel) {
    return path_join(tmp_folder, rel);
}

char *t_root_path(const char *rel) {
    return path_join(BAREC_ROOT, rel);
}

void t_write(const char *path, const char *text) {
    char *dir = path_dir(path);
    mkdir_p(dir, 0755);
    free(dir);
    if (write_file(path, text, strlen(text)) != 0) {
        fprintf(stderr, "cannot write %s: %s\n", path, strerror(errno));
        t_failures++;
        t_stop();
    }
}

char *t_read(const char *path) {
    return read_file(path, NULL);
}

/* ---- running programs ------------------------------------------------------------------------------------------ */
const char *t_barec_bin(void) {
    static char *bin;
    if (!bin) {
        const char *named = getenv("BAREC_BIN");
        bin = real_path(named && *named ? named : BAREC_ROOT "/build/barec");
        if (!bin) {
            fprintf(stderr, "no barec binary at %s; make builds it\n", named && *named ? named : "build/barec");
            exit(2);
        }
    }
    return bin;
}

extern char **environ;

static strlist env_with(const char *const *changes, bool clean) {
    strlist env = {0};
    for (char **e = environ; !clean && *e; e++) {
        bool replaced = false;
        for (const char *const *c = changes; c && *c && !replaced; c++) {
            const char *eq = strchr(*c, '=');
            size_t n = eq ? (size_t)(eq - *c) : strlen(*c);
            replaced = !strncmp(*e, *c, n) && (*e)[n] == '=';
        }
        if (!replaced) sl_add(&env, *e);
    }
    for (const char *const *c = changes; c && *c; c++)
        if (strchr(*c, '=')) sl_add(&env, *c);
    sl_take(&env, NULL);
    return env;
}

static void pump(int *fd, sb *into) {
    char buf[65536];
    ssize_t n = read(*fd, buf, sizeof buf);
    if (n > 0) {
        sb_add(into, buf, (size_t)n);
    } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
        close(*fd);
        *fd = -1;
    }
}

struct t_proc {
    pid_t pid;
    int in, out, err;
    const char *input;
    size_t left;
    double timeout_s;
    char *name;
    bool barec;
    sb outbuf;                      /* stdout read before t_wait, by t_read_line_with */
    size_t scanned;                 /* how far t_read_line_with has looked */
};

t_proc *t_start(const t_opts *opts, const char *const *argv) {
    static const t_opts none;
    if (!opts) opts = &none;
    int pi[2] = {-1, -1}, po[2], pe[2];
    if ((opts->input && pipe(pi) != 0) || pipe(po) != 0 || pipe(pe) != 0) {
        t_fail(__FILE__, __LINE__, "pipe: %s", strerror(errno));
        t_stop();
    }
    strlist env = env_with(opts->env, opts->clean_env);
    spawn_opts so = SPAWN_OPTS;
    so.cwd = opts->cwd ? opts->cwd : tmp_folder;
    so.in = opts->input ? pi[0] : SPAWN_NULL;
    int out_file = opts->out_path ? open(opts->out_path, O_WRONLY | O_CREAT, 0600) : -1;
    if (opts->out_path && out_file < 0) {
        t_fail(__FILE__, __LINE__, "cannot open %s: %s", opts->out_path, strerror(errno));
        t_stop();
    }
    so.out = opts->out_path ? out_file : po[1];
    so.err = pe[1];
    so.envp = env.v;
    strlist args = {0};                 /* execve takes char *, the callers' literals are const */
    for (const char *const *a = argv; *a; a++) sl_add(&args, *a);
    sl_take(&args, NULL);
    pid_t pid = spawn_child(args.v[0], args.v, &so, NULL);
    args.n--;
    sl_free(&args);
    sl_free(&env);
    if (pid < 0) {
        t_fail(__FILE__, __LINE__, "cannot start %s: %s", argv[0], strerror(errno));
        t_stop();
    }
    close(po[1]);
    close(pe[1]);
    if (out_file >= 0) close(out_file);
    t_proc *p = xmalloc(sizeof *p);
    *p = (t_proc){.pid = pid, .in = -1, .out = po[0], .err = pe[0], .input = opts->input,
                  .timeout_s = opts->timeout_s > 0 ? opts->timeout_s : 60, .name = xstrdup(argv[0])};
    sb_init(&p->outbuf);
    if (opts->input) {
        close(pi[0]);
        p->left = opts->input_len ? opts->input_len : strlen(opts->input);
        p->in = pi[1];
        fcntl(p->in, F_SETFL, fcntl(p->in, F_GETFL) | O_NONBLOCK);
        if (!p->left) {
            close(p->in);
            p->in = -1;
        }
    }
    return p;
}

pid_t t_pid(const t_proc *p) {
    return p->pid;
}

t_result t_wait(t_proc *p) {
    sb out = p->outbuf, err;
    sb_init(&err);
    int fds[2] = {p->out, p->err}, in = p->in;
    double deadline = mono_s() + p->timeout_s;
    bool timed_out = false;
    while (fds[0] >= 0 || fds[1] >= 0) {
        struct pollfd pf[3];
        int n = 0, at[3] = {-1, -1, -1};
        if (fds[0] >= 0) pf[at[0] = n++] = (struct pollfd){fds[0], POLLIN, 0};
        if (fds[1] >= 0) pf[at[1] = n++] = (struct pollfd){fds[1], POLLIN, 0};
        if (in >= 0) pf[at[2] = n++] = (struct pollfd){in, POLLOUT, 0};
        double wait = deadline - mono_s();
        if (wait <= 0) {
            timed_out = true;
            break;
        }
        if (poll(pf, (nfds_t)n, (int)(wait * 1000) + 1) < 0 && errno != EINTR) break;
        if (at[0] >= 0 && pf[at[0]].revents) pump(&fds[0], &out);
        if (at[1] >= 0 && pf[at[1]].revents) pump(&fds[1], &err);
        if (at[2] >= 0 && pf[at[2]].revents) {
            ssize_t w = write(in, p->input, p->left);
            if (w > 0) {
                p->input += w;
                p->left -= (size_t)w;
            }
            if (!p->left || (w < 0 && errno != EAGAIN && errno != EINTR)) {
                close(in);
                in = -1;
            }
        }
    }
    if (in >= 0) close(in);
    for (int i = 0; i < 2; i++)
        if (fds[i] >= 0) close(fds[i]);
    if (timed_out) kill(p->pid, SIGKILL);
    int status = 0;
    while (waitpid(p->pid, &status, 0) < 0 && errno == EINTR) {}
    t_result r = {0};
    r.status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    r.out_len = out.len;
    r.out = sb_take(&out);
    r.err = sb_take(&err);
    if (timed_out) t_fail(p->name, 0, "still running after %.0fs; killed", p->timeout_s);
    /* a sanitizer build reports on stderr; a report is a failure whatever the exit status */
    if (p->barec && (strstr(r.err, "Sanitizer") || strstr(r.err, "runtime error:")))
        t_fail(__FILE__, __LINE__, "sanitizer report from barec:\n%s", r.err);
    free(p->name);
    free(p);
    return r;
}

char *t_read_line_with(t_proc *p, const char *wanted, double timeout_s) {
    double deadline = mono_s() + timeout_s;
    for (;;) {
        char *nl;
        while (p->outbuf.s && (nl = memchr(p->outbuf.s + p->scanned, '\n', p->outbuf.len - p->scanned))) {
            char *line = xstrndup(p->outbuf.s + p->scanned, (size_t)(nl - p->outbuf.s) - p->scanned);
            p->scanned = (size_t)(nl - p->outbuf.s) + 1;
            if (strstr(line, wanted)) return line;
            free(line);
        }
        double left = deadline - mono_s();
        if (left <= 0 || p->out < 0) {
            t_fail(__FILE__, __LINE__, "no line with \"%s\" on stdout; it said:\n%s\n---", wanted,
                   p->outbuf.s ? p->outbuf.s : "");
            t_stop();
        }
        struct pollfd pf = {p->out, POLLIN, 0};
        if (poll(&pf, 1, (int)(left * 1000) + 1) > 0) pump(&p->out, &p->outbuf);
    }
}

t_result t_run(const t_opts *opts, const char *const *argv) {
    return t_wait(t_start(opts, argv));
}

static strlist barec_argv(const char *const *args) {
    strlist argv = {0};
    sl_add(&argv, t_barec_bin());
    for (const char *const *a = args; *a; a++) sl_add(&argv, *a);
    sl_take(&argv, NULL);
    return argv;
}

t_proc *t_barec_start(const t_opts *opts, const char *const *args) {
    strlist argv = barec_argv(args);
    t_proc *p = t_start(opts, (const char *const *)argv.v);
    p->barec = true;
    sl_free(&argv);
    return p;
}

t_result t_barec(const t_opts *opts, const char *const *args) {
    return t_wait(t_barec_start(opts, args));
}

/* ---- a terminal ------------------------------------------------------------------------------------------------ */
struct t_term {
    pid_t pid;
    int fd;
    sb raw, text;                   /* what was shown, and the same without escape sequences and carriage returns */
    size_t done, seen, raw_seen;    /* raw bytes stripped; text and raw readers' positions */
    int status;                     /* -1 while running */
};

t_term *t_term_start(const t_opts *opts, const char *const *args) {
    static const t_opts none;
    if (!opts) opts = &none;
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    REQUIRE(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    char *slave_name = xstrdup(ptsname(master));
    /* open from here on: macOS refuses to size a terminal that nothing has opened yet */
    int held = open(slave_name, O_RDWR | O_NOCTTY);
    REQUIRE(held >= 0);
    strlist argv = barec_argv(args);
    const char *const term_env[] = {"TERM=dumb", "COLUMNS=200", "LINES=50", NULL};
    strlist base = env_with(term_env, opts->clean_env);
    strlist env = {0};
    {
        /* the test's changes win over the terminal's defaults */
        char **saved = environ;
        environ = base.v;
        env = env_with(opts->env, false);
        environ = saved;
    }
    const char *cwd = opts->cwd ? opts->cwd : tmp_folder;
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        /* the terminal has to be the program's controlling one, or Ctrl-C typed into it interrupts nothing */
        setsid();
        int slave = open(slave_name, O_RDWR);
        if (slave < 0) _exit(126);
#ifdef TIOCSCTTY
        ioctl(slave, TIOCSCTTY, 0);
#endif
        dup2(slave, 0);
        dup2(slave, 1);
        dup2(slave, 2);
        close_from(3, -1);
        signal(SIGINT, SIG_DFL);
        signal(SIGPIPE, SIG_DFL);
        if (chdir(cwd) != 0) _exit(126);
        execve(argv.v[0], argv.v, env.v);
        _exit(127);
    }
    sl_free(&argv);
    sl_free(&base);
    sl_free(&env);
    close(held);                                        /* the program has its own copy until it opens the terminal */
    free(slave_name);
    REQUIRE(pid > 0);
    t_term *t = calloc(1, sizeof *t);
    t->pid = pid;
    t->fd = master;
    t->status = -1;
    sb_init(&t->raw);
    sb_init(&t->text);
    return t;
}

/* Strips what has come in, holding back an escape sequence that is not complete yet. */
static void strip_new(t_term *t) {
    while (t->done < t->raw.len) {
        const char *p = t->raw.s + t->done, *end = t->raw.s + t->raw.len;
        if (*p == '\r') {
            t->done++;
        } else if (*p == '\x1b') {
            if (p + 1 >= end) return;
            if (p[1] == ']') {                          /* hide only barec's OSC 11 query, not arbitrary OSC */
                static const char query[] = "\x1b]11;?\x1b\\";
                size_t available = (size_t)(end - p), len = sizeof query - 1;
                size_t compare = available < len ? available : len;
                if (!memcmp(p, query, compare)) {
                    if (available < len) return;
                    t->done += len;
                    continue;
                }
            }
            if (p[1] != '[') {                          /* not a CSI: keep it, as the Python driver did */
                sb_addc(&t->text, *p);
                t->done++;
                continue;
            }
            const char *q = p + 2;
            while (q < end && ((*q >= '0' && *q <= '9') || *q == ';' || *q == '?')) q++;
            if (q >= end) return;
            if ((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z')) t->done = (size_t)(q + 1 - t->raw.s);
            else {
                sb_addc(&t->text, *p);
                t->done++;
            }
        } else {
            sb_addc(&t->text, *p);
            t->done++;
        }
    }
}

static bool term_read(t_term *t, double timeout_s) {
    struct pollfd p = {t->fd, POLLIN, 0};
    if (poll(&p, 1, (int)(timeout_s * 1000)) <= 0) return false;
    char buf[65536];
    ssize_t n = read(t->fd, buf, sizeof buf);
    if (n <= 0) return false;                           /* EIO once the program has closed its side */
    sb_add(&t->raw, buf, (size_t)n);
    strip_new(t);
    return true;
}

static char *expect_at(t_term *t, const char *wanted, double timeout_s, bool consume) {
    double deadline = mono_s() + (timeout_s > 0 ? timeout_s : 20);
    const char *at;
    while (!(at = t->text.s ? strstr(t->text.s + t->seen, wanted) : NULL)) {
        double left = deadline - mono_s();
        if (left <= 0) {
            t_fail(__FILE__, __LINE__, "\"%s\" did not appear; the screen since the last match:\n%s\n---", wanted,
                   t->text.s ? t->text.s + t->seen : "");
            t_stop();
        }
        term_read(t, left < 0.2 ? left : 0.2);
    }
    char *before = xstrndup(t->text.s + t->seen, (size_t)(at - t->text.s) - t->seen);
    t->seen = (size_t)(at - t->text.s) + (consume ? strlen(wanted) : 0);
    return before;
}

char *t_expect(t_term *t, const char *wanted, double timeout_s) {
    return expect_at(t, wanted, timeout_s, true);
}

char *t_expect_before(t_term *t, const char *wanted, double timeout_s) {
    return expect_at(t, wanted, timeout_s, false);
}

char *t_expect_raw(t_term *t, const char *wanted, double timeout_s) {
    double deadline = mono_s() + (timeout_s > 0 ? timeout_s : 20);
    const char *at;
    while (!(at = t->raw.s ? strstr(t->raw.s + t->raw_seen, wanted) : NULL)) {
        double left = deadline - mono_s();
        if (left <= 0) {
            t_fail(__FILE__, __LINE__, "raw \"%s\" did not appear; raw output:\n%s\n---", wanted,
                   t->raw.s ? t->raw.s + t->raw_seen : "");
            t_stop();
        }
        term_read(t, left < 0.2 ? left : 0.2);
    }
    char *before = xstrndup(t->raw.s + t->raw_seen, (size_t)(at - t->raw.s) - t->raw_seen);
    t->raw_seen = (size_t)(at - t->raw.s) + strlen(wanted);
    return before;
}

const char *t_term_raw(const t_term *t) {
    return t->raw.s ? t->raw.s : "";
}

int t_term_fd(const t_term *t) {
    return t->fd;
}

pid_t t_term_pid(const t_term *t) {
    return t->pid;
}

void t_send(t_term *t, const char *keys) {
    size_t n = strlen(keys);
    while (n) {
        ssize_t w = write(t->fd, keys, n);
        if (w < 0 && errno == EINTR) continue;
        REQUIRE(w > 0);
        keys += w;
        n -= (size_t)w;
    }
}

void t_line(t_term *t, const char *text) {
    t_send(t, text);
    t_send(t, "\n");
}

const char *t_screen(t_term *t) {
    return t->text.s ? t->text.s : "";
}

int t_term_wait(t_term *t, double timeout_s) {
    double deadline = mono_s() + (timeout_s > 0 ? timeout_s : 20);
    while (mono_s() < deadline) {
        term_read(t, 0.05);
        int status;
        if (waitpid(t->pid, &status, WNOHANG) == t->pid) {
            while (term_read(t, 0.05)) {}
            t->status = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
            return t->status;
        }
    }
    t_fail(__FILE__, __LINE__, "still running; the screen:\n%s\n---", t_screen(t));
    t_stop();
}

void t_term_close(t_term *t) {
    if (t->status < 0) {
        kill(t->pid, SIGKILL);
        waitpid(t->pid, NULL, 0);
    }
    close(t->fd);
    if (strstr(t_screen(t), "Sanitizer") || strstr(t_screen(t), "runtime error:"))
        t_fail(__FILE__, __LINE__, "sanitizer report from barec:\n%s", t_screen(t));
    sb_free(&t->raw);
    sb_free(&t->text);
    free(t);
}

void t_exit_is(const char *file, int line, t_result r, int want) {
    if (r.status == want) return;
    t_fail(file, line, "exit %d, want %d\n--- stdout\n%s\n--- stderr\n%s\n---", r.status, want, r.out, r.err);
    t_stop();
}

const char *t_release(void) {
    static char *folder;
    if (folder) return folder;
    char *base = path_dir(tmp_folder), *lock = path_join(base, "release.lock"), *done = path_join(base, "release.ok");
    folder = path_join(base, "release");
    int fd = open(lock, O_RDWR | O_CREAT, 0600);
    REQUIRE(fd >= 0 && flock(fd, LOCK_EX) == 0);     /* the first test to get here builds; the others wait for it */
    if (!is_file(done)) {
        char *arg = fmt("BUILD=%s", folder);
        t_opts at_root = {.cwd = BAREC_ROOT, .timeout_s = 300};
        t_result r = RUN(&at_root, "make", "-s", arg);
        EXPECT_EXIT(r, 0);
        write_file(done, r.err, strlen(r.err));        /* what the build said, for builds_without_warnings */
        t_result_free(&r);
        free(arg);
    }
    close(fd);
    free(base);
    free(lock);
    free(done);
    return folder;
}

int t_closed_port(void) {
    /* An established connection keeps its port taken while nothing listens there, so a connection is refused on every
       system. A socket that is only bound also keeps the port, but macOS drops what is sent to it without a word. */
    static int port;
    if (port) return port;
    struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t n = sizeof at;
    int listener = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listener >= 0 && client >= 0 && bind(listener, (struct sockaddr *)&at, sizeof at) == 0);
    REQUIRE(getsockname(listener, (struct sockaddr *)&at, &n) == 0 && listen(listener, 1) == 0);
    REQUIRE(connect(client, (struct sockaddr *)&at, sizeof at) == 0);
    REQUIRE(accept(listener, NULL, NULL) >= 0);     /* it and client stay open until the test ends */
    close(listener);
    return port = ntohs(at.sin_port);
}

const char *t_closed_base(void) {
    static char *base;
    if (!base) base = fmt("http://127.0.0.1:%d/v1", t_closed_port());
    return base;
}

void t_stub(const char *dir, const char *name, const char *body) {
    char *path = path_join(dir, name), *text = fmt("#!/bin/sh\n%s\n", body);
    t_write(path, text);
    chmod(path, 0755);
    free(path);
    free(text);
}

void t_sessions(strlist *out) {
    char *root = path_join(home_folder, "sessions");
    strlist names = {0};
    list_dir(root, &names);
    for (size_t i = 0; i < names.n; i++) {
        char *path = path_join(root, names.v[i]);
        if (is_dir(path)) sl_take(out, path);
        else free(path);
    }
    sl_free(&names);
    free(root);
}

char *t_last_session(void) {
    strlist all = {0};
    t_sessions(&all);
    char *last = all.n ? xstrdup(all.v[all.n - 1]) : NULL;
    sl_free(&all);
    return last;
}

char *t_names(const char *dir) {
    strlist names = {0};
    list_dir(dir, &names);
    char *out = sl_join(&names, ", ");
    sl_free(&names);
    return out;
}

const char *t_barec_on_path(void) {
    static char *entry;
    if (!entry) {
        char *dir = path_dir(t_barec_bin());
        const char *path = getenv("PATH");
        entry = fmt("PATH=%s:%s", dir, path ? path : "/usr/bin:/bin");
        free(dir);
    }
    return entry;
}

/* As Python's platform module names the system, which made the recordings. */
static char *os_line(void) {
    struct utsname u;
    uname(&u);
    if (strcmp(u.sysname, "Darwin")) return fmt("%s %s (%s)", u.sysname, u.release, u.machine);
    t_result r = RUN(NULL, "sw_vers", "-productVersion");
    char *version = str_strip(r.out), *line = fmt("macOS %s (%s)", version, u.machine);
    t_result_free(&r);
    free(version);
    return line;
}

char *t_golden(const char *name) {
    char *rel = path_join("tests/golden", name), *path = t_root_path(rel), *text = read_file(path, NULL);
    if (!text) {
        t_fail(__FILE__, __LINE__, "no recording %s", path);
        t_stop();
    }
    char date[16], *os = os_line();
    time_t now = time(NULL);
    strftime(date, sizeof date, "%Y-%m-%d", localtime(&now));
    const char *keys[][2] = {{"@@TMP@@", tmp_folder}, {"@@OS@@", os}, {"@@DATE@@", date}};
    for (size_t i = 0; i < 3; i++) {
        char *next = str_replace(text, keys[i][0], keys[i][1]);
        free(text);
        text = next;
    }
    free(os);
    free(path);
    free(rel);
    return text;
}

cJSON *t_state(const char *session) {
    char *path = path_join(session, "state.json");
    cJSON *state = json_load_file(path);
    free(path);
    return state;
}

char *t_snapshot(const char *dir) {
    strlist names = {0};
    list_dir(dir, &names);
    sb out;
    sb_init(&out);
    for (size_t i = 0; i < names.n; i++) {
        char *path = path_join(dir, names.v[i]);
        size_t n = 0;
        char *bytes = is_file(path) ? read_file(path, &n) : NULL;
        if (bytes) {
            char hex[65];
            sha256_hex(bytes, n, hex);
            sb_addf(&out, "%s %s\n", names.v[i], hex);
        }
        free(bytes);
        free(path);
    }
    sl_free(&names);
    return sb_take(&out);
}

void t_trust(const char *folder, const char *more) {
    cJSON *cfg = more ? J(more) : cJSON_CreateObject(), *projects = cJSON_CreateObject();
    char *real = real_path(folder), *path = path_join(home_folder, "config.json");
    cJSON_AddStringToObject(projects, real ? real : folder, "trusted");
    jset(cfg, "projects", projects);
    char *text = json_dump(cfg, 0);
    t_write(path, text);
    free(text);
    free(path);
    free(real);
    cJSON_Delete(cfg);
}

static char *joined(const cJSON *body, const char *role, bool first_line) {
    strlist out = {0};
    for (const cJSON *m = cJSON_GetObjectItem(body, "messages") ? cJSON_GetObjectItem(body, "messages")->child : NULL;
         m; m = m->next) {
        const char *content = jstr(m, "content");
        if (!content || strcmp(jstr(m, "role") ? jstr(m, "role") : "", role)) continue;
        const char *nl = first_line ? strchr(content, '\n') : NULL;
        sl_take(&out, nl ? xstrndup(content, (size_t)(nl - content)) : xstrdup(content));
    }
    char *text = sl_join(&out, "\n---\n");
    sl_free(&out);
    return text;
}

char *t_user_texts(const cJSON *body) {
    return joined(body, "user", false);
}

char *t_tool_firsts(const cJSON *body) {
    return joined(body, "tool", true);
}

const cJSON *t_message(const cJSON *body, int i) {
    const cJSON *messages = cJSON_GetObjectItem(body, "messages");
    int n = cJSON_GetArraySize(messages);
    return cJSON_GetArrayItem(messages, i < 0 ? n + i : i);
}

const char *t_content(const cJSON *body, int i) {
    return jstr(t_message(body, i), "content");
}

char *t_roles(const cJSON *body) {
    strlist roles = {0};
    for (const cJSON *m = cJSON_GetObjectItem(body, "messages") ? cJSON_GetObjectItem(body, "messages")->child : NULL;
         m; m = m->next)
        sl_add(&roles, jstr(m, "role"));
    char *out = sl_join(&roles, ",");
    sl_free(&roles);
    return out;
}

/* Each match of pattern (POSIX extended) replaced by with, where \\1 is the first group. */
static char *re_replace(const char *text, const char *pattern, const char *with) {
    regex_t re;
    if (regcomp(&re, pattern, REG_EXTENDED) != 0) {
        t_fail(__FILE__, __LINE__, "bad pattern %s", pattern);
        t_stop();
    }
    sb out;
    sb_init(&out);
    regmatch_t m[2];
    const char *at = text;
    while (*at && regexec(&re, at, 2, m, at == text ? 0 : REG_NOTBOL) == 0 && m[0].rm_eo > 0) {
        sb_add(&out, at, (size_t)m[0].rm_so);
        for (const char *w = with; *w; w++) {
            if (w[0] == '\\' && w[1] == '1' && m[1].rm_so >= 0) {
                sb_add(&out, at + m[1].rm_so, (size_t)(m[1].rm_eo - m[1].rm_so));
                w++;
            } else {
                sb_addc(&out, *w);
            }
        }
        at += m[0].rm_eo;
    }
    sb_adds(&out, at);
    regfree(&re);
    return sb_take(&out);
}

char *t_stable(const char *text, const char *root) {
    char *a = root ? str_replace(text, root, "ROOT") : xstrdup(text);
    char *b = re_replace(a, "\\(bash -lc\\) as [^ \t\n]+ in the workdir", "(bash -lc) as USER in the workdir");
    /* the tool's trailer */
    char *c = re_replace(b, "\\[(exit -?[0-9]+|killed \\(timeout\\)), [0-9]+(\\.[0-9]+)?s\\]", "[\\1, 0.0s]");
    char *d = re_replace(c, "[0-9]+\\.[0-9] min elapsed", "0.0 min elapsed");
    free(a);
    free(b);
    free(c);
    return d;
}

cJSON *t_tool_results(const cJSON *body) {
    cJSON *out = cJSON_CreateArray();
    for (const cJSON *m = cJSON_GetObjectItem(body, "messages") ? cJSON_GetObjectItem(body, "messages")->child : NULL;
         m; m = m->next) {
        if (!jstr(m, "role") || strcmp(jstr(m, "role"), "tool") || !jstr(m, "content")) continue;
        char *text = t_stable(jstr(m, "content"), NULL);
        cJSON_AddItemToArray(out, cJSON_CreateString(text));
        free(text);
    }
    return out;
}

cJSON *t_events(const char *out, const char *kind) {
    cJSON *events = cJSON_CreateArray();
    char *copy = xstrdup(out), *save = NULL;
    for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        cJSON *e = cJSON_Parse(line);
        if (!e) {
            t_fail(__FILE__, __LINE__, "not a JSON event: %s", line);
            continue;
        }
        if (!kind || (jstr(e, "kind") && !strcmp(jstr(e, "kind"), kind))) cJSON_AddItemToArray(events, e);
        else cJSON_Delete(e);
    }
    free(copy);
    return events;
}

cJSON *t_transcript(const char *session) {
    char *path = path_join(session, "transcript.json");
    cJSON *data = json_load_file(path);
    free(path);
    REQUIRE(data);
    return cJSON_DetachItemFromObject(data, "items");
}

void t_settings(const char *json) {
    cJSON *v = J(json);
    char *text = json_dump(v, 0), *path = path_join(home_folder, "config.json");
    t_write(path, text);
    free(text);
    free(path);
    cJSON_Delete(v);
}

char *t_make_session(const char *api_base, const char *more) {
    char *h = t_path("session"), *work = t_path("work"), *path = path_join(h, "config.json");
    mkdir_p(work, 0755);
    mkdir_p(h, 0755);
    cJSON *cfg = J("{'model': 'fake', 'bash_timeout_s': 20, 'api_key_env': null}");
    jset_str(cfg, "api_base", api_base);
    jset_str(cfg, "workdir", work);
    cJSON *extra = more ? J(more) : NULL;
    for (const cJSON *x = extra ? extra->child : NULL; x; x = x->next) jset(cfg, x->string, cJSON_Duplicate(x, true));
    char *text = json_dump(cfg, 0);
    t_write(path, text);
    free(text);
    free(path);
    free(work);
    cJSON_Delete(cfg);
    cJSON_Delete(extra);
    return h;
}

int t_agent_run(const char *session, const char *task) {
    char *error = NULL, *state = path_join(session, STATE_FILE);
    if (!is_file(state)) {
        char *path = path_join(session, "config.json");
        cJSON *cfg = json_load_file(path);
        cJSON *id = session_identity(jstr(cfg, "workdir") ? jstr(cfg, "workdir") : ".", false, false);
        state_save(session, id, &error);
        cJSON_Delete(id);
        cJSON_Delete(cfg);
        free(path);
    }
    free(state);
    free(error);
    error = NULL;
    Agent *a = agent_new(session);
    a->with_context = false;
    Outcome out = {0};
    int rc = agent_open(a, &error);
    if (rc == 0) rc = agent_submit(a, task, &out);
    else fprintf(stderr, "barec: %s\n", error);
    free(out.summary);
    free(error);
    agent_free(a);
    return rc;
}

cJSON *t_bash(const char *command) {
    cJSON *entry = cJSON_CreateObject(), *calls = cJSON_AddArrayToObject(entry, "tool_calls");
    cJSON *call = cJSON_CreateArray(), *args = cJSON_CreateObject();
    cJSON_AddItemToArray(call, cJSON_CreateString("bash"));
    cJSON_AddStringToObject(args, "command", command);
    cJSON_AddItemToArray(call, args);
    cJSON_AddItemToArray(calls, call);
    return entry;
}

void t_result_free(t_result *r) {
    free(r->out);
    free(r->err);
    r->out = r->err = NULL;
}

/* ---- the runner ------------------------------------------------------------------------------------------------ */
/* Never the real person's folders, no key from the environment, and no proxy between barec and 127.0.0.1. */
static void isolate(const char *folder) {
    tmp_folder = xstrdup(folder);
    home_folder = path_join(folder, "barec-home");
    char *xdg_config = path_join(folder, "xdg-config-unused"), *xdg_state = path_join(folder, "xdg-state-unused");
    setenv("BAREC_HOME", home_folder, 1);
    setenv("XDG_CONFIG_HOME", xdg_config, 1);        /* in case a test unsets BAREC_HOME */
    setenv("XDG_STATE_HOME", xdg_state, 1);
    unsetenv("BAREC_MEMORY_DIR");                    /* a host's memory dir must not move the tests' */
    unsetenv("BAREC_DISPLAY_DEFAULTS");              /* nor may a host's display defaults change the tests */
    unsetenv("BAREC_AGENTS_FILE");                   /* nor must a host's global instructions enter them */
    unsetenv("BAREC_SKILLS_DIR");                    /* nor may a host's global skills enter them */
    setenv("NO_PROXY", "*", 1);
    setenv("no_proxy", "*", 1);
    unsetenv("OPENAI_API_KEY");
    unsetenv("VISUAL");                              /* it would win over the EDITOR a test sets */
    unsetenv("EDITOR");
    unsetenv("NO_COLOR");                            /* the terminal tests say themselves what the terminal can do */
    unsetenv("COLORTERM");
    unsetenv("COLORFGBG");
    free(xdg_config);
    free(xdg_state);
    if (chdir(folder) != 0) {
        perror(folder);
        _exit(2);
    }
}

/* barec runs commands with `bash -lc`, and what the machine's login files print (NixOS's /etc/bash_logout clears the
   terminal's title) would end up in the tool results. So the first bash on PATH is one that drops the -l: --noprofile
   would still read the logout files. BASH_ENV is the one file a bash that is not a login shell reads. */
static void plain_bash(const char *base) {
    char *bash = which("bash"), *real = bash ? real_path(bash) : NULL;
    if (!real) {
        fprintf(stderr, "the tests need bash on PATH\n");
        exit(2);
    }
    char *dir = path_join(base, "bin"), *path = path_join(dir, "bash"), *old = getenv("PATH");
    char *text = fmt("#!%s\n[ \"$1\" = -lc ] && { shift; set -- -c \"$@\"; }\nexec -a bash '%s' \"$@\"\n", real, real);
    char *with = old ? fmt("%s:%s", dir, old) : fmt("%s:/usr/local/bin:/usr/bin:/bin", dir);
    t_write(path, text);
    chmod(path, 0755);
    setenv("PATH", with, 1);
    unsetenv("BASH_ENV");
    free(bash);
    free(real);
    free(dir);
    free(path);
    free(text);
    free(with);
}

typedef struct {
    pid_t pid;
    size_t index;
    char *log;
} running;

static pid_t start(size_t index, const char *base, char **log) {
    char *folder = fmt("%s/%zu", base, index);
    *log = fmt("%s/%zu.log", base, index);
    mkdir(folder, 0700);
    char *real = real_path(folder);
    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(*log, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        dup2(fd, 1);
        dup2(fd, 2);
        close(fd);
        setvbuf(stdout, NULL, _IONBF, 0);
        signal(SIGPIPE, SIG_IGN);
        alarm(TEST_TIMEOUT_S);
        isolate(real);
        cases[index].fn();
        t_stop();
    }
    free(folder);
    free(real);
    return pid;
}

static void show_log(const char *log) {
    char *text = read_file(log, NULL);
    if (text && *text) fputs(text, stdout);
    free(text);
}

static bool wanted(size_t index, int argc, char **argv, int first) {
    if (first >= argc) return true;
    for (int i = first; i < argc; i++)
        if (strstr(cases[index].name, argv[i])) return true;
    return false;
}

static int by_name(const void *a, const void *b) {
    const t_case *x = a, *y = b;
    int c = strcmp(x->file, y->file);
    return c ? c : strcmp(x->name, y->name);
}

int main(int argc, char **argv) {
    bool verbose = false;
    long jobs = sysconf(_SC_NPROCESSORS_ONLN);
    int first = 1;
    for (; first < argc && argv[first][0] == '-'; first++) {
        if (!strcmp(argv[first], "-v")) verbose = true;
        else if (!strcmp(argv[first], "-j") && first + 1 < argc) jobs = atol(argv[++first]);
        else {
            fprintf(stderr, "usage: %s [-v] [-j N] [NAME...]\n", argv[0]);
            return 64;
        }
    }
    if (jobs < 1) jobs = 1;
    qsort(cases, n_cases, sizeof *cases, by_name);
    t_barec_bin();
    char *pattern = path_join(tmp_dir(), "barec-tests.XXXXXX");
    if (!mkdtemp(pattern)) {
        perror(pattern);
        return 2;
    }
    char *base = real_path(pattern);
    plain_bash(base);
    running *slots = calloc((size_t)jobs, sizeof *slots);
    size_t next = 0, passed = 0, failed = 0, active = 0;
    strlist failures = {0};
    double started = mono_s();
    for (;;) {
        while (active < (size_t)jobs && next < n_cases) {
            size_t i = next++;
            if (!wanted(i, argc, argv, first)) continue;
            for (long s = 0; s < jobs; s++) {
                if (slots[s].pid) continue;
                slots[s].index = i;
                slots[s].pid = start(i, base, &slots[s].log);
                active++;
                break;
            }
        }
        if (!active) break;
        int status;
        pid_t pid = wait(&status);
        if (pid < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (long s = 0; s < jobs; s++) {
            if (slots[s].pid != pid) continue;
            const t_case *c = &cases[slots[s].index];
            bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
            if (ok) {
                passed++;
                if (verbose) printf("ok   %s\n", c->name);
            } else {
                failed++;
                sl_add(&failures, c->name);
                printf("FAIL %s (%s)", c->name, c->file);
                if (WIFSIGNALED(status))
                    printf(": %s", WTERMSIG(status) == SIGALRM ? "timed out" : strsignal(WTERMSIG(status)));
                printf("\n");
                show_log(slots[s].log);
            }
            free(slots[s].log);
            slots[s].pid = 0;
            active--;
        }
    }
    printf("%zu passed, %zu failed in %.1fs\n", passed, failed, mono_s() - started);
    for (size_t i = 0; i < failures.n; i++) printf("  failed: %s\n", failures.v[i]);
    const char *keep = getenv("BAREC_TEST_KEEP");
    if (keep && *keep) printf("test folders kept in %s\n", base);
    else rm_rf(base);
    free(pattern);
    free(base);
    free(slots);
    sl_free(&failures);
    free(cases);
    return failed ? 1 : passed ? 0 : 5;
}
