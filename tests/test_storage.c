/* What barec keeps on disk survives a crash mid-write, a symlinked config and odd input. */
#include "t.h"

#include <sys/stat.h>
#include <unistd.h>

/* ---- files replaced whole -------------------------------------------------------------------------------------- */
TEST(a_setting_is_saved_through_a_linked_config_and_keeps_its_mode) {
    char *kept = t_path("dotfiles/barec.json"), *dotfiles = t_path("dotfiles");
    char *link = path_join(t_home(), "config.json");
    t_write(kept, "{\"notify\": \"none\"}");
    chmod(kept, 0640);
    mkdir_p(t_home(), 0700);
    REQUIRE(symlink(kept, link) == 0);
    char *error = NULL;
    REQUIRE(save_setting("model", cJSON_CreateString("qwen3"), &error) == 0);
    struct stat st;
    EXPECT(lstat(link, &st) == 0 && S_ISLNK(st.st_mode));
    EXPECT_JSON_EQ(json_load_file(kept), "{'notify': 'none', 'model': 'qwen3'}");
    EXPECT(stat(kept, &st) == 0);
    EXPECT_INT_EQ(st.st_mode & 0777, 0640);
    EXPECT_STR_EQ(t_names(dotfiles), "barec.json");
}

TEST(two_folders_trusted_at_once_are_both_kept) {
    fake_chat *srv = FAKE_EMPTY();
    char *cfg = fmt("{'api_base': '%s'}", fake_base(srv)), *path = path_join(t_home(), "config.json");
    cJSON *settings = J(cfg);
    char *text = json_dump(settings, 0);
    t_write(path, text);
    /* a slow git widens the window between reading config.json and writing it back */
    char *slow = t_path("bin"), *git = which("git"), *body = fmt("sleep 0.3\nexec \"%s\" \"$@\"", git);
    t_stub(slow, "git", body);
    char *env = fmt("PATH=%s:%s", slow, getenv("PATH"));
    char *folders[2] = {t_path("a"), t_path("b")};
    t_term *terms[2];
    for (int i = 0; i < 2; i++) {
        mkdir_p(folders[i], 0755);
        t_opts opts = {.cwd = folders[i], .env = (const char *const[]){env, NULL}};
        terms[i] = TERM_START0(&opts);
    }
    for (int i = 0; i < 2; i++) t_expect(terms[i], "[y/n] ", 0);
    for (int i = 0; i < 2; i++) t_line(terms[i], "y");
    for (int i = 0; i < 2; i++) t_expect(terms[i], "> ", 0);
    char *want = fmt("{'%s': 'trusted', '%s': 'trusted'}", folders[0], folders[1]);
    EXPECT_JSON_EQ(cJSON_GetObjectItem(json_load_file(path), "projects"), want);
    for (int i = 0; i < 2; i++) t_term_close(terms[i]);
    fake_stop(srv);
}

/* ---- the person's config.json ----------------------------------------------------------------------------------- */
TEST(a_setting_of_the_wrong_type_stops_before_a_session) {
    static const struct {
        const char *json, *want;
    } bad[] = {{"{'bash_timeout_s': '120'}", "config.json: \"bash_timeout_s\" must be a number."},
               {"{'model': 7}", "config.json: \"model\" must be a string."},
               {"{'reasoning_effort': false}", "config.json: \"reasoning_effort\" must be a string."},
               {"{'show_thinking': 'no'}", "config.json: \"show_thinking\" must be true or false."}};
    char *sessions = path_join(t_home(), "sessions"), *path = path_join(t_home(), "config.json");
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        t_settings(bad[i].json);
        t_result r = BAREC("-p", "x", "--api-base", "http://127.0.0.1:9/v1");
        EXPECT_EXIT(r, 1);
        EXPECT_CONTAINS(r.err, bad[i].want);
        EXPECT(!path_exists(sessions));
    }
    char *error = NULL, *before = t_read(path);
    EXPECT(save_setting("model", cJSON_CreateString("x"), &error) != 0);
    EXPECT_STR_EQ(t_read(path), before);            /* like a file that is not JSON: never written over */
}

TEST(null_and_settings_without_a_type_are_accepted) {
    t_settings("{'model': null, 'bash_timeout_s': null, 'show_thinking': null, 'send_reasoning': true, "
               "'request_extra': {'temperature': 0.6}, 'max_retries': 2, 'notify': 3}");
    char *error = NULL;
    EXPECT(read_settings(&error) != NULL);
    EXPECT(!error);
}

TEST(text_after_the_settings_object_is_an_error) {
    char *path = path_join(t_home(), "config.json"), *error = NULL;
    t_write(path, "{\"model\": \"a\"}\n{\"model\": \"b\"}\n");
    EXPECT(!read_settings(&error));
    EXPECT_CONTAINS(error, "is not valid JSON (line 2, column 1)");
}

