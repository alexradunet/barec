/* Command line entry point. */
#include "barec.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* All of standard input; *len (may be NULL) gets its size, as the text may hold NUL bytes. */
static char *read_stdin(size_t *len) {
    sb in;
    sb_init(&in);
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, stdin)) > 0) sb_add(&in, buf, n);
    if (len) *len = in.len;
    return sb_take(&in);
}

static void on_sigint(int sig) {
    (void)sig;
    g_cancel = 1;
}

/* Ctrl-C stops the turn at the next place that looks: a blocked read returns instead of being restarted. */
void install_sigint(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

/* ---- headless -------------------------------------------------------------------------------------------------- */
static const char UNTRUSTED_HEADLESS[] =
    "This folder is not trusted, so its AGENTS.md and project skills are left out. To load them, "
    "run `barec` here once and trust the folder.";
#define JSON_SCHEMA 3   /* of the events `-p --json` prints; raised when one changes its meaning or loses a field */

/* `--json`: one line per event the agent reports, the same events the terminal renderer draws. Streamed pieces are
   left out: the whole reply follows as an "assistant" event. */
typedef struct {
    FILE *out;
    bool failed;                    /* a line could not be written: the run must not end as a success */
} JsonOut;

static void json_event(void *ctx, const char *kind, const cJSON *data) {
    JsonOut *j = ctx;
    if (!strcmp(kind, "text") || !strcmp(kind, "reasoning") || !strcmp(kind, "stream_end")) return;
    cJSON *line = cJSON_CreateObject();
    cJSON_AddStringToObject(line, "kind", kind);
    const cJSON *f;
    cJSON_ArrayForEach(f, data) cJSON_AddItemToObject(line, f->string, cJSON_Duplicate(f, true));
    char *text = json_dump(line, 0);
    if (fprintf(j->out, "%s\n", text) < 0 || fflush(j->out) != 0) j->failed = true;
    free(text);
    cJSON_Delete(line);
}

/* Run one message in a session without the interface: the task of a new session, or the next message of an earlier
   one (overrides: the settings given for this run). *answer is malloc'd. */
static int run_headless(const char *dir, bool as_json, bool resumed, const char *text, const cJSON *overrides,
                        const DisplayConfig *display, char **answer) {
    *answer = NULL;
    Agent *a = agent_new(dir);
    a->log_to_stderr = false;
    char *error = NULL;
    int rc = agent_open(a, &error);
    if (rc != 0) {                  /* nothing ran, so there is no result to report */
        fprintf(stderr, "barec: %s\n", error);
        free(error);
        agent_free(a);
        return rc;
    }
    const cJSON *f;
    cJSON_ArrayForEach(f, overrides) jset(a->cfg, f->string, cJSON_Duplicate(f, true));
    Renderer renderer;
    render_init(&renderer, stderr, display);
    renderer.show_thinking = jget_truthy(a->cfg, "show_thinking");
    JsonOut json = {stdout, false};
    /* `--json` prints the events on stdout, and nothing is drawn on stderr */
    a->observer = as_json ? json_event : render_event;
    a->observer_ctx = as_json ? (void *)&json : (void *)&renderer;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "schema", JSON_SCHEMA);
    cJSON_AddStringToObject(o, "id", path_base(dir));
    cJSON_AddStringToObject(o, "path", dir);
    cJSON_AddStringToObject(o, "version", BAREC_VERSION);
    cJSON_AddBoolToObject(o, "resumed", resumed);
    agent_observe(a, "session", o);
    Outcome out;
    rc = agent_submit(a, text, &out);
    render_close_line(&renderer);
    /* `result` ends every run that started, an interrupted one too */
    o = cJSON_CreateObject();
    cJSON *usage = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "status", out.status);
    jset_str(o, "summary", out.summary);
    cJSON_AddStringToObject(o, "session", dir);
    cJSON_AddItemToObject(o, "model", cJSON_Duplicate(jobj(a->cfg, "model"), true));
    static const char *const keys[] = {"model_calls", "tool_calls", "input_tokens", "cached_tokens", "output_tokens",
                                       NULL};
    for (int i = 0; keys[i]; i++) cJSON_AddItemToObject(usage, keys[i], cJSON_Duplicate(jobj(a->meta, keys[i]), true));
    cJSON_AddItemToObject(o, "usage", usage);
    agent_observe(a, "result", o);
    if (json.failed) {
        fprintf(stderr, "barec: the JSON events could not be written to standard output: %s\n", strerror(errno));
        if (rc == EXIT_DONE) rc = EXIT_ERROR;
    }
    if (!as_json) {
        char *line = status_text(a), *whole = fmt("%s \xc2\xb7 %s \xc2\xb7 session %s", line, out.status, dir);
        render_dim(&renderer, whole);
        free(whole);
        free(line);
        *answer = out.summary;
    } else {
        free(out.summary);
    }
    agent_free(a);
    return rc;
}

