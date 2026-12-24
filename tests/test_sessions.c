/* Sessions: what the first message carries, continuing and forking, and the commands around them. What barec puts in
   a first message is held to the recordings in tests/golden/context. */
#include "t.h"

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *first_message(fake_chat *srv, int k) {
    return t_content(fake_request(srv, k), 1);
}

static void skill(const char *root, const char *name, const char *front) {
    char *path = fmt("%s/%s/SKILL.md", root, name), *text = fmt("---\n%s\n---\nBody of %s.\n", front, name);
    t_write(path, text);
    free(path);
    free(text);
}

static void write_at(const char *dir, const char *rel, const char *text) {
    char *path = path_join(dir, rel);
    t_write(path, text);
    free(path);
}

/* A git repository with instructions at its root and in a subfolder, skills, and the person's own files. */
static char *project(void) {
    char *repo = t_path("repo"), *deep = path_join(repo, "pkg/deep");
    mkdir_p(deep, 0755);
    EXPECT_EXIT(RUN(NULL, "git", "init", "-q", repo), 0);
    write_at(repo, "AGENTS.md", "\n# Root rules\nUse tabs. Ünïcode ✓\n\n");
    write_at(repo, "CLAUDE.md", "not read: AGENTS.md comes first\n");
    write_at(repo, "pkg/CLAUDE.md", "Package rules.\n");
    char *agents = path_join(repo, ".agents/skills"), *own = path_join(repo, ".barec/skills");
    skill(agents, "deploy", "name: deploy\ndescription: >\n  Ship   the thing\n  to production");
    skill(own, "hidden", "name: hidden\ndescription: 'not offered'\ndisable-model-invocation: true");
    write_at(t_home(), "AGENTS.md", "Always answer briefly.\n");
    write_at(t_home(), "SOUL.md", "\nBlunt, brief, no flattery.\n");
    write_at(t_home(), "memory/MEMORY.md", "- [Tabs](tabs.md): the repo uses tabs\n");
    char *mine = path_join(t_home(), "skills");
    skill(mine, "notes", "description: \"Keep notes\"");
    return repo;
}

static char *recorded_context(const char *name) {
    char *rel = fmt("context/%s.txt", name), *text = t_golden(rel), *with_task = fmt("%sgo\n", text);
    free(rel);
    free(text);
    return with_task;
}

static cJSON *session_config(const char *d) {
    char *path = path_join(d, "config.json");
    cJSON *cfg = json_load_file(path);
    free(path);
    return cfg;
}

/* ---- where files live ------------------------------------------------------------------------------------------ */
TEST(xdg_folders_hold_config_and_state_apart) {
    char *config = t_path("cfg"), *state = t_path("st"), *nohome = t_path("nohome");
    write_at(config, "barec/AGENTS.md", "Always answer briefly.\n");
    write_at(config, "barec/skills/notes/SKILL.md", "---\ndescription: \"Keep notes\"\n---\nBody\n");
    fake_chat *srv = FAKE("{'content': 'ok'}");
    char *xc = fmt("XDG_CONFIG_HOME=%s", config), *xs = fmt("XDG_STATE_HOME=%s", state), *h = fmt("HOME=%s", nohome);
    t_opts opts = {.env = (const char *const[]){"BAREC_HOME", xc, xs, h, NULL}};
    EXPECT_EXIT(BAREC_IN(&opts, "-p", "go", "--api-base", fake_base(srv)), 0);
    const char *first = t_content(fake_request(srv, 0), -1);
    char *tag = fmt("<user_instructions path=\"%s/barec/AGENTS.md\">", config);
    char *skill_path = fmt("%s/barec/skills/notes/SKILL.md", config);
    EXPECT_CONTAINS(first, tag);
    EXPECT_CONTAINS(first, skill_path);
    char *sessions = fmt("%s/barec/sessions", state), *names = t_names(sessions);
    REQUIRE(*names && !strchr(names, ','));
    char *transcript = fmt("%s/%s/transcript.json", sessions, names), *wrong = fmt("%s/barec/sessions", config);
    EXPECT(is_file(transcript));
    EXPECT(!path_exists(wrong));
    EXPECT(!path_exists(nohome));
    EXPECT_CONTAINS(BAREC_IN(&opts, "skills").out, "notes");
    fake_stop(srv);
}

/* ---- the vault ------------------------------------------------------------------------------------------------- */
/* Everything a vault can hold, in dir, each naming who it is from. */
static void fill_vault(const char *dir, const char *who) {
    char *soul = fmt("Persona of %s.\n", who), *agents = fmt("Rules of %s.\n", who), *memory = fmt("- of %s\n", who);
    char *skills = path_join(dir, "skills"), *front = fmt("description: \"Skill of %s\"", who);
    write_at(dir, "SOUL.md", soul);
    write_at(dir, "AGENTS.md", agents);
    write_at(dir, "memory/MEMORY.md", memory);
    skill(skills, "journal", front);
    free(front);
    free(skills);
    free(memory);
    free(agents);
    free(soul);
}

static void set_vault(const char *value) {
    char *json = fmt("{\"model\": \"from-config\", \"vault\": \"%s\"}", value);
    write_at(t_home(), "config.json", json);
    free(json);
}