TEST(the_display_key_is_matched_exactly_like_every_other) {
    DisplayConfig display;
    char *error = NULL;
    REQUIRE(display_config_load(&display, J("{'Display': {'theme': 'dark'}}"), &error) == 0);
    EXPECT_INT_EQ(display.theme, DISPLAY_THEME_AUTO);
    display_config_free(&display);
}

/* ---- sessions -------------------------------------------------------------------------------------------------- */
TEST(a_session_that_cannot_be_written_runs_nothing) {
    if (geteuid() == 0) return;                     /* root can write into a read-only folder */
    fake_chat *srv = FAKE("{'content': 'ok'}");
    char *sessions = path_join(t_home(), "sessions");
    mkdir_p(sessions, 0755);
    chmod(sessions, 0555);
    t_result r = BAREC("-p", "go", "--api-base", fake_base(srv));
    chmod(sessions, 0755);
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "barec: cannot write");
    EXPECT_INT_EQ(fake_count(srv), 0);
    fake_stop(srv);
}

/* A process per question adds up: a session start asks where the repository begins from half a dozen places. */
TEST(starting_a_session_asks_git_once) {
    char *work = t_path("work"), *stubs = t_path("bin"), *log = t_path("git.log"), *git = which("git");
    mkdir_p(work, 0755);
    REQUIRE(RUN(NULL, git, "init", "-q", work).status == 0);
    char *body = fmt("echo asked >> '%s'\nexec \"%s\" \"$@\"", log, git), *root = fmt("git repository: %s\n", work);
    t_stub(stubs, "git", body);
    char *env = fmt("PATH=%s:%s", stubs, getenv("PATH"));
    t_opts opts = {.cwd = work, .env = (const char *const[]){env, NULL}};
    fake_chat *srv = FAKE("{'content': 'ok'}");
    t_trust(work, NULL);
    EXPECT_EXIT(BAREC_IN(&opts, "-p", "hi", "--api-base", fake_base(srv)), 0);
    EXPECT_CONTAINS(t_content(fake_request(srv, 0), 1), root);
    EXPECT_STR_EQ(t_read(log), "asked\n");
    fake_stop(srv);
}

/* The answer that is kept must not outlive what it was about: a session can last longer than a repository. */
TEST(a_repository_made_or_removed_later_is_noticed) {
    char *outer = t_path("outer"), *inner = t_path("outer/inner"), *other = t_path("other");
    mkdir_p(inner, 0755);
    mkdir_p(other, 0755);
    REQUIRE(RUN(NULL, "git", "init", "-q", outer).status == 0);
    EXPECT_STR_EQ(git_root(inner), outer);
    EXPECT_STR_EQ(git_root(inner), outer);
    REQUIRE(RUN(NULL, "git", "init", "-q", inner).status == 0);
    EXPECT_STR_EQ(git_root(inner), inner);
    char *was = git_root(other);
    EXPECT(!was || strcmp(was, inner));             /* another folder, another answer */
    REQUIRE(RUN(NULL, "git", "init", "-q", other).status == 0);
    EXPECT_STR_EQ(git_root(other), other);
    char *git = path_join(inner, ".git");
    REQUIRE(rm_rf(git) == 0);
    EXPECT_STR_EQ(git_root(inner), outer);
}

/* ---- text ------------------------------------------------------------------------------------------------------ */
TEST(ascii_json_of_invalid_utf8_has_replacement_characters) {
    cJSON *v = cJSON_Parse("\"a\xff\xe8\xaf b \xc3\xa9 \xed\xa0\x80 \xf0\x9f\x99\x82 \xc0\xaf\"");
    REQUIRE(v);
    EXPECT_STR_EQ(json_dump(v, JF_ASCII),
                  "\"a\\ufffd\\ufffd\\ufffd b \\u00e9 \\ufffd\\ufffd\\ufffd \\ud83d\\ude42 \\ufffd\\ufffd\"");
}

TEST(a_skill_file_with_a_byte_order_mark_keeps_its_front_matter) {
    char *path = path_join(t_home(), "skills/bom/SKILL.md");
    t_write(path, "\xef\xbb\xbf---\nname: marked\ndescription: Saved by an editor that marks UTF-8\n---\nBody.\n");
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(BAREC("-p", "go", "--api-base", fake_base(srv)), 0);
    EXPECT_CONTAINS(t_content(fake_request(srv, 0), 1), "\n- marked: Saved by an editor that marks UTF-8 (");
    fake_stop(srv);
}

