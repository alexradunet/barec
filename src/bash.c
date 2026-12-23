/* The one tool: a bash command in its own process group, its output in a file, killed when its time is up. */
#include "barec.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#define MAX_OUTPUT_BYTES (64 << 20)     /* a command writing more than this is killed */
#define DEFAULT_OUTPUT_CHARS 40000

/* The tools list of a Chat Completions request: the one bash function. */
cJSON *tool_specs(const char *user) {
    char *about = fmt(
        "Run a bash command (bash -lc) as %s in the workdir from config.json. Returns combined stdout+stderr and the "
        "exit code; the process group is killed after timeout_s seconds (default from config.json). For a job that "
        "should keep running, start it detached and log to a file: nohup CMD > LOG 2>&1 &  then read LOG later.",
        user);
    cJSON *specs = cJSON_CreateArray(), *tool = cJSON_CreateObject();
    cJSON_AddStringToObject(tool, "type", "function");
    cJSON *fn = cJSON_AddObjectToObject(tool, "function");
    cJSON_AddStringToObject(fn, "name", "bash");
    cJSON_AddStringToObject(fn, "description", about);
    free(about);
    cJSON *params = cJSON_AddObjectToObject(fn, "parameters");
    cJSON_AddStringToObject(params, "type", "object");
    cJSON *props = cJSON_AddObjectToObject(params, "properties");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(props, "command"), "type", "string");
    cJSON *timeout = cJSON_AddObjectToObject(props, "timeout_s");
    cJSON_AddStringToObject(timeout, "type", "integer");
    cJSON_AddStringToObject(timeout, "description", "seconds before the command is killed");
    cJSON *required = cJSON_AddArrayToObject(params, "required");
    cJSON_AddItemToArray(required, cJSON_CreateString("command"));
    cJSON_AddBoolToObject(params, "additionalProperties", false);
    cJSON *desc = cJSON_AddObjectToObject(props, "description");
    cJSON_AddStringToObject(desc, "type", "string");
    cJSON_AddStringToObject(desc, "description",
        "Required: a clear, concise description of what this command does, in active voice and in the "
        "person's language. Never use words like 'complex' or 'risk'; just describe what it does. "
        "Use plain words, not internal reasoning. Do not echo the command's text, flags or file paths: "
        "the person often reads this description without seeing the command. "
        "For simple commands (git, npm, standard CLI tools), keep it brief (about 5–10 English words, "
        "or similarly concise in the person's language): "
        "ls → 'List files in current directory'; git status → 'Show working tree status'; "
        "npm install → 'Install package dependencies'. "
        "For commands harder to parse at a glance (pipes, obscure flags, etc.), add enough context to "
        "clarify what they do: find . -name '*.tmp' -delete → 'Find and delete temporary files recursively'; "
        "git reset --hard origin/main → 'Discard all local changes and match remote main'; "
        "curl -s url | jq '.data[]' → 'Fetch JSON from URL and extract data array elements'.");
    cJSON_AddItemToArray(required, cJSON_CreateString("description"));
    cJSON_AddItemToArray(specs, tool);
    return specs;
}

/* The environment commands get: barec's own, without the variable that holds the API key, so a command the model runs
   cannot read the key and print it into the transcript, and with BAREC_VAULT, by which the memory skill finds the
   folder before it holds anything. It is only told: barec takes the vault from config.json. */
static void command_env(const cJSON *cfg, strlist *out) {
    const char *key = jstr(cfg, "api_key_env");
    size_t n = key ? strlen(key) : 0;
    for (char **e = environ; *e; e++)
        if ((!n || strncmp(*e, key, n) || (*e)[n] != '=') && strncmp(*e, "BAREC_VAULT=", 12)) sl_add(out, *e);
    char *vault = vault_dir();
    sl_take(out, fmt("BAREC_VAULT=%s", vault));
    free(vault);
}

/* ---- running --------------------------------------------------------------------------------------------------- */
static char *read_output(const char *outfile) {
    long long size = file_size(outfile);
    FILE *f = fopen(outfile, "rb");
    if (!f) return xstrdup("");
    sb raw;
    sb_init(&raw);
    char buf[65536];
    size_t n;
    if (size <= 4000000) {
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) sb_add(&raw, buf, n);
    } else {
        for (size_t left = 2000000; left && (n = fread(buf, 1, left < sizeof buf ? left : sizeof buf, f)) > 0;
             left -= n)
            sb_add(&raw, buf, n);
        sb_addf(&raw, "\n…[%lld bytes omitted here; full output: %s]…\n", size - 4000000, outfile);
        fseek(f, (long)(size - 2000000), SEEK_SET);
        while ((n = fread(buf, 1, sizeof buf, f)) > 0) sb_add(&raw, buf, n);
    }
    fclose(f);
    char *text = utf8_clean(raw.s, raw.len);
    sb_free(&raw);
    return text;
}

char *tool_output_path(Agent *a, int k) {
    return fmt("%s/t%03lld_c%d.txt", a->out_dir, meta_int(a, "turn"), k);
}

/* The one check of a command's timeout: the model's timeout_s, else bash_timeout_s from config.json. NULL with *seconds
   set, or why the command was not run. */