TEST(vault_dir_is_the_config_folder_when_none_is_set) {
    char *d = vault_dir();                           /* isolate() sets BAREC_HOME to t_home() */
    EXPECT_STR_EQ(d, t_home());
    free(d);
    write_at(t_home(), "config.json", "{\"vault\": null}");
    d = vault_dir();
    EXPECT_STR_EQ(d, t_home());
    free(d);
}

TEST(vault_moves_what_is_written_for_every_session_and_nothing_else) {
    char *vault = t_path("elsewhere/Vault");
    fill_vault(vault, "the vault");
    fill_vault(t_home(), "the config folder");
    set_vault(vault);
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(BAREC("-p", "go", "--api-base", fake_base(srv)), 0);
    const char *first = first_message(srv, 0);
    char *want[] = {
        fmt("<persona path=\"%s/SOUL.md\">\nPersona of the vault.\n</persona>", vault),
        fmt("<user_instructions path=\"%s/AGENTS.md\">\nRules of the vault.\n</user_instructions>", vault),
        fmt("<memory path=\"%s/memory/MEMORY.md\">\n- of the vault\n</memory>", vault),
        fmt("- journal: Skill of the vault (%s/skills/journal/SKILL.md)", vault),
    };
    for (size_t i = 0; i < sizeof want / sizeof *want; i++) {
        EXPECT_CONTAINS(first, want[i]);
        free(want[i]);
    }
    EXPECT_LACKS(first, "of the config folder");
    EXPECT_STR_EQ(jstr(fake_request(srv, 0), "model"), "from-config");
    char *d = t_last_session();
    REQUIRE(d);
    EXPECT(!jobj(session_config(d), "vault"));       /* sessions do not carry the machine's vault with them */
    char *sessions = path_join(t_home(), "sessions"), *names = t_names(sessions);
    EXPECT_STR_EQ(names, "");                        /* they are in the vault (below), not the state folder */
    free(names);
    free(sessions);
    free(d);
    free(vault);
    fake_stop(srv);
}

/* ---- sessions in the vault: one folder per machine ------------------------------------------------------------ */
/* A vault at <tmp>/Vault, and this process (and the barec it runs) on the machine called host. */
static char *vault_on(const char *host) {
    char *vault = t_path("Vault");
    mkdir_p(vault, 0755);
    set_vault(vault);
    setenv("BAREC_HOST", host, 1);
    return vault;
}

/* Every file under dir with its contents, to see that nothing there changed. */
static char *snapshot(const char *dir) {
    t_result r = RUN(NULL, "sh", "-c", "cd \"$0\" && find . -type f | sort | xargs -I{} sh -c 'echo {}; cat {}'", dir);
    return r.out;
}

TEST(a_vault_keeps_each_machines_sessions_in_a_folder_of_its_own) {
    char *vault = vault_on("laptop");
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(BAREC("-p", "go", "--api-base", fake_base(srv)), 0);
    char *d = t_last_session(), *want = fmt("%s/Sessions/laptop/", vault);
    REQUIRE(d);
    EXPECT(starts_with(d, want));
    struct stat st;
    char *own = path_dir(d);
    EXPECT(stat(own, &st) == 0 && (st.st_mode & 077) == 0);
    unsetenv("BAREC_HOST");                          /* else the hostname, up to its first dot */
    char host[256] = "";
    REQUIRE(gethostname(host, sizeof host - 1) == 0);
    host[strcspn(host, ".")] = 0;
    char *by_name = sessions_dir(), *named = fmt("%s/Sessions/%s", vault, host);
    EXPECT_STR_EQ(by_name, named);
    free(named);
    free(by_name);
    free(own);
    free(want);
    free(d);
    free(vault);
    fake_stop(srv);
}

TEST(a_host_name_that_cannot_name_a_folder_stops_barec) {
    free(vault_on("laptop"));
    static const char *const bad[] = {"a/b", ".hidden", ".."};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        setenv("BAREC_HOST", bad[i], 1);
        t_result r = BAREC("-p", "go", "--api-base", "http://127.0.0.1:1/v1");
        EXPECT_EXIT(r, 1);
        EXPECT_CONTAINS(r.err, "BAREC_HOST");
        EXPECT_CONTAINS(r.err, bad[i]);
    }
    unsetenv("BAREC_HOST");
    write_at(t_home(), "config.json", "{}");         /* without a vault the name is not used */
    setenv("BAREC_HOST", "a/b", 1);
    EXPECT_EXIT(BAREC("sessions"), 0);
}

