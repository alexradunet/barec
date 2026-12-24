/* The subcommands of the command line. */
#include "barec.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *here(char *buf, size_t n) {
    return getcwd(buf, n) ? buf : ".";
}

/* The subcommand's own line of the table, for the usage after a bad argument. */
static int usage(const char *name);

/* A whole non-negative number, or false: "5x" or "" is a usage error, not 5 or 0. */
static bool number(const char *text, int *out) {
    char *end = NULL;
    long v = strtol(text, &end, 10);
    if (end == text || *end || v < 0 || v > 1000000000) return false;
    *out = (int)v;
    return true;
}

/* ---- models ---------------------------------------------------------------------------------------------------- */
/* The address and key a new session here would use. */
static cJSON *connection(const cJSON *overrides) {
    cJSON *settings = load_settings(), *c = default_config();
    for (const Setting *s = SETTINGS; s->key; s++) {
        if (!s->flag) continue;
        const cJSON *v = jobj(overrides, s->key) ? jobj(overrides, s->key) : jobj(settings, s->key);
        if (v) jset(c, s->key, cJSON_Duplicate(v, true));
        else if (!strcmp(s->key, "model")) jset(c, "model", cJSON_CreateNull());
    }
    cJSON_Delete(settings);
    return c;
}

static int cli_models(int argc, char **argv, const cJSON *overrides) {
    (void)argv;
    if (argc > 1) return usage("models");
    cJSON *cfg = connection(overrides);
    strlist ids = {0};
    char *error = NULL;
    int rc = 0;
    if (!jget_truthy(cfg, "api_base")) {
        fprintf(stderr, "barec: %s\n", NO_SERVER);
        cJSON_Delete(cfg);
        return EXIT_ERROR;
    }
    char *key = config_api_key(cfg, &error);
    if (error || !fetch_models(jstr(cfg, "api_base"), key, 10, &ids, &error)) {
        fprintf(stderr, "Could not list the models at %s: %s\n", jstr(cfg, "api_base"), error ? error : "no answer");
        rc = 1;
    } else {
        /* ids come from the server: a script gets them as sent, a terminal without their escape sequences */
        for (size_t i = 0; i < ids.n; i++) {
            char *shown = isatty(1) ? strip_controls(ids.v[i]) : xstrdup(ids.v[i]);
            puts(shown);
            free(shown);
        }
        if (!ids.n) fputs("The server lists no models.\n", stderr);
    }
    free(key);
    free(error);
    sl_free(&ids);
    cJSON_Delete(cfg);
    return rc;
}