/* Headless: one task, activity on stderr, the model's final reply on stdout. With cont or resume the task is the
   next message of an earlier session; `-` reads the task from standard input. */
static int run_print(const char *given, const char *cwd, cJSON *overrides, bool as_json, bool cont,
                     const char *resume, bool fork, const DisplayConfig *display) {
    char *bare = str_strip(given), *task = !strcmp(bare, "-") ? read_stdin(NULL) : xstrdup(given);
    free(bare);
    char *trimmed = str_strip(task);
    free(task);
    task = trimmed;
    if (!*task) {
        fputs("No task: give it after -p, or use `-p -` and write it to standard input.\n", stderr);
        free(task);
        return EXIT_USAGE;
    }
    char *d;
    if (session_pick(cwd, false, cont, resume, " (see `barec sessions --all`)", &d)) {
        free(task);
        return EXIT_USAGE;
    }
    if (d && (fork || session_foreign(d))) {        /* another machine's session goes on in a copy of this one's */
        char *error = NULL;
        int code = 0;
        char *copy = fork ? session_fork(d, -1, &error, &code) : session_adopt(d, &error, &code);
        if (!copy) {                /* going on would quietly start a new session instead of the copy asked for */
            fprintf(stderr, "Could not %s session %s: %s.\n", fork ? "fork" : "copy", path_base(d), error);
            free(error);
            free(d);
            free(task);
            return code;
        }
        free(d);
        d = copy;
    }
    int rc;
    char *summary = NULL;
    if (d) {
        strlist flags = {0};
        drop_fixed_overrides(overrides, &flags);
        if (flags.n) {
            char *joined = sl_join(&flags, ", ");
            fprintf(stderr, "Ignored for a resumed session: %s.\n", joined);
            free(joined);
        }
        sl_free(&flags);
        rc = run_headless(d, as_json, true, task, overrides, display, &summary);
    } else {
        bool trusted = trust_level(cwd) == 1;
        /* Nobody is asked here, so without this line the project's instructions would just quietly be missing. */
        if (!trusted && project_files_present(cwd)) fprintf(stderr, "%s\n", UNTRUSTED_HEADLESS);
        char *error = NULL;
        d = session_create(cwd, false, overrides, true, &error);
        if (!d) {
            fprintf(stderr, "barec: %s\n", error);
            free(error);
            free(task);
            return EXIT_ERROR;
        }
        char *text = fmt("%s\n", task);           /* a task ends its line, as it was always sent */
        rc = run_headless(d, as_json, false, text, NULL, display, &summary);
        free(text);
    }
    /* the answer is what stdout is for: `x=$(barec -p ...)` must not take an error for one. A pipe or a file gets the
       model's bytes as they are; an error, or an answer shown on a terminal, is read by a person, so what the model
       or a server put in it does not drive the terminal */
    if (summary && *summary) {
        FILE *to = rc == 0 ? stdout : stderr;
        if (rc != 0 || isatty(fileno(stdout))) {
            char *clean = strip_controls(summary);
            free(summary);
            summary = clean;
        }
        if ((fprintf(to, "%s\n", summary) < 0 || fflush(to) != 0) && rc == 0) {
            fprintf(stderr, "barec: the answer could not be written to standard output: %s\n", strerror(errno));
            rc = EXIT_ERROR;
        }
    }
    free(summary);
    free(d);
    free(task);
    return rc;
}

/* ---- command line ---------------------------------------------------------------------------------------------- */
static const char USAGE[] =
    "usage: barec [-p TASK] [--json] [-c] [--resume SESSION] [--fork] [--model MODEL] [--api-base URL]\n"
    "                [--api-key-env NAME] [--effort LEVEL] [MESSAGE | COMMAND ...]\n"
    "\n"
    "An agent harness that leaves the decisions to the model. Run without a command for an interactive session in\n"
    "the current directory.\n"
    "\n"
    "  -p, --print TASK     run TASK without the interactive UI; activity goes to stderr, the final summary to\n"
    "                       stdout. `-p -` reads TASK from standard input\n"
    "  --json               with -p: print one JSON event per line on stdout\n"
    "  -c, --continue       continue the most recent session in this directory (with -p: TASK is its next message)\n"
    "  --resume SESSION     resume a session by ID (prefix)\n"
    "  --fork               with --resume or -c: go on in a copy of the session, leaving it as it was\n"
    "  --model MODEL        model for this session\n"
    "  --api-base URL       address of the OpenAI-compatible server, with its /v1\n"
    "  --api-key-env NAME   environment variable that holds the API key, when the server wants one\n"
    "  --effort LEVEL       reasoning effort of each request (none, low, medium, high, ...; unset: none sent)\n"
    "  --version            print the version\n";