TEST(another_machines_session_is_listed_and_carried_on_in_a_copy_here) {
    char *vault = vault_on("desktop");
    fake_chat *srv = FAKE("{'content': 'on the desktop'}", "{'content': 'on the laptop'}", "{'content': 'again'}");
    EXPECT_EXIT(BAREC("-p", "begun on the desktop", "--api-base", fake_base(srv)), 0);
    char *there = t_last_session(), *lock = path_join(there, LOCK_FILE), *before = snapshot(there);
    REQUIRE(there);
    int fd = open(lock, O_RDWR);                     /* open on the desktop: a lock synced from there means nothing */
    REQUIRE(fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) == 0);
    setenv("BAREC_HOST", "laptop", 1);
    t_result listed = BAREC("sessions");
    EXPECT_CONTAINS(listed.out, "begun on the desktop  (desktop)");
    t_result go_on = BAREC("-p", "and on the laptop", "-c");
    EXPECT_EXIT(go_on, 0);
    char *here = t_last_session(), *mine = fmt("%s/Sessions/laptop/", vault);
    REQUIRE(here);
    EXPECT(starts_with(here, mine));
    char *error = NULL;
    cJSON *state = state_load(here, &error);
    REQUIRE(state);
    EXPECT_STR_EQ(jstr(state, "continues"), path_base(there));
    EXPECT(!jget_truthy(state, "title") || !strstr(jstr(state, "title"), "(branch)"));
    EXPECT_CONTAINS(t_dump(fake_request(srv, 1)), "begun on the desktop");
    char *after = snapshot(there);
    EXPECT_STR_EQ(after, before);                    /* nothing written there, not even a lock taken */
    /* the copy is where the conversation is now: listed in place of the desktop's, and continued again */
    listed = BAREC("sessions");
    EXPECT_LACKS(listed.out, "(desktop)");
    EXPECT_CONTAINS(listed.out, path_base(here));
    EXPECT_EXIT(BAREC("-p", "once more", "--resume", path_base(there)), 0);
    strlist all = {0};
    t_sessions(&all);
    EXPECT_INT_EQ(all.n, 1);
    EXPECT_CONTAINS(t_dump(fake_request(srv, 2)), "and on the laptop");
    sl_free(&all);
    cJSON_Delete(state);
    flock(fd, LOCK_UN);
    close(fd);
    fake_stop(srv);
}

TEST(a_session_written_to_on_its_own_machine_since_its_copy_is_copied_again) {
    char *vault = vault_on("desktop");
    fake_chat *srv = FAKE("{'content': 'one'}", "{'content': 'two'}", "{'content': 'three'}", "{'content': 'four'}");
    EXPECT_EXIT(BAREC("-p", "first", "--api-base", fake_base(srv)), 0);
    char *there = t_last_session();
    setenv("BAREC_HOST", "laptop", 1);
    EXPECT_EXIT(BAREC("-p", "second", "-c"), 0);
    setenv("BAREC_HOST", "desktop", 1);
    EXPECT_EXIT(BAREC("-p", "third on the desktop", "--resume", path_base(there)), 0);
    setenv("BAREC_HOST", "laptop", 1);
    t_result listed = BAREC("sessions");
    EXPECT_CONTAINS(listed.out, "(desktop)");
    EXPECT_EXIT(BAREC("-p", "fourth", "-c"), 0);
    strlist all = {0};
    t_sessions(&all);
    EXPECT_INT_EQ(all.n, 2);
    EXPECT_CONTAINS(t_dump(fake_request(srv, 3)), "third on the desktop");
    sl_free(&all);
    free(there);
    free(vault);
    fake_stop(srv);
}

TEST(another_machines_session_is_not_deleted_from_here) {
    free(vault_on("desktop"));
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(BAREC("-p", "go", "--api-base", fake_base(srv)), 0);
    char *there = t_last_session();
    setenv("BAREC_HOST", "laptop", 1);
    t_result r = BAREC("sessions", "rm", path_base(there), "-y");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "is desktop's: delete it there");
    EXPECT(is_dir(there));
    fake_stop(srv);
}

TEST(vault_may_start_at_the_home_folder) {
    char *home = t_path("me"), *vault = path_join(home, "Vault");
    mkdir_p(vault, 0755);
    setenv("HOME", home, 1);
    set_vault("~/Vault");
    char *d = vault_dir();
    EXPECT_STR_EQ(d, vault);
    free(d);
    free(vault);
    free(home);
}

TEST(vault_that_cannot_be_used_stops_barec) {
    char *file = t_path("a-file"), *gone = t_path("gone");
    write_at(t_home(), "../a-file", "not a folder\n");
    const char *missing[] = {gone, file}, *malformed[] = {"\"relative/Vault\"", "\"\"", "\"~other/Vault\"", "7"};
    for (size_t i = 0; i < 2; i++) {
        set_vault(missing[i]);
        t_result r = BAREC("-p", "go", "--api-base", "http://127.0.0.1:1/v1");
        EXPECT_EXIT(r, 1);
        EXPECT_CONTAINS(r.err, missing[i]);
        EXPECT_CONTAINS(r.err, "does not exist");
    }
    for (size_t i = 0; i < 4; i++) {
        char *json = fmt("{\"vault\": %s}", malformed[i]);
        write_at(t_home(), "config.json", json);
        t_result r = BAREC("-p", "go", "--api-base", "http://127.0.0.1:1/v1");
        EXPECT_EXIT(r, 1);
        EXPECT_CONTAINS(r.err, "\"vault\" must be a folder's absolute path");
        free(json);
    }
    EXPECT(!t_last_session());
    free(gone);
    free(file);
}

