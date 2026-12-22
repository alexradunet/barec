/* The tests: one runner (tests/t.c) that links barec's own objects, runs each TEST in a forked child with a fresh
   folder, and drives build/barec as a subprocess against fake servers (tests/fake_chat.c). */
#ifndef BAREC_T_H
#define BAREC_T_H

#include "../src/barec.h"

#include <stdlib.h>
#include <string.h>

/* ---- registering and checking ---------------------------------------------------------------------------------- */
typedef void (*t_fn)(void);
void t_register(const char *name, const char *file, t_fn fn);

/* A constructor registers each test, so a new test is written once, where it lives. */
#define TEST(name)                                                                                                    \
    static void name(void);                                                                                           \
    __attribute__((constructor)) static void name##_register(void) { t_register(#name, __FILE__, name); }             \
    static void name(void)

extern int t_failures;
void t_fail(const char *file, int line, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
/* Ends the test now: it runs in a child of its own, so nothing is left half done for the next one. */
_Noreturn void t_stop(void);

#define EXPECT(cond)                                                                                                  \
    do {                                                                                                              \
        if (!(cond)) t_fail(__FILE__, __LINE__, "%s", #cond);                                                         \
    } while (0)
#define REQUIRE(cond)                                                                                                 \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            t_fail(__FILE__, __LINE__, "%s", #cond);                                                                  \
            t_stop();                                                                                                 \
        }                                                                                                             \
    } while (0)
#define EXPECT_STR_EQ(got, want) t_str_eq(__FILE__, __LINE__, (got), (want))
#define EXPECT_CONTAINS(hay, needle) t_contains(__FILE__, __LINE__, (hay), (needle), true)
#define EXPECT_LACKS(hay, needle) t_contains(__FILE__, __LINE__, (hay), (needle), false)
#define EXPECT_INT_EQ(got, want) t_int_eq(__FILE__, __LINE__, #got, (long long)(got), (long long)(want))
/* got is a cJSON value; want is JSON text in J() notation. */
#define EXPECT_JSON_EQ(got, want) t_json_eq(__FILE__, __LINE__, (got), (want))

bool t_str_eq(const char *file, int line, const char *got, const char *want);
bool t_contains(const char *file, int line, const char *hay, const char *needle, bool wanted);
bool t_int_eq(const char *file, int line, const char *what, long long got, long long want);
bool t_json_eq(const char *file, int line, const cJSON *got, const char *want);

/* ---- where a test runs ----------------------------------------------------------------------------------------- */
const char *t_root(void);           /* the repository */
const char *t_tmp(void);            /* this test's own folder (real path); the working directory when it starts */
const char *t_home(void);           /* $BAREC_HOME: <tmp>/barec-home, not created */
char *t_path(const char *rel);      /* <tmp>/rel */
char *t_root_path(const char *rel); /* <repository>/rel */
/* Writes text to path, making its folders. */
void t_write(const char *path, const char *text);
char *t_read(const char *path);     /* the whole file, or NULL */

/* JSON in tests, with ' for " so it reads as JSON: J("{'a': [1, 'x']}"). \' is a quote that stays. Never NULL. */
cJSON *J(const char *text);
char *t_dump(const cJSON *v);       /* compact, for messages */

/* ---- running barec ---------------------------------------------------------------------------------------------- */
typedef struct {
    const char *cwd;                /* NULL: t_tmp() */
    const char *input;              /* stdin; NULL: none (/dev/null) */
    size_t input_len;               /* 0: strlen(input) */
    const char *const *env;         /* "NAME=VALUE" to set, "NAME" to unset; NULL-terminated */
    bool clean_env;                 /* start from an empty environment instead of the test's */
    double timeout_s;               /* 0: 60 */
    const char *out_path;           /* stdout goes to this file (opened for writing, not truncated), not to out */
} t_opts;

typedef struct {
    int status;                     /* exit status; 128 + signal when killed */
    char *out, *err;
    size_t out_len;
} t_result;

/* Runs the barec under test with args (NULL-terminated) and waits for it. A sanitizer report on stderr fails the test
   whatever the status. Use BAREC(...) and BAREC_IN(opts, ...). */