TEST(a_list_reads_no_transcript_of_a_session_it_leaves_out) {
    char *d = path_join(t_home(), "sessions/20260101-000000-abcdef"), *state = path_join(d, "state.json");
    char *transcript = path_join(d, "transcript.json");
    t_write(state, "{\"cwd\": \"/elsewhere\", \"turn\": 3, \"created\": \"2026-01-01T00:00:00+0000\", "
                   "\"interactive\": true}");
    REQUIRE(mkfifo(transcript, 0600) == 0);         /* reading it would wait for a writer that never comes */
    t_opts quick = {.timeout_s = 10};
    t_result r = BAREC_IN(&quick, "sessions");
    EXPECT_EXIT(r, 0);
    EXPECT_STR_EQ(r.out, "No sessions here yet.\n");
}

/* ---- checkpoints ----------------------------------------------------------------------------------------------- */
#define NO_RESULT "[harness] this tool call has no result: the agent process stopped before it returned"

static char *finished_session(fake_chat **srv) {
    *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo one'}]]}", "{'content': 'first'}",
                "{'content': 'second'}");
    EXPECT_EXIT(BAREC("-p", "go", "--api-base", fake_base(*srv)), 0);
    char *d = t_last_session();
    REQUIRE(d);
    return d;
}

static void save_state(const char *d, const cJSON *state) {
    char *path = path_join(d, "state.json"), *text = json_dump(state, 0);
    t_write(path, text);
    free(text);
    free(path);
}

static char *file_sha(const char *path) {
    size_t n = 0;
    char *bytes = read_file(path, &n), *hex = xmalloc(65);
    sha256_hex(bytes, n, hex);
    free(bytes);
    return hex;
}

TEST(a_turn_cut_short_by_a_crash_goes_on_from_the_last_saved_call) {
    char *marker = t_path("killed");
    /* the second command takes barec down, as a crash would; it must not be run a second time */
    char *crash = fmt("test -e %s && exit 9; touch %s; kill -9 $PPID; sleep 1", marker, marker);
    cJSON *first = J("{'tool_calls': [['bash', {'command': 'echo kept'}]]}");
    cJSON *second = t_bash(crash);
    cJSON_AddItemToArray(cJSON_GetObjectItem(first, "tool_calls"),
                         cJSON_DetachItemFromArray(cJSON_GetObjectItem(second, "tool_calls"), 0));
    char *script = json_dump(first, 0);
    fake_chat *srv = FAKE(script, "{'content': 'after'}");
    EXPECT_EXIT(BAREC("-p", "go", "--api-base", fake_base(srv)), 128 + 9);
    char *d = t_last_session();
    REQUIRE(d);
    cJSON *tail = cJSON_GetObjectItem(t_state(d), "tail");
    EXPECT_INT_EQ(cJSON_GetArraySize(tail), 2);         /* the calls, and the result that came */
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(tail, 0), "role"), "assistant");
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(tail, 1), "role"), "tool");
    EXPECT_EXIT(BAREC("-p", "go on", "-c"), 0);
    EXPECT_INT_EQ(fake_count(srv), 2);
    char *results = t_tool_firsts(fake_request(srv, 1));
    EXPECT(!strcmp(results, "kept\n---\n" NO_RESULT) || !strcmp(results, NO_RESULT "\n---\nkept"));
    EXPECT_LACKS(t_user_texts(fake_request(srv, 1)), "loaded your edited");
    EXPECT(!cJSON_GetObjectItem(t_state(d), "tail"));
    fake_stop(srv);
}

TEST(a_save_cut_short_after_the_transcript_was_written_is_completed) {
    fake_chat *srv;
    char *d = finished_session(&srv), *good = path_join(d, "log/transcript.last_good.json");
    unlink(good);
    cJSON *st = t_state(d);
    char *pending = fmt("{'old': '%064d', 'new': '%s', 'items': %d, 'last_good': true}", 0, jstr(st, "transcript_sha"),
                        (int)jnum(st, "transcript_items", 0));
    jset_str(st, "transcript_sha", "0000000000000000000000000000000000000000000000000000000000000000");
    jset(st, "tail", J("[{'role': 'user', 'content': 'already in the new file'}]"));
    jset(st, "pending", J(pending));
    save_state(d, st);
    EXPECT_EXIT(BAREC("-p", "more", "-c"), 0);
    char *sent = t_user_texts(fake_request(srv, fake_count(srv) - 1));
    EXPECT_LACKS(sent, "already in the new file");
    EXPECT_LACKS(sent, "loaded your edited");
    EXPECT(is_file(good));
    EXPECT(!cJSON_GetObjectItem(t_state(d), "pending"));
    fake_stop(srv);
}