TEST(commands_are_told_the_vault) {
    char *vault = t_path("elsewhere/Vault");
    mkdir_p(vault, 0755);
    const char *want[] = {t_home(), vault};
    for (size_t i = 0; i < 2; i++) {
        if (i) set_vault(vault);
        fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo [$BAREC_VAULT]'}]]}",
                              "{'content': 'ok'}");
        t_opts opts = {.env = (const char *const[]){"BAREC_VAULT=/inherited", NULL}};
        EXPECT_EXIT(BAREC_IN(&opts, "-p", "go", "--api-base", fake_base(srv)), 0);
        char *said = fmt("[%s]", want[i]);
        char *sent = json_dump(fake_request(srv, 1), 0);
        EXPECT_CONTAINS(sent, said);
        free(sent);
        free(said);
        fake_stop(srv);
    }
    free(vault);
}

TEST(a_project_skill_replaces_one_of_the_vault) {
    char *repo = project(), *vault = t_path("elsewhere/Vault"), *skills = path_join(vault, "skills");
    skill(skills, "deploy", "description: \"Wrong global deploy\"");
    skill(skills, "journal", "description: \"Write in the journal\"");
    char *more = fmt("{'vault': '%s'}", vault);
    t_trust(repo, more);
    free(more);
    fake_chat *srv = FAKE("{'content': 'ok'}");
    t_opts opts = {.cwd = repo};
    EXPECT_EXIT(BAREC_IN(&opts, "-p", "go", "--api-base", fake_base(srv)), 0);
    const char *first = first_message(srv, 0);
    char *project_skill = fmt("- deploy: Ship the thing to production (%s/.agents/skills/deploy/SKILL.md)", repo);
    char *global_skill = fmt("- journal: Write in the journal (%s/journal/SKILL.md)", skills);
    EXPECT_CONTAINS(first, project_skill);
    EXPECT_CONTAINS(first, global_skill);
    EXPECT_LACKS(first, "Wrong global deploy");
    free(project_skill);
    free(global_skill);
    free(skills);
    free(vault);
    free(repo);
    fake_stop(srv);
}

/* ---- the first message ----------------------------------------------------------------------------------------- */
TEST(context_block_is_recorded_in_a_trusted_project) {
    char *repo = project(), *cwd = path_join(repo, "pkg/deep");
    t_trust(repo, NULL);
    fake_chat *srv = FAKE("{'content': 'ok'}");
    t_opts there = {.cwd = cwd};
    t_result r = BAREC_IN(&there, "-p", "go", "--api-base", fake_base(srv));
    EXPECT_EXIT(r, 0);
    const char *text = first_message(srv, 0);
    EXPECT_STR_EQ(text, recorded_context("project_deep"));
    char *mine = fmt("<user_instructions path=\"%s/AGENTS.md\">\nAlways answer briefly.\n</user_instructions>",
                     t_home());
    char *root = fmt("<project_instructions path=\"%s/AGENTS.md\">\n# Root rules\nUse tabs. Ünïcode "
                     "✓\n</project_", repo);
    char *pkg = fmt("<project_instructions path=\"%s/pkg/CLAUDE.md\">", repo), *git = fmt("git repository: %s", repo);
    char *deploy = fmt("- deploy: Ship the thing to production (%s/.agents/skills/deploy/SKILL.md)", repo);
    char *soul = fmt("<persona path=\"%s/SOUL.md\">\nBlunt, brief, no flattery.\n</persona>", t_home());
    char *memory = fmt("<memory path=\"%s/memory/MEMORY.md\">\n- [Tabs](tabs.md)", t_home());
    EXPECT_CONTAINS(text, soul);
    EXPECT_CONTAINS(text, memory);
    EXPECT(strstr(text, soul) < strstr(text, mine) && strstr(text, pkg) < strstr(text, memory));
    EXPECT_CONTAINS(text, mine);
    EXPECT_CONTAINS(text, root);
    EXPECT_CONTAINS(text, pkg);
    EXPECT_LACKS(text, "not read");
    EXPECT_CONTAINS(text, git);
    EXPECT_CONTAINS(text, deploy);
    EXPECT_CONTAINS(text, "- notes: Keep notes");
    EXPECT_LACKS(text, "hidden");
    EXPECT_LACKS(r.err, "not trusted");
    EXPECT(cJSON_IsTrue(cJSON_GetObjectItem(session_config(t_last_session()), "project_instructions")));
    fake_stop(srv);
}

TEST(untrusted_folder_keeps_its_instructions_out) {
    char *repo = project();
    fake_chat *srv = FAKE("{'content': 'ok'}");
    t_opts there = {.cwd = repo};
    t_result r = BAREC_IN(&there, "-p", "go", "--api-base", fake_base(srv));
    EXPECT_EXIT(r, 0);
    EXPECT(starts_with(r.err, "This folder is not trusted, so its AGENTS.md and project skills are left out. To "
                              "load them, run `barec` here once and trust the folder.\n"));
    EXPECT_STR_EQ(first_message(srv, 0), recorded_context("project_untrusted"));
    EXPECT_LACKS(first_message(srv, 0), "Root rules");
    EXPECT_CONTAINS(first_message(srv, 0), "<persona path=");   /* the person's own files load in any folder */
    EXPECT_CONTAINS(first_message(srv, 0), "<memory path=");
    EXPECT_CONTAINS(first_message(srv, 0), "- notes: Keep notes");
    EXPECT(cJSON_IsFalse(cJSON_GetObjectItem(session_config(t_last_session()), "project_instructions")));
    fake_stop(srv);
}