t_result t_barec(const t_opts *opts, const char *const *args);
#define BAREC(...) t_barec(NULL, (const char *const[]){__VA_ARGS__, NULL})
#define BAREC_IN(opts, ...) t_barec((opts), (const char *const[]){__VA_ARGS__, NULL})
const char *t_barec_bin(void);
void t_result_free(t_result *r);
/* Fails (and stops) the test unless r ended with status; shows its output. */
#define EXPECT_EXIT(r, want) t_exit_is(__FILE__, __LINE__, (r), (want))
void t_exit_is(const char *file, int line, t_result r, int want);

/* barec in the background, with its output collected by t_wait. Input is written while t_wait waits. */
typedef struct t_proc t_proc;
t_proc *t_barec_start(const t_opts *opts, const char *const *args);
#define BAREC_START(opts, ...) t_barec_start((opts), (const char *const[]){__VA_ARGS__, NULL})
t_proc *t_start(const t_opts *opts, const char *const *argv);
t_result t_wait(t_proc *p);
pid_t t_pid(const t_proc *p);
/* Reads p's stdout until a line holding wanted comes; that line (malloc'd). What was read stays for t_wait. */
char *t_read_line_with(t_proc *p, const char *wanted, double timeout_s);

/* barec on a pseudo-terminal, as a person has it (TERM=dumb, 200x50): t_expect waits for text to appear on screen,
   escape sequences and carriage returns left out, and returns what came before it (malloc'd); t_send types. */
typedef struct t_term t_term;
t_term *t_term_start(const t_opts *opts, const char *const *args);
#define TERM_START(opts, ...) t_term_start((opts), (const char *const[]){__VA_ARGS__, NULL})
#define TERM_START0(opts) t_term_start((opts), (const char *const[]){NULL})
char *t_expect(t_term *t, const char *wanted, double timeout_s);   /* 0: 20 seconds */
/* The same, but stops in front of wanted: it is still there for the next t_expect. */
char *t_expect_before(t_term *t, const char *wanted, double timeout_s);
char *t_expect_raw(t_term *t, const char *wanted, double timeout_s);       /* before escape sequences are stripped */
const char *t_term_raw(const t_term *t);                                  /* including escape sequences */
int t_term_fd(const t_term *t);                                    /* the terminal's own side, for termios */
pid_t t_term_pid(const t_term *t);
void t_send(t_term *t, const char *keys);
void t_line(t_term *t, const char *text);
const char *t_screen(t_term *t);                                   /* everything shown so far */
int t_term_wait(t_term *t, double timeout_s);                      /* reads until it ends; its exit status */
void t_term_close(t_term *t);                                      /* kills it if still running */

/* Any command, for the few tests that are not about barec itself (make, git). */
t_result t_run(const t_opts *opts, const char *const *argv);
#define RUN(opts, ...) t_run((opts), (const char *const[]){__VA_ARGS__, NULL})
/* A release build (plain `make`) apart from the test build, made once per run and shared by the tests: its folder. */
const char *t_release(void);
/* A port of 127.0.0.1 where a connection is refused for as long as the test runs, and http://127.0.0.1:PORT/v1. */
int t_closed_port(void);
const char *t_closed_base(void);
/* An executable shell script dir/name running body. */
void t_stub(const char *dir, const char *name, const char *body);

/* ---- what barec leaves behind ----------------------------------------------------------------------------------- */
void t_sessions(strlist *out);      /* the session folders under $BAREC_HOME/sessions, sorted, as full paths */
char *t_last_session(void);         /* the newest of them (they sort by time), or NULL */
char *t_names(const char *dir);     /* the names in dir, sorted, joined by ", " */
cJSON *t_state(const char *session);   /* its state.json, or NULL */
/* Every file in dir with a hash of its bytes, one per line: equal snapshots mean nothing in dir changed. */
char *t_snapshot(const char *dir);
/* Writes $BAREC_HOME/config.json trusting folder, with more (J() text of an object, or NULL) merged in. */
void t_trust(const char *folder, const char *more);
/* A file in tests/golden with this run's folder, system and date put where the recording had @@TMP@@, @@OS@@ and
   @@DATE@@. */