static int usage_error(const char *message, const char *arg) {
    fprintf(stderr, "barec: %s%s%s\n%s", message, arg ? " " : "", arg ? arg : "", USAGE);
    command_usage(stderr);
    return EXIT_USAGE;
}

int main(int argc, char **argv) {
    /* A parent that ignores SIGCHLD passes that on, and then the kernel reaps our commands and their exit statuses
       are lost (ECHILD); on macOS it does not, so the same run would differ by platform. */
    signal(SIGCHLD, SIG_DFL);
    /* Without a seed every process draws the same retry jitter, so parallel runs would retry in step. */
    srand((unsigned)time(NULL) ^ ((unsigned)getpid() << 16));
    const char *task = NULL, *resume = NULL, *first = NULL;
    bool as_json = false, cont = false, fork = false;
    cJSON *overrides = cJSON_CreateObject();
    int i = 1;
    for (; i < argc; i++) {
        const char *arg = argv[i];
        int taken = take_flag(overrides, argc, argv, &i);
        if (taken < 0) {
            cJSON_Delete(overrides);
            return usage_error("expected one argument after", arg);
        } else if (taken > 0) {
            continue;
        } else if (!strcmp(arg, "--version")) {
            puts("barec " BAREC_VERSION);
            cJSON_Delete(overrides);
            return 0;
        } else if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            fputs(USAGE, stdout);
            command_usage(stdout);
            cJSON_Delete(overrides);
            return 0;
        } else if (!strcmp(arg, "-p") || !strcmp(arg, "--print")) {
            if (++i >= argc) {
                cJSON_Delete(overrides);
                return usage_error("argument -p/--print: expected one argument", NULL);
            }
            task = argv[i];
        } else if (!strcmp(arg, "--json")) {
            as_json = true;
        } else if (!strcmp(arg, "-c") || !strcmp(arg, "--continue")) {
            cont = true;
        } else if (!strcmp(arg, "--fork")) {
            fork = true;
        } else if (!strcmp(arg, "--resume")) {
            if (++i >= argc || argv[i][0] == '-') {
                cJSON_Delete(overrides);
                return usage_error("argument --resume: expected a session ID (-c continues the latest)", NULL);
            }
            resume = argv[i];
        } else if (!strcmp(arg, "--")) {
            i++;
            break;
        } else if (arg[0] == '-' && arg[1]) {
            cJSON_Delete(overrides);
            return usage_error("unrecognized arguments:", arg);
        } else {
            break;
        }
    }
    /* a flag without the mode it modifies would otherwise be ignored without a word */
    const char *alone = as_json && !task ? "--json needs -p" : fork && !cont && !resume ? "--fork needs -c or --resume"
                        : NULL;
    if (alone) {
        cJSON_Delete(overrides);
        return usage_error(alone, NULL);
    }
    char *error = NULL;
    cJSON *settings = read_settings(&error);
    if (!settings) {                    /* going on would mean the defaults, and writing over the file */
        fprintf(stderr, "%s\n", error);
        free(error);
        cJSON_Delete(overrides);
        return EXIT_ERROR;
    }
    free(error);
    error = NULL;
    if (vault_check(settings, &error) != 0) {
        fprintf(stderr, "%s\n", error);
        free(error);
        cJSON_Delete(settings);
        cJSON_Delete(overrides);
        return EXIT_ERROR;
    }
    DisplayConfig display;
    if (display_config_load(&display, settings, &error) != 0) {
        fprintf(stderr, "%s\n", error ? error : "invalid display settings");
        free(error);
        cJSON_Delete(settings);
        cJSON_Delete(overrides);
        return EXIT_ERROR;
    }
    cJSON_Delete(settings);
    int rc;
    if (i < argc && is_command(argv[i])) {
        rc = run_command(argc - i, argv + i, overrides);
    } else {
        if (i < argc) first = argv[i++];
        char here[PATH_MAX];
        const char *cwd = getcwd(here, sizeof here) ? here : ".";
        install_sigint();
        if (i < argc) rc = usage_error("unrecognized arguments:", argv[i]);
        else if (first && task)
            rc = usage_error("give the task once: after -p, or as a first message without -p", NULL);
        else if (task) rc = run_print(task, cwd, overrides, as_json, cont, resume, fork, &display);
        else rc = run_interactive(cwd, first, overrides, cont, resume, fork, &display);
    }
    display_config_free(&display);
    cJSON_Delete(overrides);
    return rc;
}