TEST(plain_folder_gets_the_environment_only) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    char *work = t_path("plain");
    mkdir_p(work, 0755);
    t_opts there = {.cwd = work};
    t_result r = BAREC_IN(&there, "-p", "go", "--api-base", fake_base(srv));
    EXPECT_EXIT(r, 0);
    EXPECT_STR_EQ(first_message(srv, 0), recorded_context("plain"));
    EXPECT_LACKS(r.err, "not trusted");
    fake_stop(srv);
}

TEST(long_instructions_are_cut_as_recorded) {
    sb long_text;
    sb_init(&long_text);
    for (int i = 0; i < 41000; i++) sb_adds(&long_text, "\xc3\xa9");
    write_at(t_home(), "AGENTS.md", long_text.s);
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(BAREC("-p", "go", "--api-base", fake_base(srv)), 0);
    EXPECT_STR_EQ(first_message(srv, 0), recorded_context("long"));
    char *note = fmt("\xe2\x80\xa6[truncated; full file: %s/AGENTS.md]", t_home());
    EXPECT_CONTAINS(first_message(srv, 0), note);
    fake_stop(srv);
}

TEST(a_task_that_starts_with_a_slash_is_sent_as_typed) {
    char *repo = project();
    t_trust(repo, NULL);
    static const char *const typed[] = {"/review only the tests", "/notes do it"};
    for (int i = 0; i < 2; i++) {
        fake_chat *srv = FAKE("{'content': 'ok'}");
        t_opts there = {.cwd = repo};
        EXPECT_EXIT(BAREC_IN(&there, "-p", typed[i], "--api-base", fake_base(srv)), 0);
        const char *after = strstr(first_message(srv, 0), "</context>\n\n");
        REQUIRE(after);
        char *want = fmt("%s\n", typed[i]);
        EXPECT_STR_EQ(after + strlen("</context>\n\n"), want);
        fake_stop(srv);
    }
}

/* ---- continuing ------------------------------------------------------------------------------------------------ */
TEST(continue_sends_the_next_message_to_the_latest_session) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo one'}]]}", "{'content': 'first answer'}",
                          "{'content': 'second answer'}");
    EXPECT_EXIT(BAREC("-p", "first", "--api-base", fake_base(srv)), 0);
    t_result r = BAREC("-p", "and then?", "-c", "--json");
    EXPECT_EXIT(r, 0);
    char *d = t_last_session();
    REQUIRE(d);
    strlist lines = {0};
    for (char *line = strtok(r.out, "\n"); line; line = strtok(NULL, "\n")) sl_add(&lines, line);
    REQUIRE(lines.n >= 2);
    cJSON *first = cJSON_Parse(lines.v[0]), *last = cJSON_Parse(lines.v[lines.n - 1]);
    EXPECT(cJSON_IsTrue(cJSON_GetObjectItem(first, "resumed")));
    EXPECT_STR_EQ(jstr(first, "id"), path_base(d));
    EXPECT_STR_EQ(jstr(last, "status"), "done");
    EXPECT_STR_EQ(jstr(last, "summary"), "second answer");
    const cJSON *sent = fake_request(srv, 2);
    EXPECT_STR_EQ(t_roles(sent), "system,user,assistant,tool,user,assistant,user,user");
    EXPECT_JSON_EQ(t_message(sent, -1), "{'role': 'user', 'content': 'and then?'}");
    cJSON *meta = t_state(d);
    EXPECT_STR_EQ(jstr(meta, "status"), "done");
    EXPECT_INT_EQ(jnum(meta, "turn", 0), 3);
    EXPECT_INT_EQ(jnum(meta, "model_calls", 0), 3);
    fake_stop(srv);
}

TEST(continue_without_an_earlier_session_starts_one) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    t_result r = BAREC("-p", "x", "-c", "--api-base", fake_base(srv));
    EXPECT_EXIT(r, 0);
    EXPECT_CONTAINS(r.err, "No earlier session in this directory; starting a new one.");
    strlist all = {0};
    t_sessions(&all);
    EXPECT_INT_EQ(all.n, 1);
    fake_stop(srv);
}

TEST(resume_by_prefix_keeps_the_address) {
    fake_chat *srv = FAKE("{'content': 'a'}", "{'content': 'b'}");
    EXPECT_EXIT(BAREC("-p", "first", "--api-base", fake_base(srv)), 0);
    char *d = t_last_session(), *elsewhere = t_path("elsewhere"), *prefix = xstrndup(path_base(d), 17);
    mkdir_p(elsewhere, 0755);
    t_opts there = {.cwd = elsewhere};
    t_result r = BAREC_IN(&there, "-p", "more", "--resume", prefix, "--api-base", t_closed_base(), "--model",
                         "other");
    EXPECT_EXIT(r, 0);
    EXPECT_CONTAINS(r.err, "Ignored for a resumed session: --api-base.");
    EXPECT_STR_EQ(r.out, "b\n");
    EXPECT_STR_EQ(jstr(fake_request(srv, 1), "model"), "other");
    r = BAREC("-p", "more", "--resume", "nope");
    EXPECT_EXIT(r, 64);
    EXPECT_CONTAINS(r.err, "No single session matches 'nope' (see `barec sessions --all`).");
    fake_stop(srv);
}