/* ---- sessions -------------------------------------------------------------------------------------------------- */
static int cli_sessions(int argc, char **argv, const cJSON *overrides) {
    (void)overrides;
    const char *action = "list", *id = NULL;
    bool all = false, yes = false;
    int limit = 30, words = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--all")) all = true;
        else if (!strcmp(a, "-y") || !strcmp(a, "--yes")) yes = true;
        else if (!strcmp(a, "--limit") && i + 1 < argc && number(argv[i + 1], &limit)) i++;
        else if (a[0] != '-' && words == 0 && (!strcmp(a, "list") || !strcmp(a, "rm"))) {
            action = a;
            words++;
        } else if (a[0] != '-' && words == 1) {
            id = a;
            words++;
        } else {
            return usage("sessions");
        }
    }
    if (!strcmp(action, "list")) {
        char buf[PATH_MAX];
        size_t n = 0;
        SessionInfo *rows = session_list(all ? NULL : here(buf, sizeof buf), false, &n);
        for (size_t i = 0; i < n && (int)i < limit; i++) {
            char when[32];
            time_t t = (time_t)rows[i].updated;
            struct tm tm = {0};
            localtime_r(&t, &tm);
            strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
            /* a title is the first words of a message, which may hold anything */
            char *clean = strip_controls(*rows[i].title ? rows[i].title : "(untitled)"), *title = utf8_clip(clean, 60);
            char *host = strip_controls(rows[i].host);  /* the folder of the machine it is from, synced from anywhere */
            free(clean);
            printf("%s  %s  %4lld calls  %6.2fM in  %s%s%s%s%s%s\n", rows[i].id, when, rows[i].model_calls,
                   (double)rows[i].input_tokens / 1e6, title, *host ? "  (" : "", host, *host ? ")" : "",
                   all ? "  " : "", all ? rows[i].cwd : "");
            free(host);
            free(title);
        }
        if (!n) puts(all ? "No sessions yet." : "No sessions here yet.");
        session_list_free(rows, n);
        return 0;
    }
    if (!id) return usage("sessions");
    char *d = session_find(id);
    if (!d) {
        fprintf(stderr, "No single session matches '%s' (see `barec sessions`).\n", id);
        return 1;
    }
    if (session_foreign(d)) {       /* the deletion would reach that machine, where the session may be open */
        char *parent = path_dir(d), *host = strip_controls(path_base(parent));
        fprintf(stderr, "Session %s is %s's: delete it there. This machine changes only its own sessions.\n",
                path_base(d), host);
        free(host);
        free(parent);
        free(d);
        return 1;
    }
    int rc = 0;
    /* held while deleting, so that no barec opens it meanwhile; a folder without a lock file has none to hold */
    char *lock = path_join(d, LOCK_FILE), *error = NULL;
    int fd = -1;
    if (is_file(lock) && (rc = session_lock(d, &fd, &error)) != 0) {
        fprintf(stderr, "%s\n", error);
        free(error);
    } else {
        SessionInfo info;
        bool known = session_info(d, &info);
        if (!yes) {
            printf("Delete session %s (%s)? [y/N] ", path_base(d), known && *info.title ? info.title : "untitled");
            fflush(stdout);
            char answer[16] = "";
            if (!fgets(answer, sizeof answer, stdin)) {     /* a script without -y, or Ctrl-D */
                putchar('\n');
                fputs("Nothing was deleted: there was no answer. -y deletes without asking.\n", stderr);
                rc = 1;
            } else if (answer[0] != 'y' && answer[0] != 'Y') {
                rc = 1;
            }
        }
        if (known) session_info_free(&info);
        if (rc == 0) {
            char *name = xstrdup(path_base(d));
            if (rm_rf(d) != 0) {
                fprintf(stderr, "Could not delete all of %s: %s\n", d, strerror(errno));
                rc = 1;
            } else {
                printf("Deleted %s\n", name);
            }
            free(name);
        }
        session_unlock(&fd);
    }
    free(lock);
    free(d);
    return rc;
}

/* ---- skills ---------------------------------------------------------------------------------------------------- */
static int cli_skills(int argc, char **argv, const cJSON *overrides) {
    (void)argv;
    (void)overrides;
    if (argc > 1) return usage("skills");
    char buf[PATH_MAX];
    const char *cwd = here(buf, sizeof buf);
    bool trusted = trust_level(cwd) == 1;
    size_t n = 0;
    Skill *found = skills_find(cwd, trusted, &n);
    bool own = false;
    for (size_t i = 0; i < n; i++) {
        char *clean = strip_controls(found[i].description), *about = utf8_clip(clean, 100);
        char *name = strip_controls(found[i].name);
        free(clean);
        printf("%s  %s%s\n    %s\n", name, about, found[i].builtin ? " (built in)" : "", found[i].path);
        free(name);
        free(about);
        own = own || !found[i].builtin;
    }
    if (!own) {
        puts("No skills of your own. A skill is a directory with a SKILL.md that opens with `name:` and "
             "`description:`, in:");
        strlist dirs = {0};
        skill_dirs(cwd, trusted, &dirs);
        for (size_t i = 0; i < dirs.n; i++) printf("  %s\n", dirs.v[i]);
        sl_free(&dirs);
    }
    if (!trusted) puts("This folder is not trusted, so its own skills are left out.");
    skills_free(found, n);
    return 0;
}

/* ---- fold ------------------------------------------------------------------------------------------------------ */
/* Replace turns 1..N of a transcript with one summary message, for the context skill. The cut is right after turn
   N's status line, so that no tool result loses the call it answers. The model runs it through bash while its session
   is open: it edits the file and nothing else, and the session takes the edit up as any other. */
