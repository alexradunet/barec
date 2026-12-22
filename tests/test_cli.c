/* The command line, the build and the installer. */
#include "t.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <unistd.h>

static bool has_bytes(const char *hay, size_t n, const char *needle) {
    size_t k = strlen(needle);
    for (size_t i = 0; i + k <= n; i++)
        if (!memcmp(hay + i, needle, k)) return true;
    return false;
}

TEST(the_release_build_has_no_test_hooks) {
    char *bin = path_join(t_release(), "barec");
    t_result r = RUN(NULL, bin, "__selftest", "prompt");
    EXPECT_INT_EQ(r.status, 64);
    size_t n = 0;
    char *bytes = read_file(bin, &n);
    REQUIRE(bytes);
    EXPECT(!has_bytes(bytes, n, "__selftest"));
}

TEST(install_replaces_a_running_binary) {
    char *prefix = t_path("prefix"), *build = fmt("BUILD=%s", t_release()), *at = fmt("PREFIX=%s", prefix);
    char *bin = path_join(prefix, "bin/barec"), *bin_dir = path_join(prefix, "bin");
    t_opts at_root = {.cwd = t_root(), .timeout_s = 300};
    t_result first = RUN(&at_root, "make", "-s", build, at, "install");
    EXPECT_EXIT(first, 0);
    int in[2];
    REQUIRE(pipe(in) == 0);
    spawn_opts so = SPAWN_OPTS;
    so.in = in[0];
    so.out = so.err = open("/dev/null", O_WRONLY);
    pid_t running = spawn_child(bin, (char *const[]){bin, "-p", "-", NULL}, &so, NULL);
    close(in[0]);
    REQUIRE(running > 0);                       /* waits on its standard input: the binary stays busy */
    t_result again = RUN(&at_root, "make", "-s", build, at, "install");
    kill(running, SIGKILL);
    waitpid(running, NULL, 0);
    close(in[1]);
    EXPECT_EXIT(again, 0);
    EXPECT_STR_EQ(t_names(bin_dir), "barec");
    EXPECT_INT_EQ(RUN(NULL, bin, "--version").status, 0);
}

/* env's PATH is the tests' own behind the stubs: cc and uname are not in /usr/bin everywhere (NixOS). */
static t_result install_sh(const char *script, size_t len, const char *cwd, const char *const *env) {
    t_opts opts = {.cwd = cwd, .input = script, .input_len = len, .env = env, .clean_env = true};
    return RUN(&opts, "/bin/sh");
}

TEST(install_sh_piped_downloads_whatever_folder_it_runs_in) {
    /* Under `curl | sh` the script is not in a checkout: a checkout that happens to be the cwd is not built. */
    char *decoy = t_path("decoy"), *mk = path_join(decoy, "Makefile"), *h = path_join(decoy, "src/barec.h");
    t_write(mk, "all:\n\techo BUILT-THE-DECOY\n");
    t_write(h, "");
    char *stubs = t_path("stubs"), *body = fmt("echo \"$@\" > %s/git-args; exit 1", t_tmp());
    t_stub(stubs, "git", body);
    char *path = fmt("PATH=%s:%s", stubs, getenv("PATH")), *home = fmt("HOME=%s", t_tmp()), *args = t_path("git-args");
    char *script = t_read(t_root_path("install.sh"));
    REQUIRE(script);
    t_result r = install_sh(script, 0, decoy, (const char *const[]){path, home, "BAREC_REF=v9.9.9", NULL});
    EXPECT_INT_EQ(r.status, 1);
    EXPECT_LACKS(r.out, "BUILT-THE-DECOY");
    EXPECT_CONTAINS(r.err, "could not download");
    EXPECT_CONTAINS(t_read(args), "--branch v9.9.9");
}

TEST(install_sh_cut_short_runs_nothing) {
    char *script = t_read(t_root_path("install.sh")), *stubs = t_path("stubs"), *ran = t_path("ran");
    REQUIRE(script);
    char *body = fmt("touch %s; exit 1", ran);
    t_stub(stubs, "git", body);
    t_stub(stubs, "curl", body);
    char *path = fmt("PATH=%s:%s", stubs, getenv("PATH")), *home = fmt("HOME=%s", t_tmp());
    size_t len = strlen(script), cuts[] = {len / 3, len / 2, len - 20};
    for (size_t i = 0; i < 3; i++) {
        t_result r = install_sh(script, cuts[i], t_tmp(), (const char *const[]){path, home, NULL});
        EXPECT_STR_EQ(r.out, "");
        EXPECT(!path_exists(ran));
    }
}