static bool hidden_in_sessions(void) {
    char *sessions = path_join(t_home(), "sessions"), *names = fmt(", %s", t_names(sessions));
    return strstr(names, ", .") != NULL;
}

TEST(fork_goes_on_in_a_copy) {
    fake_chat *srv = FAKE("{'content': 'a'}", "{'content': 'b'}");
    EXPECT_EXIT(BAREC("-p", "first words", "--api-base", fake_base(srv)), 0);
    char *old = t_last_session(), *old_transcript = path_join(old, "transcript.json"), *before = t_read(old_transcript);
    sleep_s(1.1);                                   /* session ids have one-second stamps */
    EXPECT_EXIT(BAREC("-p", "more", "-c", "--fork"), 0);
    char *new = t_last_session();
    REQUIRE(new && strcmp(new, old));
    EXPECT_STR_EQ(t_read(old_transcript), before);
    char *new_transcript = path_join(new, "transcript.json");
    strlist said = {0};
    for (const cJSON *i = cJSON_GetObjectItem(json_load_file(new_transcript), "items")->child; i; i = i->next)
        if (!strcmp(jstr(i, "role"), "assistant")) sl_add(&said, jstr(i, "content"));
    EXPECT_STR_EQ(sl_join(&said, ","), "a,b");
    cJSON *new_state = t_state(new), *old_state = t_state(old);
    EXPECT_STR_EQ(jstr(new_state, "title"), "first words (branch)");
    EXPECT_STR_EQ(jstr(session_config(new), "api_base"), fake_base(srv));
    EXPECT_INT_EQ(jnum(new_state, "turn", 0), 2);
    EXPECT_INT_EQ(jnum(old_state, "turn", 0), 1);
    EXPECT_STR_EQ(t_names(new), "config.json, lock, log, state.json, transcript.json");
    EXPECT(strcmp(jstr(new_state, "session_id"), jstr(old_state, "session_id")));
    EXPECT(!hidden_in_sessions());                  /* nothing half-made is left behind */
    fake_stop(srv);
}

static cJSON *slow(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body, (void)ctx;
    sleep_s(3);
    return J("{'content': 'late'}");
}

TEST(a_running_session_is_not_entered_twice) {
    fake_chat *srv = FAKE("{'content': 'a'}", "{}");
    fake_on(srv, 1, slow, NULL);
    EXPECT_EXIT(BAREC("-p", "first", "--api-base", fake_base(srv)), 0);
    t_proc *busy = BAREC_START(NULL, "-p", "long", "-c");
    fake_wait(srv, 2, 10);
    t_result second = BAREC("-p", "me too", "-c");
    EXPECT_EXIT(second, 75);
    EXPECT_CONTAINS(second.err, "is open in another barec; close it there first");
    EXPECT_EXIT(t_wait(busy), 0);
    EXPECT_INT_EQ(fake_count(srv), 2);
    fake_stop(srv);
}

TEST(a_session_an_earlier_barec_wrote_is_named_and_left_alone) {
    char *d = path_join(t_home(), "sessions/20260101-000000-abcdef");
    char *journal = fmt("{\"ts\": 2, \"kind\": \"state\", \"cwd\": \"%s\", \"turn\": 7}\n", t_tmp());
    write_at(d, "journal.jsonl", journal);
    write_at(d, "transcript.json", "{\"items\": []}");
    char *before = t_snapshot(d);
    t_result r = BAREC("sessions");
    EXPECT_EXIT(r, 0);
    EXPECT_STR_EQ(r.out, "No sessions here yet.\n");
    r = BAREC("-p", "go on", "--resume", "20260101-000000-abcdef");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "session 20260101-000000-abcdef was written by an earlier barec (it has journal.jsonl and "
                           "no state.json)");
    EXPECT_STR_EQ(t_snapshot(d), before);
}

TEST(models) {
    fake_chat *srv = FAKE_EMPTY();
    fake_models(srv, "data", (const char *const[]){"alpha", "beta", NULL});
    t_result r = BAREC("--api-base", t_closed_base(), "models");
    EXPECT_EXIT(r, 1);
    EXPECT_STR_EQ(r.out, "");
    char *why = fmt("Could not list the models at %s: ", t_closed_base());
    EXPECT(starts_with(r.err, why));
    char *settings = fmt("{\"api_base\": \"%s\"}", fake_base(srv));
    write_at(t_home(), "config.json", settings);
    r = BAREC("models");
    EXPECT_EXIT(r, 0);
    EXPECT_STR_EQ(r.out, "alpha\nbeta\n");
    r = BAREC("--api-base", t_closed_base(), "models");             /* the flag wins over the settings */
    EXPECT_EXIT(r, 1);
    EXPECT_STR_EQ(r.out, "");
    fake_stop(srv);
}