static int cli_fold(int argc, char **argv, const cJSON *overrides) {
    (void)overrides;
    int turn = 0;
    if (argc != 4 || !number(argv[2], &turn)) return usage("fold");
    const char *path = argv[1], *from = strcmp(argv[3], "-") ? argv[3] : "/dev/stdin";
    size_t len = 0;
    char *raw = read_file(path, &len), *text = read_file(from, NULL), *summary = text ? str_strip(text) : NULL;
    char *mark = fmt("[harness] turn %d |", turn), *why = NULL, *bad = NULL;
    cJSON *items = raw ? transcript_parse(raw, len, &bad) : NULL;
    int cut = -1, n = cJSON_GetArraySize(items);
    for (int i = 1; i < n; i++) {
        const cJSON *it = cJSON_GetArrayItem(items, i);
        const char *role = jstr(it, "role"), *content = jstr(it, "content");
        if (role && content && !strcmp(role, "user") && starts_with(content, mark)) cut = i;
    }
    if (!raw) why = fmt("cannot read %s", path);
    else if (!items) why = fmt("%s is not a transcript (%s)", path, bad);
    else if (!n) why = fmt("%s has no items", path);
    else if (cut < 0)
        why = fmt("no status line for turn %d in %s; fold cuts at it, so it needs status_line on in the session's "
                  "config.json", turn, path);
    else if (!summary || !*summary) why = fmt("the summary (%s) is empty", argv[3]);
    if (!why) {
        for (int i = cut; i >= 1; i--) cJSON_DeleteItemFromArray(items, i);
        char *body = fmt("[summary of turns 1-%d]\n%s", turn, summary);
        cJSON *note = cJSON_CreateObject();
        cJSON_AddStringToObject(note, "role", "user");
        cJSON_AddStringToObject(note, "content", body);
        cJSON_InsertItemInArray(items, 1, note);
        free(body);
        cJSON *data = cJSON_CreateObject();
        cJSON_AddItemReferenceToObject(data, "items", items);
        if (json_save(path, data, JF_INDENT) != 0) why = fmt("cannot write %s: %s", path, strerror(errno));
        else printf("fold: %d -> %d items\n", n, cJSON_GetArraySize(items));
        cJSON_Delete(data);
    }
    int rc = why ? 1 : 0;
    if (why) fprintf(stderr, "barec fold: %s\n", why);
    free(why);
    free(bad);
    free(mark);
    cJSON_Delete(items);
    free(summary);
    free(text);
    free(raw);
    return rc;
}

/* THE subcommand table: dispatch, `barec --help` and the usage after a bad argument all come from it. */
typedef struct {
    const char *name;
    int (*run)(int argc, char **argv, const cJSON *overrides);
    const char *usage;              /* the arguments, after the name */
} Subcommand;

static const Subcommand SUBCOMMANDS[] = {
    {"models", cli_models, ""},
    {"sessions", cli_sessions, " [list|rm] [ID] [--all] [--limit N] [-y]"},
    {"skills", cli_skills, ""},
    {"fold", cli_fold, " TRANSCRIPT N SUMMARY_FILE|-"},
    {NULL, NULL, NULL},
};

static const Subcommand *subcommand(const char *name) {
    for (const Subcommand *c = SUBCOMMANDS; c->name; c++)
        if (!strcmp(name, c->name)) return c;
    return NULL;
}

/* A name missing from the table prints the bare name: a usage line is never worth a crash. */
static int usage(const char *name) {
    const Subcommand *c = subcommand(name);
    fprintf(stderr, "usage: barec %s%s\n", name, c ? c->usage : "");
    return EXIT_USAGE;
}

void command_usage(FILE *out) {
    fputs("\ncommands:\n", out);
    for (const Subcommand *c = SUBCOMMANDS; c->name; c++) fprintf(out, "  barec %s%s\n", c->name, c->usage);
}

bool is_command(const char *word) {
    return subcommand(word) != NULL;
}

int run_command(int argc, char **argv, const cJSON *overrides) {
    const Subcommand *c = subcommand(argv[0]);
    return c ? c->run(argc, argv, overrides) : EXIT_USAGE;
}