TEST(a_flag_without_its_mode_is_a_usage_error) {
    static const struct {
        const char *args[5], *why;
    } cases[] = {
        {{"--json"}, "--json needs -p"},
        {{"--json", "models"}, "--json needs -p"},
        {{"-p", "x", "--fork"}, "--fork needs -c or --resume"},
        {{"--resume"}, "argument --resume: expected a session ID"},
        {{"--resume", "-p", "x"}, "argument --resume: expected a session ID"},
        {{"-p", "x", "--fork-session", "-c"}, "unrecognized arguments: --fork-session"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        t_result r = t_barec(NULL, cases[i].args);
        EXPECT_INT_EQ(r.status, 64);
        EXPECT_CONTAINS(r.err, cases[i].why);
    }
    char *sessions = path_join(t_home(), "sessions");
    EXPECT(!path_exists(sessions));
}

TEST(help_lists_neither_doctor_nor_gc) {
    t_result r = BAREC("--help");
    EXPECT_EXIT(r, 0);
    static const char *const gone[] = {"barec doctor", "barec gc", "--fork-session", "barec check", "barec trace"};
    for (size_t i = 0; i < sizeof gone / sizeof *gone; i++) EXPECT_LACKS(r.out, gone[i]);
    EXPECT_CONTAINS(r.out, "sessions [list|rm]");
}

TEST(a_fork_that_fails_is_an_error_not_a_new_session) {
    char *sessions = path_join(t_home(), "sessions"), *broken = path_join(sessions, "20200101-000000-abcdef");
    char *journal = path_join(broken, "journal.jsonl");
    t_write(journal, "");
    t_result r = BAREC("-p", "go on", "--resume", "20200101-000000-abcdef", "--fork", "--api-base",
                      t_closed_base());
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "Could not fork session 20200101-000000-abcdef: session 20200101-000000-abcdef was written "
                           "by an earlier barec");
    EXPECT_STR_EQ(t_names(sessions), "20200101-000000-abcdef");
    EXPECT_STR_EQ(t_names(broken), "journal.jsonl");            /* left as it was */
}

TEST(only_the_answer_on_stdout_keeps_its_escapes) {
    fake_chat *srv = FAKE("{'content': 'a\\u001b[2Jb'}", "{'error': 400, 'payload': {'error': {'message': "
                          "'no\\u001b]52;c;x\\u0007pe'}}}");
    t_result r = BAREC("-p", "x", "--api-base", fake_base(srv));
    EXPECT_EXIT(r, 0);
    EXPECT_STR_EQ(r.out, "a\x1b[2Jb\n");                         /* a script gets the model's bytes */
    EXPECT_LACKS(r.err, "\x1b");
    EXPECT_CONTAINS(r.err, "ab");
    r = BAREC("-p", "x", "--api-base", fake_base(srv));
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "nope");
    EXPECT_LACKS(r.err, "\x1b");
    fake_stop(srv);
}

TEST(sessions_rm_needs_an_id_and_export_is_gone) {
    t_result r = BAREC("sessions", "rm", "-y");
    EXPECT_INT_EQ(r.status, 64);
    EXPECT_CONTAINS(r.err, "usage: barec sessions [list|rm]");
    r = BAREC("sessions", "export", "x");
    EXPECT_INT_EQ(r.status, 64);
    EXPECT_CONTAINS(r.err, "usage: barec sessions [list|rm]");
}

TEST(sessions_rm_leaves_a_session_the_model_works_in) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    t_result r = BAREC("-p", "x", "--api-base", fake_base(srv));
    EXPECT_EXIT(r, 0);
    char *d = t_last_session(), *lock = path_join(d, "lock");
    REQUIRE(d);
    const char *id = path_base(d);
    int held = open(lock, O_RDONLY);
    REQUIRE(held >= 0 && flock(held, LOCK_EX) == 0);
    r = BAREC("sessions", "rm", id, "-y");
    EXPECT_EXIT(r, 75);
    char *busy = fmt("session %s is open in another barec", id);
    EXPECT_CONTAINS(r.err, busy);
    EXPECT(is_dir(d));
    close(held);
    r = BAREC("sessions", "rm", id, "-y");
    EXPECT_EXIT(r, 0);
    EXPECT(!path_exists(d));
    fake_stop(srv);
}

TEST(sessions_rm_without_an_answer_says_nothing_was_deleted) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(BAREC("-p", "x", "--api-base", fake_base(srv)), 0);
    char *d = t_last_session();
    REQUIRE(d);
    t_result r = BAREC("sessions", "rm", path_base(d));
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "Nothing was deleted");
    EXPECT_CONTAINS(r.err, "-y");
    EXPECT(is_dir(d));
    t_opts yes = {.input = "y\n"};
    EXPECT_EXIT(BAREC_IN(&yes, "sessions", "rm", path_base(d)), 0);
    EXPECT(!path_exists(d));
    fake_stop(srv);
}

TEST(fold_without_status_lines_says_what_it_needs) {
    char *t = t_path("transcript.json");
    const char *text = "{\"items\": [{\"role\": \"user\", \"content\": \"task\"}, "
                       "{\"role\": \"assistant\", \"content\": \"done\"}]}";
    t_write(t, text);
    t_opts s = {.input = "s"};
    t_result r = BAREC_IN(&s, "fold", t, "1", "-");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "no status line for turn 1");
    EXPECT_CONTAINS(r.err, "it needs status_line on in the session's config.json");
    EXPECT_STR_EQ(t_read(t), text);
}

TEST(a_count_that_is_not_a_number_is_a_usage_error) {
    t_result r = BAREC("sessions", "--limit", "ten");
    EXPECT_INT_EQ(r.status, 64);
    EXPECT_CONTAINS(r.err, "usage: barec sessions");
    r = BAREC("sessions", "--limit", "5x");
    EXPECT_INT_EQ(r.status, 64);
    EXPECT_CONTAINS(r.err, "usage: barec sessions");
    EXPECT_INT_EQ(BAREC("sessions", "--limit", "5").status, 0);
}

TEST(sessions_list_keeps_a_title_s_escape_sequences_off_the_terminal) {
    /* a title is the first words of a message: what it holds must not drive the terminal that lists it */
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(BAREC("--api-base", fake_base(srv), "-p", "\x1b]52;c;ZXZpbA==\x07hello there"), 0);
    t_result r = BAREC("sessions");
    EXPECT_INT_EQ(r.status, 0);
    EXPECT_CONTAINS(r.out, "hello there");
    EXPECT_LACKS(r.out, "\x1b");
    fake_stop(srv);
}