/* After the first four lines, which name the built-in context and memory skills. */
static const char *after_builtins(const char *text) {
    for (int i = 0; i < 4 && text; i++) text = strchr(text, '\n') ? strchr(text, '\n') + 1 : NULL;
    return text ? text : "";
}

TEST(skills_command) {
    char *repo = project();
    t_opts there = {.cwd = repo};
    t_result r = BAREC_IN(&there, "skills");
    EXPECT_EXIT(r, 0);
    char *want = fmt("notes  Keep notes\n    %s/skills/notes/SKILL.md\n"
                     "This folder is not trusted, so its own skills are left out.\n", t_home());
    EXPECT_STR_EQ(after_builtins(r.out), want);
    t_trust(repo, NULL);
    r = BAREC_IN(&there, "skills");
    EXPECT_EXIT(r, 0);
    char *deploy = fmt("deploy  Ship the thing to production\n    %s/.agents/skills/deploy/SKILL.md\n", repo);
    EXPECT_CONTAINS(r.out, deploy);
    EXPECT_CONTAINS(r.out, "hidden  not offered");
    EXPECT_LACKS(r.out, "not trusted");
}

TEST(skills_command_says_where_to_put_them) {
    t_result r = BAREC("skills");
    EXPECT_EXIT(r, 0);
    strlist lines = {0};
    for (char *line = strtok(r.out, "\n"); line; line = strtok(NULL, "\n")) sl_add(&lines, line);
    REQUIRE(lines.n >= 7);
    EXPECT(starts_with(lines.v[0], "context  Keep transcript.json small") && ends_with(lines.v[0], " (built in)"));
    EXPECT(starts_with(lines.v[2], "memory  Keep what later sessions") && ends_with(lines.v[2], " (built in)"));
    char *builtin = fmt("    %s/builtin-skills/context/SKILL.md", t_home()), *own = fmt("  %s/skills", t_home());
    char *memory = fmt("    %s/builtin-skills/memory/SKILL.md", t_home());
    EXPECT_STR_EQ(lines.v[1], builtin);
    EXPECT_STR_EQ(lines.v[3], memory);
    EXPECT(starts_with(lines.v[4], "No skills of your own. A skill is a directory with a SKILL.md"));
    EXPECT_STR_EQ(lines.v[5], own);
    EXPECT(starts_with(lines.v[lines.n - 1], "This folder is not trusted"));
}

TEST(a_transcript_edited_into_a_bare_list_is_read_like_a_wrapped_one) {
    fake_chat *srv = FAKE("{'content': 'first answer'}", "{'content': 'second answer'}");
    EXPECT_EXIT(BAREC("-p", "first", "--api-base", fake_base(srv)), 0);
    char *d = t_last_session(), *path = path_join(d, "transcript.json");
    cJSON *items = cJSON_DetachItemFromObject(json_load_file(path), "items");
    cJSON_AddItemToArray(items, J("{'role': 'user', 'content': 'NOTE: added by hand'}"));
    t_write(path, json_dump(items, 0));
    EXPECT_EXIT(BAREC("-p", "go on", "-c"), 0);
    char *sent = t_user_texts(fake_request(srv, 1));
    EXPECT_CONTAINS(sent, "\n---\nNOTE: added by hand\n---\n");
    EXPECT(ends_with(sent, "\n---\ngo on"));
    EXPECT_LACKS(sent, "could not be loaded");
    /* an edit made while the session was closed is treated as any other edit */
    EXPECT_CONTAINS(sent, "\n---\n[harness] loaded your edited transcript.json (3 -> 4 items).\n---\n");
    fake_stop(srv);
}

TEST(a_lock_that_cannot_be_opened_is_an_error_not_a_busy_session) {
    fake_chat *srv = FAKE("{'content': 'a'}", "{'content': 'b'}");
    EXPECT_EXIT(BAREC("-p", "first", "--api-base", fake_base(srv)), 0);
    char *d = t_last_session(), *lock = path_join(d, "lock");
    unlink(lock);
    mkdir_p(lock, 0755);                            /* opening it for writing fails, and not because it is held */
    t_result r = BAREC("-p", "more", "-c");
    EXPECT_EXIT(r, 1);
    char *why = fmt("barec: cannot open %s: ", lock);
    EXPECT_CONTAINS(r.err, why);
    EXPECT_LACKS(r.err, "another barec");
    EXPECT_INT_EQ(fake_count(srv), 1);
    fake_stop(srv);
}