char *t_golden(const char *name);
/* "PATH=<folder of the barec under test>:$PATH", for runs where the model calls `barec` by name. */
const char *t_barec_on_path(void);

/* ---- what the model was sent ----------------------------------------------------------------------------------- */
/* Message i of a request body (negative: from the end), its "content" when a string, and the roles joined by ",". */
const cJSON *t_message(const cJSON *body, int i);
const char *t_content(const cJSON *body, int i);
char *t_roles(const cJSON *body);
/* The contents of the user messages, and the first lines of the tool results, joined by "\n---\n". */
char *t_user_texts(const cJSON *body);
char *t_tool_firsts(const cJSON *body);
/* A script entry: one bash tool call running command. */
cJSON *t_bash(const char *command);
/* The tool results of a request, each with what differs between runs taken out (t_stable): a JSON array. */
cJSON *t_tool_results(const cJSON *body);

/* ---- recordings and runs without the command line -------------------------------------------------------------- */
/* Text without what differs from one run to the next: root (when not NULL) becomes ROOT, the user running the
   commands USER, and the time a command or the turn took 0.0. */
char *t_stable(const char *text, const char *root);
/* The events of a --json run, those of one kind when kind is not NULL: a JSON array. */
cJSON *t_events(const char *out, const char *kind);
cJSON *t_transcript(const char *session);      /* its items */
void t_settings(const char *json);              /* writes $BAREC_HOME/config.json from J() text */
#define TASK "Create hello.txt containing hello.\n"
/* A session folder <tmp>/session that has only its config.json: api_base, model "fake", workdir <tmp>/work,
   bash_timeout_s 20 and no key, with more (J() text of an object, or NULL) merged in. */
char *t_make_session(const char *api_base, const char *more);
/* Runs one message on a session folder in this process, as barec does, without the context block: the recordings
   hold the task as given. Returns the exit status barec would. */
int t_agent_run(const char *session, const char *task);

/* ---- the fake model service (fake_chat.c) ---------------------------------------------------------------------- */
/* A scripted OpenAI-compatible server on 127.0.0.1, also a local llama.cpp server: GET <base>/models and GET /props.
   Script entries are JSON (J() notation), one per POST in order:
     {'content': s, 'tool_calls': [[name, args, extra?]], 'reasoning': s, 'reasoning_details': [...], 'finish': s}
                                       streamed; args an object, or a string sent as it is
     {'json': {...same...}}            one non-streamed answer
     {'error': status, 'payload': {...}, 'headers': {...}}
     {'cut': [chunk, ...]}             a stream that breaks off: no finish_reason, no [DONE]
   Past the end, each answer is the text "script exhausted". */
typedef struct fake_chat fake_chat;
typedef cJSON *(*fake_fn)(int k, const cJSON *body, void *ctx);   /* a script entry made per request; given away */

fake_chat *fake_start(const char *const *script);                  /* NULL-terminated */
#define FAKE(...) fake_start((const char *const[]){__VA_ARGS__, NULL})
#define FAKE_EMPTY() fake_start((const char *const[]){NULL})
void fake_stop(fake_chat *f);
void fake_on(fake_chat *f, int k, fake_fn fn, void *ctx);          /* entry k comes from fn */
void fake_usage(fake_chat *f, const char *usage);                  /* J() text, replacing the default */
void fake_models(fake_chat *f, const char *shape, const char *const *ids);  /* "data", "models" or "list" */
void fake_n_ctx(fake_chat *f, int n_ctx);                          /* 0: no /props */
const char *fake_url(fake_chat *f);                                /* http://127.0.0.1:PORT */
const char *fake_base(fake_chat *f);                               /* ...:PORT/v1 */
int fake_count(fake_chat *f);                                      /* POSTs received so far */
void fake_wait(fake_chat *f, int n, double timeout_s);             /* until n POSTs came; fails the test after */
/* What arrived, in order. Owned by the server: valid until fake_stop. */
const cJSON *fake_request(fake_chat *f, int k);                    /* POST body k */
const cJSON *fake_headers(fake_chat *f, int k);                    /* its headers, names lowercased */
const char *fake_post_path(fake_chat *f, int k);
const strlist *fake_gets(fake_chat *f);                            /* GET paths */

#endif