char *bash_timeout(const cJSON *cfg, const cJSON *args, long *seconds) {
    const cJSON *given = jobj(args, "timeout_s");
    if (!given || cJSON_IsNull(given)) given = jget_truthy(cfg, "bash_timeout_s") ? jobj(cfg, "bash_timeout_s") : NULL;
    double value = 120;
    if (given && cJSON_IsNumber(given)) {
        value = given->valuedouble;
    } else if (given && cJSON_IsString(given)) {
        char *text = str_strip(given->valuestring), *end;
        value = strtod(text, &end);
        if (end == text || *end) value = NAN;
        free(text);
    } else if (given) {
        value = NAN;
    }
    if (!isfinite(value)) return xstrdup("bash: timeout_s must be a number of seconds; nothing was run");
    /* Cast only after the range check: a double beyond long's range is undefined behaviour. %.0f prints the whole
       number, as the integer it was before. */
    double whole = trunc(value) + 0.0;
    if (whole < 1 || whole > 86400)
        return fmt("bash: timeout_s must be between 1 and 86400 seconds, got %.0f; the command was not run", whole);
    *seconds = (long)whole;
    return NULL;
}

char *tool_bash(Agent *a, const cJSON *args, long timeout, int k, bool *cancelled) {
    const char *cmd = jstr(args, "command") ? jstr(args, "command") : "";
    const char *cwd = jget_truthy(a->cfg, "workdir") && jstr(a->cfg, "workdir") ? jstr(a->cfg, "workdir") : ".";
    mkdir_p(cwd, 0777);
    mkdir_p(a->out_dir, 0777);
    char *outfile = tool_output_path(a, k);
    strlist env = {0};
    command_env(a->cfg, &env);
    double t1 = now_s();
    char *shell = which("bash");
    if (!shell) shell = which("sh");
    if (!shell) shell = xstrdup("bash");
    int fd = open(outfile, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        char *msg = fmt("bash: the tool call failed (%s: %s)", strerror(errno), outfile);
        free(outfile);
        free(shell);
        sl_free(&env);
        return msg;
    }
    dprintf(fd, "$ %s\n", cmd);
    sl_take(&env, NULL);                            /* execve wants the list NULL-terminated */
    spawn_opts so = SPAWN_OPTS;
    so.cwd = cwd;
    so.new_group = true;
    so.in = SPAWN_NULL;
    so.out = so.err = fd;
    so.envp = env.v;
    char *script = xstrdup(cmd);                    /* execve takes its arguments as char *, not const */
    char *argv[] = {"bash", "-lc", script, NULL};
    int stage = 0;
    pid_t pid = spawn_child(shell, argv, &so, &stage);
    int spawn_errno = errno;
    free(script);
    env.n--;
    sl_free(&env);
    if (pid < 0 && stage) {
        /* The shell never ran; say why in its place, as the shell would have, and report its usual status. */
        if (stage == SPAWN_CHDIR) dprintf(fd, "bash: cannot enter %s: %s\n", cwd, strerror(spawn_errno));
        else dprintf(fd, "%s: %s\n", shell, strerror(spawn_errno));
    }
    close(fd);
    free(shell);
    if (pid < 0 && !stage) {
        char *msg = fmt("bash: the tool call failed (%s)", strerror(spawn_errno));
        free(outfile);
        return msg;
    }
    bool killed = false, flooded = false, stopped = false;
    int status = 0, lost = 0;                        /* lost: the errno of a wait that failed */
    double deadline = mono_s() + (double)timeout, nap = 0.002;
    for (; pid > 0;) {
        pid_t done = waitpid(pid, &status, WNOHANG);
        if (done == pid) break;
        if (done < 0 && errno != EINTR) {
            lost = errno;
            kill(-pid, SIGKILL);                     /* not left running while its output is read */
            break;
        }
        if (g_cancel) stopped = true;
        else if (mono_s() >= deadline) killed = true;
        else if (file_size(outfile) > MAX_OUTPUT_BYTES) flooded = true;     /* `yes` must not fill the disk */
        if (stopped || killed || flooded) {
            kill(-pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
            break;
        }
        sleep_s(nap);
        if (nap < 0.05) nap *= 1.5;
    }
    if (stopped || g_cancel) {                      /* the turn ends; the output is not shown to the model */
        *cancelled = true;
        free(outfile);
        return NULL;
    }
    int rc = pid < 0 ? (stage == SPAWN_CHDIR ? 126 : 127) : lost ? -1
             : WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? -WTERMSIG(status) : -1;
    double dur = now_s() - t1;
    char *text = read_output(outfile), *prefix = fmt("$ %s\n", cmd);
    const char *shown_from = starts_with(text, prefix) ? text + strlen(prefix) : text;
    free(prefix);
    meta_add(a, "bash_calls", 1);
    double limit = jnum(a->cfg, "tool_output_max_chars", 0);
    if (!(limit >= 1 && limit <= 1e9)) limit = DEFAULT_OUTPUT_CHARS;        /* also NaN, before the cast */
    char *shown = truncate_middle(shown_from, (long)limit, outfile);
    char *tail = killed ? fmt("[killed after %lds timeout]", timeout)
                 : flooded ? fmt("[killed after writing more than %d MiB of output, %.1fs]", MAX_OUTPUT_BYTES >> 20,
                                 dur)
                 : lost ? fmt("[exit status unknown (%s), %.1fs]", strerror(lost), dur)
                 : fmt("[exit %d, %.1fs]", rc, dur);
    char *stripped = str_strip(shown);
    sb out;
    sb_init(&out);
    if (*stripped) {
        size_t n = strlen(shown);
        while (n && shown[n - 1] == '\n') n--;
        sb_add(&out, shown, n);
        sb_addc(&out, '\n');
    }
    sb_adds(&out, tail);
    free(stripped);
    free(shown);
    free(tail);
    free(text);
    free(outfile);
    return sb_take(&out);
}