TEST(a_session_whose_transcript_cannot_be_read_is_not_opened_empty) {
    fake_chat *srv = FAKE("{'content': 'a'}", "{'content': 'b'}");
    EXPECT_EXIT(BAREC("-p", "first", "--api-base", fake_base(srv)), 0);
    char *d = t_last_session(), *path = path_join(d, "transcript.json");
    t_write(path, "{broken");
    t_result r = BAREC("-p", "more", "-c");
    EXPECT_EXIT(r, 1);
    char *why = fmt("%s cannot be read (invalid JSON at line 1 column 3 (char 2))", path);
    EXPECT_CONTAINS(r.err, why);
    EXPECT_CONTAINS(r.err, "log/transcript.last_good.json");
    EXPECT_INT_EQ(fake_count(srv), 1);
    t_result forked = BAREC("-p", "more", "-c", "--fork");
    EXPECT_EXIT(forked, 1);
    char *could_not = fmt("Could not fork session %s: ", path_base(d));
    EXPECT_CONTAINS(forked.err, could_not);
    EXPECT_CONTAINS(forked.err, "cannot be read");
    EXPECT_STR_EQ(t_last_session(), d);
    strlist all = {0};
    t_sessions(&all);
    EXPECT_INT_EQ(all.n, 1);
    EXPECT(!hidden_in_sessions());
    fake_stop(srv);
}

/* ---- ported from Freehand and hax: trust, skills and session folders ---- */
TEST(looking_at_a_folder_runs_nothing_from_it) {
    /* git would run the command core.fsmonitor names, from the repository's own .git/config */
    char *repo = project(), *ran = t_path("fsmonitor-ran"), *command = fmt("touch %s; false", ran);
    EXPECT_EXIT(RUN(NULL, "git", "-C", repo, "config", "core.fsmonitor", command), 0);
    fake_chat *srv = FAKE("{'content': 'ok'}");
    t_opts there = {.cwd = repo};
    EXPECT_EXIT(BAREC_IN(&there, "-p", "go", "--api-base", fake_base(srv)), 0);
    EXPECT_EXIT(BAREC_IN(&there, "skills"), 0);
    EXPECT_EXIT(BAREC_IN(&there, "sessions"), 0);
    EXPECT(!path_exists(ran));
    fake_stop(srv);
}

TEST(a_trust_entry_that_is_neither_answer_is_not_trust) {
    static const char *const values[] = {"'yes'", "'Trusted'", "true", "1", "{'trusted': true}", "null"};
    for (size_t i = 0; i < sizeof values / sizeof *values; i++) {
        char *settings = fmt("{'projects': {'%s': %s}}", t_tmp(), values[i]);
        t_settings(settings);
        EXPECT_INT_EQ(trust_level(t_tmp()), -1);
        free(settings);
    }
    t_settings("{'projects': 'trusted'}");
    EXPECT(trust_level(t_tmp()) != 1);
    t_trust(t_tmp(), NULL);
    EXPECT_INT_EQ(trust_level(t_tmp()), 1);
}

TEST(front_matter_is_read_as_people_write_it) {
    char *mine = path_join(t_home(), "skills");
    skill(mine, "crlf", "name: crlf\r\ndescription: Windows line ends\r");
    skill(mine, "quoted", "description: 'it: has a colon'\n# description: a comment");
    skill(mine, "block", "description: |-\n  first\n  second\nother: x");
    skill(mine, "off-yes", "description: hidden one\ndisable-model-invocation: Yes");
    skill(mine, "off-quoted", "description: hidden two\ndisable-model-invocation: \"true\"");
    skill(mine, "on", "description: shown\ndisable-model-invocation: false");
    char *bare = path_join(mine, "bare/SKILL.md"), *empty = path_join(mine, "empty-folder");
    t_write(bare, "No front matter at all.\n");
    mkdir_p(empty, 0755);
    char *text = context_block(t_tmp(), false);
    EXPECT_CONTAINS(text, "\n- crlf: Windows line ends (");
    EXPECT_CONTAINS(text, "\n- quoted: it: has a colon (");
    EXPECT_CONTAINS(text, "\n- block: first second (");
    EXPECT_CONTAINS(text, "\n- on: shown (");
    EXPECT_CONTAINS(text, "bare/SKILL.md");
    EXPECT_LACKS(text, "hidden one");
    EXPECT_LACKS(text, "hidden two");
    EXPECT_LACKS(text, "empty-folder");
}

TEST(a_session_with_a_broken_state_does_not_hide_the_others) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(BAREC("-p", "the healthy one", "--api-base", fake_base(srv)), 0);
    static const char *const states[] = {"", "{", "[]", "\"x\"", "{\"turn\": \"many\", \"cwd\": 5}"};
    for (size_t i = 0; i < sizeof states / sizeof *states; i++) {
        char *rel = fmt("sessions/20260101-00000%zu-abcdef/state.json", i), *path = path_join(t_home(), rel);
        t_write(path, states[i]);
        free(rel);
        free(path);
    }
    t_result r = BAREC("sessions", "--all");
    EXPECT_EXIT(r, 0);
    EXPECT_CONTAINS(r.out, "the healthy one");
    fake_stop(srv);
}

TEST(deleting_a_session_follows_no_link_out_of_it) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(BAREC("-p", "x", "--api-base", fake_base(srv)), 0);
    char *d = t_last_session(), *outside = t_path("outside"), *kept = t_path("outside/kept.txt");
    char *link = path_join(d, "log/link");
    t_write(kept, "mine");
    REQUIRE(symlink(outside, link) == 0);
    EXPECT_EXIT(BAREC("sessions", "rm", path_base(d), "-y"), 0);
    EXPECT(!path_exists(d));
    EXPECT_STR_EQ(t_read(kept), "mine");
    fake_stop(srv);
}