TEST(a_save_cut_short_before_the_transcript_was_written_keeps_the_turn) {
    fake_chat *srv;
    char *d = finished_session(&srv), *transcript = path_join(d, "transcript.json");
    cJSON *st = t_state(d);
    char *pending = fmt("{'old': '%s', 'new': '%s', 'items': 99, 'last_good': true}", file_sha(transcript),
                        "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff");
    jset(st, "tail", J("[{'role': 'user', 'content': 'kept from the state'}]"));
    jset(st, "pending", J(pending));
    save_state(d, st);
    EXPECT_EXIT(BAREC("-p", "more", "-c"), 0);
    char *sent = t_user_texts(fake_request(srv, fake_count(srv) - 1));
    EXPECT(ends_with(sent, "\n---\nkept from the state\n---\nmore"));
    EXPECT_LACKS(sent, "loaded your edited");
    fake_stop(srv);
}

TEST(a_save_cut_short_and_then_edited_is_not_guessed_at) {
    fake_chat *srv;
    char *d = finished_session(&srv);
    cJSON *st = t_state(d);
    jset(st, "pending", J("{'old': 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa', "
                          "'new': 'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb', "
                          "'items': 3, 'last_good': false}"));
    save_state(d, st);
    char *before = t_snapshot(d);
    t_result r = BAREC("-p", "more", "-c");
    EXPECT_EXIT(r, 1);
    char *why = fmt("a save of session %s was cut short, and transcript.json has changed since", path_base(d));
    EXPECT_CONTAINS(r.err, why);
    EXPECT_STR_EQ(t_snapshot(d), before);
    EXPECT_INT_EQ(fake_count(srv), 2);
    fake_stop(srv);
}

/* The model replaces the transcript with its first item and a note, and breaks the backup. */
static cJSON *edit_and_break_backup(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body, (void)ctx;
    char *d = t_last_session(), *path = path_join(d, "transcript.json");
    cJSON *items = cJSON_GetObjectItem(json_load_file(path), "items");
    cJSON *edited = cJSON_CreateObject(), *kept = cJSON_AddArrayToObject(edited, "items");
    cJSON_AddItemToArray(kept, cJSON_Duplicate(cJSON_GetArrayItem(items, 0), true));
    cJSON_AddItemToArray(kept, J("{'role': 'user', 'content': 'NOTES'}"));
    char *text = json_dump(edited, JF_ASCII);
    char *command = fmt("cat > %s <<'EOF'\n%s\nEOF\nprintf '{broken' > %s/log/transcript.last_good.json", path,
                        text, d);
    return t_bash(command);
}

TEST(a_restore_that_cannot_be_read_is_not_announced) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo one'}]]}", "{}",
                          "{'error': 400, 'payload': {'error': {'message': 'messages[2]: tool message without a call', "
                          "'type': 'bad'}}}", "{'content': 'never'}");
    fake_on(srv, 1, edit_and_break_backup, NULL);
    t_result r = BAREC("-p", "go", "--api-base", fake_base(srv));
    EXPECT_EXIT(r, 1);
    EXPECT_INT_EQ(fake_count(srv), 3);
    EXPECT_CONTAINS(r.err, "could not be read, so nothing was restored");
    for (int k = 0; k < 3; k++) EXPECT_LACKS(t_dump(fake_request(srv, k)), "transcript was restored");
    fake_stop(srv);
}

typedef struct {
    int turn;
    const char *summary;
} fold_step;

static cJSON *fold(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body;
    const fold_step *step = ctx;
    char *d = t_last_session();
    char *command = fmt("barec fold %s/transcript.json %d - <<'EOF'\n%s\nEOF", d, step->turn, step->summary);
    return t_bash(command);
}

TEST(folding_again_replaces_the_summary) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo one'}]]}", "{}",
                          "{'tool_calls': [['bash', {'command': 'echo three'}]]}", "{}", "{'content': 'ok'}");
    fold_step first = {1, "first summary"}, second = {3, "second summary"};
    fake_on(srv, 1, fold, &first);
    fake_on(srv, 3, fold, &second);
    t_opts opts = {.env = (const char *const[]){t_barec_on_path(), NULL}};
    EXPECT_EXIT(BAREC_IN(&opts, "-p", "do it", "--api-base", fake_base(srv)), 0);
    const cJSON *sent = fake_request(srv, 4);
    EXPECT(ends_with(t_content(sent, 1), "do it\n"));
    EXPECT_STR_EQ(t_content(sent, 2), "[summary of turns 1-3]\nsecond summary");
    EXPECT_LACKS(t_dump(sent), "first summary");
    EXPECT_STR_EQ(jstr(t_message(sent, 3), "role"), "assistant");
    EXPECT(starts_with(t_content(sent, 4), "fold: "));
    fake_stop(srv);
}

TEST(fold_refuses_a_transcript_with_text_after_it) {
    char *t = t_path("transcript.json");
    t_write(t, "{\"items\": [{\"role\": \"user\", \"content\": \"[harness] turn 1 | x\"}]} trailing");
    t_opts s = {.input = "s"};
    t_result r = BAREC_IN(&s, "fold", t, "1", "-");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "is not a transcript (invalid JSON at line 1 column");
}
