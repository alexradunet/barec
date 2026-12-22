/* The headless loop: `barec -p`, the bash tool, the transcript the model edits, retries, Ctrl-C. What the model is
   sent is compared byte for byte with the recording of the same script (tests/golden/headless). */
#include "t.h"

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* `barec --api-base <srv> -p TASK [ARG...]` in the test's folder. */
#define ONE(srv, ...) BAREC("--api-base", fake_base(srv), "-p", __VA_ARGS__)

static char *config_of(const char *d) {
    return path_join(d, "config.json");
}

static cJSON *read_config(const char *d) {
    char *path = config_of(d);
    cJSON *cfg = json_load_file(path);
    free(path);
    return cfg;
}

static const char *last_user(const cJSON *body) {
    const char *text = NULL;
    for (const cJSON *m = cJSON_GetObjectItem(body, "messages")->child; m; m = m->next)
        if (!strcmp(jstr(m, "role"), "user")) text = jstr(m, "content");
    return text;
}

static const char *tool_result(const cJSON *body, int i) {
    return cJSON_GetArrayItem(t_tool_results(body), i)->valuestring;
}

/* ---- the model sees the same thing ------------------------------------------------------------------------------ */
typedef struct {
    cJSON *rec, *now;           /* the recorded requests, and this run's */
    char *h;
} recorded;

/* The requests for script, and those recorded in tests/golden/headless/NAME.json, from a run on a session folder
   configured with more. What differs between two runs (the folder, the user, how long a command took) is taken out
   of both. BAREC_RECORD=1 rewrites the recording from this run. */
static recorded both(const char *name, fake_chat *srv, const char *more) {
    cJSON *extra = more ? J(more) : cJSON_CreateObject();
    jset(extra, "context_window", cJSON_CreateNumber(8192));
    char *text = json_dump(extra, 0), *home = t_path("home");
    recorded got = {.h = t_make_session(fake_base(srv), text)};
    setenv("BAREC_HOME", home, 1);
    EXPECT_INT_EQ(t_agent_run(got.h, TASK), 0);
    char *transcript_path = path_join(got.h, "transcript.json"), *raw = t_read(transcript_path);
    char *transcript_now = t_stable(raw, t_tmp());
    cJSON *all = cJSON_CreateArray();
    for (int k = 0; k < fake_count(srv); k++) cJSON_AddItemToArray(all, cJSON_Duplicate(fake_request(srv, k), true));
    char *requests_text = json_dump(all, JF_ASCII), *requests_stable = t_stable(requests_text, t_tmp());
    got.now = cJSON_Parse(requests_stable);
    char *rel = fmt("tests/golden/headless/%s.json", name), *path = t_root_path(rel);
    const char *record = getenv("BAREC_RECORD");
    if (record && *record) {
        cJSON *rec = cJSON_CreateObject();
        cJSON_AddItemToObject(rec, "requests", cJSON_Duplicate(got.now, true));
        cJSON_AddStringToObject(rec, "transcript", transcript_now);
        char *out = json_dump(rec, JF_INDENT), *with_nl = fmt("%s\n", out);
        t_write(path, with_nl);
    }
    cJSON *golden = json_load_file(path);
    REQUIRE(golden);
    EXPECT_STR_EQ(transcript_now, jstr(golden, "transcript"));
    got.rec = cJSON_DetachItemFromObject(golden, "requests");
    return got;
}

static void same_requests(const recorded *got) {
    if (cJSON_Compare(got->now, got->rec, true)) return;
    int n = cJSON_GetArraySize(got->rec);
    if (cJSON_GetArraySize(got->now) != n) EXPECT_INT_EQ(cJSON_GetArraySize(got->now), n);
    for (int k = 0; k < n; k++) {
        const cJSON *a = cJSON_GetArrayItem(got->now, k), *b = cJSON_GetArrayItem(got->rec, k);
        if (!a || cJSON_Compare(a, b, true)) continue;
        char *x = t_dump(a), *y = t_dump(b);
        t_fail(__FILE__, __LINE__, "request %d differs from the recording\n--- recorded\n%s\n--- now\n%s\n---", k, y,
               x);
    }
}

TEST(requests_and_transcript_match_recording) {
    fake_chat *srv = FAKE("{'content': 'Looking.', 'tool_calls': [['bash', {'command': 'echo hi; echo there >&2'}]]}",
                          "{'reasoning': 'hmm', 'tool_calls': [['bash', {'command': 'exit 3', 'timeout_s': 5}], "
                          "['nope', {'a': 1}]]}",
                          "{'tool_calls': [['bash', {'timeout_s': 5}], ['bash', {'command': 'true', 'timeout_s': "
                          "'soon'}], ['bash', {'command': 'echo é ☃'}]]}",
                          "{'content': 'All done.'}");
    recorded got = both("requests_and_transcript", srv, NULL);
    same_requests(&got);                /* the system prompt, every message, the tool, every other field */
    EXPECT_INT_EQ(cJSON_GetArraySize(got.now), 4);
    fake_stop(srv);
}

TEST(tool_output_is_shortened_as_recorded) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'seq 1 30000'}]]}", "{'content': 'ok'}");
    recorded got = both("long_output", srv, "{'tool_output_max_chars': 2000}");
    same_requests(&got);
    const char *result = tool_result(cJSON_GetArrayItem(got.now, 1), 0);
    EXPECT_CONTAINS(result, "full output:");
    EXPECT_CONTAINS(result, "ROOT/session/log/outputs/t001_c1.txt");
    char *out = path_join(got.h, "log/outputs/t001_c1.txt");
    EXPECT(ends_with(t_read(out), "\n30000\n"));
    fake_stop(srv);
}

TEST(bash_timeout_matches_recording) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo start; sleep 30', 'timeout_s': 1}]]}",
                          "{'content': 'ok'}");
    recorded got = both("bash_timeout", srv, NULL);
    same_requests(&got);
    EXPECT(ends_with(tool_result(cJSON_GetArrayItem(got.now, 1), 0), "[killed after 1s timeout]"));
    fake_stop(srv);
}

TEST(status_line_matches_recording) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'true'}]]}", "{'content': 'ok'}");
    recorded got = both("status_line", srv, NULL);
    EXPECT(starts_with(last_user(cJSON_GetArrayItem(got.now, 1)), "[harness] turn 1 | context 1,000 / 8,192 tokens | "
                       "total in 1,000 (cached 800) out 30 | 0.0 min elapsed"));
    same_requests(&got);
    fake_stop(srv);
}

TEST(reply_without_streaming) {
    fake_chat *srv = FAKE("{'json': {'content': null, 'tool_calls': [['bash', {'command': 'echo plain'}]]}}",
                          "{'json': {'content': 'fin'}}");
    recorded got = both("no_streaming", srv, "{'stream': false}");
    same_requests(&got);
    EXPECT(cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetArrayItem(got.now, 0), "stream")));
    EXPECT_JSON_EQ(t_tool_results(cJSON_GetArrayItem(got.now, 1)), "['plain\\n[exit 0, 0.0s]']");
    cJSON *items = t_transcript(got.h);
    EXPECT_JSON_EQ(cJSON_GetArrayItem(items, cJSON_GetArraySize(items) - 2), "{'role': 'assistant', 'content': 'fin'}");
    fake_stop(srv);
}

TEST(output_limit_and_extra_fields_are_sent_as_recorded) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    recorded got = both("extra_fields", srv, "{'max_output_tokens': 64, 'request_extra': {'temperature': 0.2, "
                                             "'top_k': 40}}");
    same_requests(&got);
    const cJSON *first = cJSON_GetArrayItem(got.now, 0);
    EXPECT(jnum(first, "temperature", 0) == 0.2 && jnum(first, "top_k", 0) == 40);
    fake_stop(srv);
}

/* ---- barec -p ---------------------------------------------------------------------------------------------------- */
TEST(print_runs_a_task) {
    char *work = t_path("work");
    mkdir_p(work, 0755);
    fake_chat *srv = FAKE("{'content': 'Writing it.', 'tool_calls': [['bash', {'command': 'echo hello > hello.txt && "
                          "cat hello.txt'}]]}", "{'content': 'Created hello.txt.'}");
    t_opts there = {.cwd = work};
    t_settings("{'context_window': 8192}");
    t_result r = BAREC_IN(&there, "-p", "do it", "--api-base", fake_base(srv));
    EXPECT_EXIT(r, 0);
    char *d = t_last_session(), *hello = path_join(work, "hello.txt");
    EXPECT_STR_EQ(r.out, "Created hello.txt.\n");
    EXPECT_STR_EQ(t_read(hello), "hello\n");
    EXPECT_CONTAINS(r.err, "$ echo hello > hello.txt");
    EXPECT_CONTAINS(r.err, "Writing it.");
    const cJSON *first = fake_request(srv, 0);
    EXPECT_STR_EQ(jstr(first, "model"), "test-model");
    EXPECT(cJSON_IsTrue(cJSON_GetObjectItem(first, "stream")));
    EXPECT_STR_EQ(jstr(t_message(first, 0), "role"), "system");
    EXPECT_STR_EQ(t_names(d), "config.json, lock, log, state.json, transcript.json");
    char *transcript = path_join(d, "transcript.json"), *prompt = t_read(t_root_path("prompt.md"));
    char *with_path = str_replace(prompt, "{transcript_path}", transcript);
    char *want = str_replace(with_path, "{image_part}", "an image_url part");
    EXPECT_STR_EQ(t_content(first, 0), want);
    const char *task = t_content(first, 1);
    char *start = fmt("<context>\n<environment>\ncwd: %s\nos: ", work), date[32];
    time_t now = time(NULL);
    strftime(date, sizeof date, "date: %Y-%m-%d", localtime(&now));
    EXPECT(starts_with(task, start));
    EXPECT(ends_with(task, "</context>\n\ndo it\n"));
    EXPECT_CONTAINS(task, date);
    EXPECT_JSON_EQ(t_tool_results(fake_request(srv, 1)), "['hello\\n[exit 0, 0.0s]']");
    EXPECT(starts_with(last_user(fake_request(srv, 1)), "[harness] turn 1 | context 1,000 / 8,192 tokens | total in "
                       "1,000 (cached 800) out 30 | 0.0 min elapsed"));
    cJSON *cfg = read_config(d), *meta = t_state(d);
    EXPECT_STR_EQ(jstr(cfg, "model"), "test-model");
    EXPECT_INT_EQ(jnum(cfg, "context_window", 0), 8192);
    EXPECT_STR_EQ(jstr(cfg, "workdir"), work);
    EXPECT(cJSON_IsFalse(cJSON_GetObjectItem(cfg, "project_instructions")));
    EXPECT_STR_EQ(jstr(meta, "status"), "done");
    EXPECT_INT_EQ(jnum(meta, "turn", 0), 2);
    EXPECT_INT_EQ(jnum(meta, "model_calls", 0), 2);
    EXPECT_INT_EQ(jnum(meta, "bash_calls", 0), 1);
    EXPECT_STR_EQ(jstr(meta, "finish_summary"), "Created hello.txt.");
    EXPECT_STR_EQ(jstr(meta, "cwd"), work);
    EXPECT(cJSON_IsFalse(cJSON_GetObjectItem(meta, "interactive")));
    cJSON *items = t_transcript(d);
    EXPECT(starts_with(jstr(cJSON_GetArrayItem(items, cJSON_GetArraySize(items) - 1), "content"),
                       "[harness] turn 2 | "));
    char *good = path_join(d, "log/transcript.last_good.json");
    EXPECT(cJSON_Compare(json_load_file(good), json_load_file(transcript), true));
    fake_stop(srv);
}

TEST(a_reply_cut_off_by_the_token_limit_gets_a_note_and_another_call) {
    fake_chat *srv = FAKE("{'content': 'I was saying', 'finish': 'length'}", "{'content': 'finished'}");
    t_result r = ONE(srv, "do it", "--json");
    EXPECT_EXIT(r, 0);
    cJSON *all = t_events(r.out, NULL);
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(all, cJSON_GetArraySize(all) - 1), "summary"), "finished");
    EXPECT_CONTAINS(t_user_texts(fake_request(srv, 1)), "[harness] the model response was cut off: {\"reason\": "
                                                        "\"length\"}");
    strlist statuses = {0};
    for (const cJSON *e = t_events(r.out, "usage")->child; e; e = e->next) sl_add(&statuses, jstr(e, "status"));
    EXPECT_STR_EQ(sl_join(&statuses, ","), "incomplete,completed");
    fake_stop(srv);
}

TEST(no_window_in_the_status_line_when_nothing_says_it) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'true'}]]}", "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    EXPECT(starts_with(last_user(fake_request(srv, 1)), "[harness] turn 1 | context 1,000 tokens | total in "));
    EXPECT(cJSON_IsNull(cJSON_GetObjectItem(read_config(t_last_session()), "context_window")));
    fake_stop(srv);
}

static void settings_with(fake_chat *srv, const char *more) {
    cJSON *v = J(more);
    jset_str(v, "api_base", fake_base(srv));
    char *text = json_dump(v, 0);
    t_settings(text);
    free(text);
    cJSON_Delete(v);
}

TEST(settings_give_the_address_and_the_model) {
    fake_chat *srv = FAKE("{'content': 'hi'}");
    settings_with(srv, "{'model': 'mine', 'context_window': 4096, 'bash_timeout_s': 7}");
    EXPECT_EXIT(BAREC("-p", "hello"), 0);
    EXPECT_STR_EQ(jstr(fake_request(srv, 0), "model"), "mine");
    EXPECT(!sl_has(fake_gets(srv), "/v1/models"));
    cJSON *cfg = read_config(t_last_session());
    EXPECT_INT_EQ(jnum(cfg, "context_window", 0), 4096);
    EXPECT_INT_EQ(jnum(cfg, "bash_timeout_s", 0), 7);
    fake_stop(srv);
}

TEST(display_settings_stay_out_of_session_and_model) {
    fake_chat *srv = FAKE("{'content': 'hi'}");
    settings_with(srv, "{'display': {'theme': 'dark', 'colors': {'reply': '38;5;213'}}}");
    EXPECT_EXIT(BAREC("-p", "hello"), 0);
    char *dir = t_last_session(), *path = config_of(dir), *raw = t_read(path);
    EXPECT_LACKS(raw, "display");
    EXPECT_LACKS(raw, "38;5;213");
    char *sent = t_dump(fake_request(srv, 0));
    EXPECT_LACKS(sent, "display");
    EXPECT_LACKS(sent, "38;5;213");
    free(sent);
    free(raw);
    free(path);
    cJSON *cfg = read_config(dir);
    EXPECT(cJSON_GetObjectItem(cfg, "display") == NULL);
    cJSON_Delete(cfg);
    free(dir);
    fake_stop(srv);
}

TEST(model_flag_wins) {
    fake_chat *srv = FAKE("{'content': 'hi'}");
    settings_with(srv, "{'model': 'mine'}");
    EXPECT_EXIT(BAREC("-p", "hello", "--model", "other"), 0);
    EXPECT_STR_EQ(jstr(fake_request(srv, 0), "model"), "other");
    fake_stop(srv);
}

TEST(task_from_stdin_and_no_task) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    t_result r = ONE(srv, "-");
    EXPECT_EXIT(r, 64);
    EXPECT_CONTAINS(r.err, "No task");
    EXPECT_INT_EQ(fake_count(srv), 0);
    t_opts piped = {.input = "from a pipe\n"};
    r = BAREC_IN(&piped, "-p", "-", "--api-base", fake_base(srv));
    EXPECT_EXIT(r, 0);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "</context>\n\nfrom a pipe\n"));
    EXPECT_STR_EQ(r.out, "ok\n");
    fake_stop(srv);
}

TEST(json_events) {
    fake_chat *srv = FAKE("{'reasoning': 'thinking', 'content': 'Go.', "
                          "'tool_calls': [['bash', {'command': 'echo x'}]]}",
                          "{'content': 'Done.'}");
    t_result r = ONE(srv, "do it", "--json");
    EXPECT_EXIT(r, 0);
    char *d = t_last_session();
    cJSON *seen = t_events(r.out, NULL);
    char *session = fmt("{'kind': 'session', 'schema': 3, 'id': '%s', 'path': '%s', 'version': '%s', 'resumed': false}",
                        path_base(d), d, BAREC_VERSION);
    EXPECT_JSON_EQ(cJSON_GetArrayItem(seen, 0), session);
    strlist kinds = {0};
    for (const cJSON *e = seen->child; e; e = e->next) sl_add(&kinds, jstr(e, "kind"));
    EXPECT_STR_EQ(sl_join(&kinds, ","), "session,usage,assistant,tool_start,tool_result,usage,assistant,result");
    const cJSON *usage = cJSON_GetArrayItem(seen, 1), *start = cJSON_GetArrayItem(seen, 3);
    EXPECT_INT_EQ(jnum(usage, "input_tokens", 0), 1000);
    EXPECT_STR_EQ(jstr(usage, "status"), "completed");
    EXPECT_STR_EQ(jstr(usage, "model"), "test-model");
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(seen, 2), "text"), "Go.");
    EXPECT_STR_EQ(jstr(start, "name"), "bash");
    EXPECT_JSON_EQ(cJSON_GetObjectItem(start, "args"), "{'command': 'echo x'}");
    EXPECT(ends_with(jstr(start, "output"), "/log/outputs/t001_c1.txt"));
    const cJSON *result = cJSON_GetArrayItem(seen, 4);
    EXPECT_STR_EQ(jstr(result, "name"), "bash");
    EXPECT_STR_EQ(t_stable(jstr(result, "result"), NULL), "x\n[exit 0, 0.0s]");
    char *end = fmt("{'kind': 'result', 'status': 'done', 'summary': 'Done.', 'session': '%s', 'model': 'test-model', "
                    "'usage': {'model_calls': 2, 'tool_calls': 1, 'input_tokens': 2001, 'cached_tokens': 1600, "
                    "'output_tokens': 60}}", d);
    EXPECT_JSON_EQ(cJSON_GetArrayItem(seen, cJSON_GetArraySize(seen) - 1), end);
    EXPECT_STR_EQ(r.err, "");
    EXPECT_LACKS(r.out, "thinking");                /* streamed pieces are the terminal's */
    fake_stop(srv);
}

TEST(broken_settings_stop_before_anything_is_written) {
    char *path = path_join(t_home(), "config.json"), *sessions = path_join(t_home(), "sessions");
    t_write(path, "{not json");
    t_result r = BAREC("-p", "x");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "config.json");
    EXPECT(!path_exists(sessions));
}

TEST(invalid_display_settings_stop_before_a_session) {
    t_settings("{'display': {'theme': 'blue'}}");
    char *sessions = path_join(t_home(), "sessions");
    t_result r = BAREC("-p", "x");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "display.theme");
    EXPECT(!path_exists(sessions));
    free(sessions);
}

TEST(unknown_option) {
    t_result r = BAREC("--provider", "anthropic", "-p", "x");
    EXPECT_EXIT(r, 64);
    EXPECT_CONTAINS(r.err, "unrecognized arguments: --provider");
}

/* ---- the bash tool ---------------------------------------------------------------------------------------------- */
TEST(bash_kills_the_whole_process_group_on_timeout) {
    char *mark = t_path("alive");
    char *script = fmt("{'tool_calls': [['bash', {'command': '(sleep 2; touch %s) & echo started; sleep 30', "
                       "'timeout_s': 1}]]}", mark);
    fake_chat *srv = FAKE(script, "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    EXPECT_STR_EQ(tool_result(fake_request(srv, 1), 0), "started\n[killed after 1s timeout]");
    sleep_s(1.6);
    EXPECT(!path_exists(mark));
    fake_stop(srv);
}

TEST(bash_runs_in_the_workdir_with_a_login_shell) {
    char *work = t_path("w");
    mkdir_p(work, 0755);
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'pwd; echo $0; kill -9 $$'}]]}", "{'content': 'ok'}");
    t_opts there = {.cwd = work};
    EXPECT_EXIT(BAREC_IN(&there, "-p", "do it", "--api-base", fake_base(srv)), 0);
    char *want = fmt("%s\nbash\n[exit -9, 0.0s]", work);
    EXPECT_STR_EQ(tool_result(fake_request(srv, 1), 0), want);
    fake_stop(srv);
}

TEST(bash_default_timeout_from_config) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'sleep 20'}]]}", "{'content': 'ok'}");
    settings_with(srv, "{'model': 'm', 'bash_timeout_s': 1}");
    EXPECT_EXIT(BAREC("-p", "x"), 0);
    EXPECT_STR_EQ(tool_result(fake_request(srv, 1), 0), "[killed after 1s timeout]");
    fake_stop(srv);
}

TEST(tool_output_limit_from_the_user_config) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'seq 1 30000'}]]}", "{'content': 'ok'}");
    settings_with(srv, "{'model': 'm', 'tool_output_max_chars': 2000}");
    EXPECT_EXIT(BAREC("-p", "x"), 0);
    EXPECT_INT_EQ(jnum(read_config(t_last_session()), "tool_output_max_chars", 0), 2000);
    EXPECT(strlen(tool_result(fake_request(srv, 1), 0)) < 3000);
    fake_stop(srv);
}

TEST(binary_output_reaches_the_model_as_text) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'printf \\'a\\\\377b\\\\n\\''}]]}",
                          "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    EXPECT_STR_EQ(tool_result(fake_request(srv, 1), 0), "a\xef\xbf\xbd" "b\n[exit 0, 0.0s]");
    fake_stop(srv);
}

TEST(commands_do_not_get_the_api_key_variable) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo ${MY_KEY:-gone} ${KEEP_ME:-gone}'}]]}",
                          "{'content': 'ok'}");
    settings_with(srv, "{'model': 'm', 'api_key_env': 'MY_KEY'}");
    t_opts opts = {.env = (const char *const[]){"MY_KEY=s3cr3t-value", "KEEP_ME=kept", NULL}};
    EXPECT_EXIT(BAREC_IN(&opts, "-p", "x"), 0);
    EXPECT_STR_EQ(jstr(fake_headers(srv, 0), "authorization"), "Bearer s3cr3t-value");
    EXPECT_STR_EQ(tool_result(fake_request(srv, 1), 0), "gone kept\n[exit 0, 0.0s]");
    fake_stop(srv);
}

/* ---- the transcript the model edits ----------------------------------------------------------------------------- */
/* The model's edit, as it would make it in the shell when its command runs: the first item and a note. */
static cJSON *edit(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body, (void)ctx;
    char *d = t_last_session();
    char *command = fmt("f=%s/transcript.json\n"
                        "first=$(sed -n '/^  {/,/^  }/p' \"$f\" | sed -n '1,/^  }/p' | sed '$s/,$//')\n"
                        "printf '{\"items\": [\\n%%s,\\n{\"role\": \"user\", \"content\": \"NOTES: all I need\"}]}\\n' "
                        "\"$first\" > \"$f.new\" && mv \"$f.new\" \"$f\"", d);
    return t_bash(command);
}

TEST(model_edits_its_transcript_mid_turn) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo one'}]]}", "{}", "{'content': 'ok'}");
    fake_on(srv, 1, edit, NULL);
    t_result r = ONE(srv, "do it", "--json");
    EXPECT_EXIT(r, 0);
    char *d = t_last_session();
    const cJSON *sent = fake_request(srv, 2);
    /* the turn's own call and result were appended after the edited items, then the note and the status line */
    EXPECT_STR_EQ(t_roles(sent), "system,user,user,assistant,tool,user,user");
    EXPECT_STR_EQ(t_content(sent, 2), "NOTES: all I need");
    EXPECT_STR_EQ(t_content(sent, 5), "[harness] loaded your edited transcript.json (4 -> 2 items; the 2 items of the "
                                      "current turn were appended after them).");
    EXPECT(starts_with(t_content(sent, 6), "[harness] turn 2 | "));
    cJSON *edits = t_events(r.out, "transcript_edit");
    REQUIRE(cJSON_GetArraySize(edits) == 1);
    const cJSON *e = edits->child;
    EXPECT_INT_EQ(jnum(e, "items_before", 0), 4);
    EXPECT_INT_EQ(jnum(e, "items_after", 0), 2);
    EXPECT_STR_EQ(jstr(e, "when"), "mid-turn");
    EXPECT(jnum(e, "bytes_before", 0) > jnum(e, "bytes_after", 0) && jnum(e, "bytes_after", 0) > 0);
    EXPECT_INT_EQ(jnum(e, "tail", 0), 2);
    EXPECT_INT_EQ(jnum(t_state(d), "transcript_edits", 0), 1);
    fake_stop(srv);
}

static cJSON *break_it(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body, (void)ctx;
    char *d = t_last_session(), *command = fmt("echo '{broken' > %s/transcript.json", d);
    return t_bash(command);
}

TEST(edit_that_is_not_json_is_not_loaded) {
    fake_chat *srv = FAKE("{}", "{'content': 'ok'}");
    fake_on(srv, 0, break_it, NULL);
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    const cJSON *sent = fake_request(srv, 1);
    EXPECT_STR_EQ(t_content(sent, -2), "[harness] transcript.json was edited but could not be loaded (invalid JSON at "
                                       "line 1 column 3 (char 2)); the previous transcript is used.");
    EXPECT_JSON_EQ(t_tool_results(sent), "['[exit 0, 0.0s]']");
    fake_stop(srv);
}

static cJSON *empty_it(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body, (void)ctx;
    char *d = t_last_session(), *command = fmt("echo '{}' > %s/transcript.json", d);
    return t_bash(command);
}

TEST(edit_without_an_items_list_says_so) {
    fake_chat *srv = FAKE("{}", "{'content': 'ok'}");
    fake_on(srv, 0, empty_it, NULL);
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    EXPECT_STR_EQ(t_content(fake_request(srv, 1), -2),
                  "[harness] transcript.json was edited but could not be loaded (it has no \"items\" list); the "
                  "previous transcript is used.");
    fake_stop(srv);
}

TEST(edit_the_api_rejects_is_taken_back) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo one'}]]}", "{}",
                          "{'error': 400, 'payload': {'error': {'message': 'messages[2]: tool message without a call', "
                          "'type': 'bad'}}}", "{'content': 'ok'}");
    fake_on(srv, 1, edit, NULL);
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    const cJSON *sent = fake_request(srv, 3);
    EXPECT_LACKS(t_user_texts(sent), "NOTES: all I need");
    EXPECT_INT_EQ(cJSON_GetArraySize(t_tool_results(sent)), 2);     /* the call that made the edit was run: it stays */
    EXPECT(starts_with(last_user(sent), "[harness] the API rejected your edited transcript (HTTP 400); the last "
                                        "accepted transcript was restored. Error: "));
    fake_stop(srv);
}

/* The person's edit between two runs: task becomes with in the first message. */
static void reword(const char *with) {
    char *path = path_join(t_last_session(), "transcript.json"), *raw = t_read(path);
    char *edited = str_replace(raw, "first task", with);
    REQUIRE(strcmp(raw, edited) != 0);
    t_write(path, edited);
}

#define REFUSED "{'error': 400, 'payload': {'error': {'message': 'messages[1]: bad', 'type': 'bad'}}}"

/* The message sent on top of a refused edit is the person's, not part of the edit: the model still gets it. */
TEST(a_message_sent_with_a_rejected_edit_is_kept) {
    fake_chat *srv = FAKE("{'content': 'one'}", REFUSED, "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "first task"), 0);
    reword("reworded task");
    EXPECT_EXIT(ONE(srv, "SECOND MESSAGE", "-c"), 0);
    EXPECT_CONTAINS(t_user_texts(fake_request(srv, 1)), "reworded task");
    const cJSON *sent = fake_request(srv, 2);
    const char *texts = t_user_texts(sent), *restored = strstr(texts, "first task");
    EXPECT_LACKS(texts, "reworded task");
    EXPECT(restored && strstr(restored, "\n---\nSECOND MESSAGE\n---\n[harness] the API rejected your edited "));
    EXPECT(starts_with(last_user(sent), "[harness] the API rejected your edited transcript (HTTP 400)"));
    fake_stop(srv);
}

/* A turn that failed on something else leaves the edit undecided: both messages sent on top of it are kept. */
TEST(messages_sent_before_an_edit_is_rejected_are_all_kept) {
    fake_chat *srv = FAKE("{'content': 'one'}", "{'error': 401, 'payload': {'error': {'message': 'no'}}}", REFUSED,
                          "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "first task"), 0);
    reword("reworded task");
    EXPECT_EXIT(ONE(srv, "SECOND MESSAGE", "-c"), 1);
    EXPECT_EXIT(ONE(srv, "THIRD MESSAGE", "-c"), 0);
    EXPECT_CONTAINS(t_user_texts(fake_request(srv, 3)), "\n---\nSECOND MESSAGE\n---\nTHIRD MESSAGE\n---\n");
    fake_stop(srv);
}

/* An accepted edit is what a later refused one goes back to, with the message sent on top of it. */
TEST(a_rejected_edit_goes_back_to_the_edit_accepted_before_it) {
    fake_chat *srv = FAKE("{'content': 'one'}", "{}", REFUSED, "{'content': 'ok'}");
    fake_on(srv, 1, edit, NULL);
    EXPECT_EXIT(ONE(srv, "first task"), 0);
    reword("reworded task");
    EXPECT_EXIT(ONE(srv, "SECOND MESSAGE", "-c"), 0);
    const char *texts = t_user_texts(fake_request(srv, 3));
    EXPECT_CONTAINS(texts, "reworded task");
    EXPECT_CONTAINS(texts, "\n---\nSECOND MESSAGE\n---\n");
    EXPECT_LACKS(texts, "NOTES: all I need");
    fake_stop(srv);
}

/* Results given to calls the edit left open belong to the edit, and go with it. */
TEST(results_added_to_a_rejected_edit_go_with_it) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo one'}]]}", "{'content': 'one'}", REFUSED,
                          "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "first task"), 0);
    char *path = path_join(t_last_session(), "transcript.json");
    cJSON *data = json_load_file(path), *items = cJSON_GetObjectItem(data, "items");
    for (int i = 0; i < cJSON_GetArraySize(items); i++)
        if (!strcmp(jstr(cJSON_GetArrayItem(items, i), "role"), "tool")) cJSON_DeleteItemFromArray(items, i--);
    EXPECT_INT_EQ(json_save(path, data, JF_INDENT), 0);
    EXPECT_EXIT(ONE(srv, "SECOND MESSAGE", "-c"), 0);
    EXPECT_STR_EQ(t_roles(fake_request(srv, 3)), "system,user,assistant,tool,user,assistant,user,user,user,user");
    EXPECT_CONTAINS(t_user_texts(fake_request(srv, 3)), "\n---\nSECOND MESSAGE\n---\n");
    fake_stop(srv);
}

TEST(dangling_tool_call_gets_a_result_when_a_session_is_run_again) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    char *h = t_make_session(fake_base(srv), NULL), *transcript = path_join(h, "transcript.json");
    const char *raw = "{\"items\": [{\"role\": \"user\", \"content\": \"task\"}, {\"role\": \"assistant\", "
                      "\"content\": "
                      "\"\", \"tool_calls\": [{\"id\": \"call_x\", \"type\": \"function\", \"function\": {\"name\": "
                      "\"bash\", \"arguments\": \"{}\"}}]}]}";
    t_write(transcript, raw);
    /* as a process that stopped mid-turn left it: the transcript as saved, and the state saved with it */
    char hex[65], *state = path_join(h, "state.json");
    sha256_hex(raw, strlen(raw), hex);
    char *st = fmt("{\"turn\": 1, \"status\": \"running\", \"transcript_items\": 2, \"transcript_sha\": \"%s\"}", hex);
    t_write(state, st);
    EXPECT_INT_EQ(t_agent_run(h, TASK), 0);
    const cJSON *sent = fake_request(srv, 0);
    EXPECT_JSON_EQ(t_tool_results(sent), "['[harness] this tool call has no result: the agent process stopped before "
                                         "it returned']");
    /* a session that already has a conversation takes the task as its next message, after the note */
    EXPECT(ends_with(t_user_texts(sent), "\n---\n[harness] 1 tool call(s) had no result because the agent process "
                     "stopped before they returned; each got an error result. Re-run them if still needed.\n---\n"
                     TASK));
    fake_stop(srv);
}

/* ---- failures --------------------------------------------------------------------------------------------------- */
TEST(server_error_is_retried) {
    const char *busy = "{'error': 503, 'payload': {'error': {'message': 'loading model'}}}";
    fake_chat *srv = FAKE(busy, busy, "{'content': 'ok'}");
    t_result r = ONE(srv, "do it", "--json");
    EXPECT_EXIT(r, 0);
    cJSON *retries = t_events(r.out, "retry"), *picked = cJSON_CreateArray();
    for (const cJSON *e = retries->child; e; e = e->next) {
        cJSON *row = cJSON_CreateArray();
        cJSON_AddItemToArray(row, cJSON_CreateString(jstr(e, "reason")));
        cJSON_AddItemToArray(row, cJSON_CreateNumber(jnum(e, "attempt", -1)));
        cJSON_AddItemToArray(row, cJSON_CreateNumber(jnum(e, "max_retries", -1)));
        cJSON_AddItemToArray(row, cJSON_CreateString(jstr(e, "detail")));
        cJSON_AddItemToArray(picked, row);
    }
    EXPECT_JSON_EQ(picked, "[['HTTP 503', 1, 5, 'loading model'], ['HTTP 503', 2, 5, 'loading model']]");
    EXPECT_INT_EQ(fake_count(srv), 3);
    cJSON *all = t_events(r.out, NULL);
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(all, cJSON_GetArraySize(all) - 1), "status"), "done");
    EXPECT_INT_EQ(jnum(t_state(t_last_session()), "throttle_waits", 0), 2);
    fake_stop(srv);
}

TEST(error_that_cannot_be_retried_ends_the_run) {
    fake_chat *srv = FAKE("{'error': 401, 'payload': {'error': {'message': 'Invalid API key', 'code': "
                          "'invalid_api_key'}}}");
    t_result r = ONE(srv, "do it");
    EXPECT_EXIT(r, 1);
    EXPECT_STR_EQ(r.out, "");
    EXPECT_INT_EQ(fake_count(srv), 1);
    EXPECT_CONTAINS(r.err, "asked for an API key and none was sent (HTTP 401): Invalid API key.");
    EXPECT_STR_EQ(jstr(t_state(t_last_session()), "status"), "error");
    fake_stop(srv);
}

TEST(unknown_model_is_explained) {
    fake_chat *srv = FAKE("{'error': 404, 'payload': {'error': {'message': 'model \\'x\\' not found'}}}");
    t_result r = ONE(srv, "do it");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "127.0.0.1 does not know the model test-model or the address (HTTP 404): model 'x' not "
                           "found.");
    fake_stop(srv);
}

TEST(nothing_listening_is_said_quickly) {
    double began = mono_s();
    t_opts quick = {.timeout_s = 30};
    t_result r = BAREC_IN(&quick, "-p", "x", "--api-base", t_closed_base(), "--model", "m");
    EXPECT_EXIT(r, 1);
    EXPECT(mono_s() - began < 15);
    char *why = fmt("nothing is listening at 127.0.0.1:%d (the connection was refused)", t_closed_port());
    EXPECT_CONTAINS(r.err, why);
}

static const cJSON *last_event(const char *out) {
    cJSON *all = t_events(out, NULL);
    return cJSON_GetArrayItem(all, cJSON_GetArraySize(all) - 1);
}

TEST(context_overflow_stops_with_its_own_status) {
    fake_chat *srv = FAKE("{'error': 400, 'payload': {'error': {'message': 'the request exceeds the available context "
                          "size', 'type': 'x'}}}");
    t_settings("{'context_window': 8192}");
    t_result r = ONE(srv, "do it", "--json");
    EXPECT_EXIT(r, 2);
    EXPECT_STR_EQ(jstr(last_event(r.out), "status"), "context_full");
    EXPECT_STR_EQ(jstr(last_event(r.out), "summary"), "the context no longer fits the model's window of 8,192 tokens "
                                                      "(last request: 0 tokens before this turn)");
    fake_stop(srv);
}

TEST(context_overflow_in_another_servers_wording) {
    fake_chat *srv = FAKE("{'error': 400, 'payload': {'error': 'Trying to keep the first 9000 tokens when context the "
                          "overflows. However, the model is loaded with context length of only 8192 tokens, which is "
                          "not enough.'}}");
    t_result r = ONE(srv, "do it", "--json");
    EXPECT_STR_EQ(jstr(last_event(r.out), "status"), "context_full");
    fake_stop(srv);
}

TEST(json_reports_calls_that_never_ran) {
    fake_chat *srv = FAKE("{'tool_calls': [['nope', {}], ['bash', {'timeout_s': 5}]]}", "{'content': 'ok'}");
    t_result r = ONE(srv, "do it", "--json");
    cJSON *results = t_events(r.out, "tool_result"), *starts = t_events(r.out, "tool_start");
    REQUIRE(cJSON_GetArraySize(results) == 2);
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(results, 0), "name"), "nope");
    EXPECT(starts_with(jstr(cJSON_GetArrayItem(results, 0), "result"), "unknown to"));
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(results, 1), "name"), "bash");
    EXPECT(starts_with(jstr(cJSON_GetArrayItem(results, 1), "result"), "bash: miss"));
    REQUIRE(cJSON_GetArraySize(starts) == 2);
    for (int i = 0; i < 2; i++) EXPECT(cJSON_IsNull(cJSON_GetObjectItem(cJSON_GetArrayItem(starts, i), "output")));
    fake_stop(srv);
}

TEST(tool_call_without_a_name_is_reported_as_such) {
    fake_chat *srv = FAKE("{'tool_calls': [[null, {}]]}", "{'content': 'ok'}");
    ONE(srv, "do it");
    EXPECT_JSON_EQ(t_tool_results(fake_request(srv, 1)), "['unknown tool (no name)']");
    fake_stop(srv);
}

TEST(empty_replies_are_retried_then_reported) {
    fake_chat *srv = FAKE("{'content': ''}", "{'content': '  '}", "{'content': ''}");
    t_result r = ONE(srv, "do it");
    EXPECT_EXIT(r, 1);
    EXPECT_INT_EQ(fake_count(srv), 3);
    EXPECT_CONTAINS(r.err, "returned no assistant text or tool calls in 3 consecutive responses");
    EXPECT_STR_EQ(t_roles(fake_request(srv, 2)), "system,user");
    fake_stop(srv);
}

static void stops_at_max_turns(void) {
    const char *call = "{'tool_calls': [['bash', {'command': 'true'}]]}";
    fake_chat *srv = FAKE(call, call, call, call, call);
    char *h = t_make_session(fake_base(srv), "{'max_turns': 2}");
    EXPECT_INT_EQ(t_agent_run(h, TASK), 2);
    EXPECT_INT_EQ(fake_count(srv), 2);
    cJSON *st = t_state(h);
    EXPECT_STR_EQ(jstr(st, "status"), "stopped_max_turns");
    EXPECT_STR_EQ(jstr(st, "finish_summary"), "max_turns=2 reached");
    fake_stop(srv);
}

TEST(max_turns) {
    stops_at_max_turns();
}

/* ---- the key ---------------------------------------------------------------------------------------------------- */
/* Whether any file under dir holds text. */
static bool found_in(const char *dir, const char *text) {
    DIR *dp = opendir(dir);
    if (!dp) return false;
    bool found = false;
    for (struct dirent *e; !found && (e = readdir(dp));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char *path = path_join(dir, e->d_name);
        struct stat st;
        if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
            found = found_in(path, text);
        } else if (S_ISREG(st.st_mode)) {
            size_t n = 0;
            char *bytes = read_file(path, &n);
            for (size_t i = 0; bytes && !found && i + strlen(text) <= n; i++)
                found = !memcmp(bytes + i, text, strlen(text));
            if (found) t_fail(__FILE__, __LINE__, "the key is in %s", path);
            free(bytes);
        }
        free(path);
    }
    closedir(dp);
    return found;
}

TEST(key_is_sent_and_never_written) {
    const char *key = "sk-test-0123456789abcdef";
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo working'}]]}", "{'content': 'ok'}");
    t_opts opts = {.env = (const char *const[]){"MY_KEY=sk-test-0123456789abcdef", NULL}};
    EXPECT_EXIT(BAREC_IN(&opts, "-p", "do it", "--api-base", fake_base(srv), "--api-key-env", "MY_KEY"), 0);
    char *bearer = fmt("Bearer %s", key);
    EXPECT_STR_EQ(jstr(fake_headers(srv, 0), "authorization"), bearer);
    EXPECT_STR_EQ(jstr(read_config(t_last_session()), "api_key_env"), "MY_KEY");
    EXPECT(!found_in(t_home(), key));
    fake_stop(srv);
}

TEST(no_authorization_header_without_a_key) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    EXPECT(!cJSON_GetObjectItem(fake_headers(srv, 0), "authorization"));
    fake_stop(srv);
}

/* ---- exit statuses: 0 done, 1 error, 2 stopped at a limit, 64 usage, 130 interrupted ----------------------------- */
TEST(exit_status_0_when_the_model_replies) {
    fake_chat *srv = FAKE("{'content': 'all done'}");
    t_result r = ONE(srv, "do it", "--json");
    EXPECT_EXIT(r, 0);
    EXPECT_STR_EQ(jstr(last_event(r.out), "status"), "done");
    fake_stop(srv);
}

TEST(exit_status_1_on_an_error_reply) {
    const char *boom = "{'error': 500, 'payload': {'error': {'message': 'boom'}}}";
    fake_chat *srv = FAKE(boom, boom, boom, boom, boom, boom, boom, boom);
    t_opts slow = {.timeout_s = 120};
    t_result r = BAREC_IN(&slow, "-p", "do it", "--api-base", fake_base(srv), "--json");
    EXPECT_EXIT(r, 1);
    EXPECT_STR_EQ(jstr(last_event(r.out), "status"), "error");
    fake_stop(srv);
}

TEST(exit_status_2_at_max_turns) {
    stops_at_max_turns();
}

TEST(exit_status_64_for_usage_errors) {
    EXPECT_INT_EQ(BAREC("--no-such-flag").status, 64);
    EXPECT_INT_EQ(BAREC("-p", "").status, 64);
}

/* ---- Ctrl-C ----------------------------------------------------------------------------------------------------- */
static void wait_for_file(const char *path) {
    double deadline = mono_s() + 20;
    while (!path_exists(path) && mono_s() < deadline) sleep_s(0.05);
    REQUIRE(path_exists(path));
}

TEST(interrupt_stops_the_command_and_closes_the_call) {
    char *pidfile = t_path("pid");
    char *script = fmt("{'tool_calls': [['bash', {'command': 'echo $$ > %s; sleep 60'}]]}", pidfile);
    fake_chat *srv = FAKE(script, "{'content': 'never'}");
    t_proc *p = BAREC_START(NULL, "-p", "x", "--api-base", fake_base(srv));
    wait_for_file(pidfile);
    sleep_s(0.2);
    kill(t_pid(p), SIGINT);
    t_result r = t_wait(p);
    EXPECT_EXIT(r, 130);
    EXPECT_STR_EQ(r.out, "");
    char *d = t_last_session();
    cJSON *items = t_transcript(d);
    EXPECT_JSON_EQ(cJSON_GetArrayItem(items, cJSON_GetArraySize(items) - 1), "{'role': 'tool', 'tool_call_id': "
                   "'call_0_0', 'content': '[interrupted by the user before this finished]'}");
    EXPECT_STR_EQ(jstr(t_state(d), "status"), "interrupted");
    EXPECT_INT_EQ(fake_count(srv), 1);
    pid_t pid = (pid_t)atol(t_read(pidfile));
    sleep_s(0.3);
    EXPECT(kill(pid, 0) != 0);
    fake_stop(srv);
}

static cJSON *late(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body, (void)ctx;
    sleep_s(30);
    return J("{'content': 'late'}");
}

TEST(json_ends_with_a_result_when_interrupted) {
    fake_chat *srv = FAKE("{}");
    fake_on(srv, 0, late, NULL);
    t_proc *p = BAREC_START(NULL, "-p", "x", "--json", "--api-base", fake_base(srv));
    fake_wait(srv, 1, 20);
    sleep_s(0.2);
    kill(t_pid(p), SIGINT);
    t_result r = t_wait(p);
    EXPECT_EXIT(r, 130);
    EXPECT_STR_EQ(jstr(last_event(r.out), "kind"), "result");
    EXPECT_STR_EQ(jstr(last_event(r.out), "status"), "interrupted");
    fake_stop(srv);
}

TEST(interrupt_while_the_model_answers) {
    fake_chat *srv = FAKE("{}");
    fake_on(srv, 0, late, NULL);
    t_proc *p = BAREC_START(NULL, "-p", "x", "--api-base", fake_base(srv));
    fake_wait(srv, 1, 20);
    sleep_s(0.2);
    double began = mono_s();
    kill(t_pid(p), SIGINT);
    t_result r = t_wait(p);
    EXPECT_EXIT(r, 130);
    EXPECT(mono_s() - began < 5);
    EXPECT_STR_EQ(jstr(t_state(t_last_session()), "status"), "interrupted");
    fake_stop(srv);
}

TEST(a_result_that_cannot_be_saved_stops_the_run_and_is_not_run_again) {
    if (geteuid() == 0) return;                     /* root can write into a read-only folder */
    char *second = t_path("second");
    char *script = fmt("{'tool_calls': [['bash', {'command': 'chmod 555 \\\"%s\\\"/sessions/*'}], "
                       "['bash', {'command': "
                       "'touch %s'}]]}", t_home(), second);
    fake_chat *srv = FAKE(script, "{'content': 'after'}");
    t_result r = ONE(srv, "do it");
    char *d = t_last_session(), *state = path_join(d, "state.json");
    chmod(d, 0755);
    EXPECT_EXIT(r, 1);
    /* no second request, and the rest of the batch did not run */
    EXPECT_INT_EQ(fake_count(srv), 1);
    EXPECT(!path_exists(second));
    char *why = fmt("cannot write %s: Permission denied. The command ran, but its result could not be saved; it is not "
                    "run again", state);
    EXPECT_CONTAINS(r.err, why);
    /* what was kept: the calls, saved before they ran; reopened, they get the missing-result note, and the old file
       on disk is not taken for a person's edit */
    EXPECT_EXIT(BAREC("-p", "go on", "-c"), 0);
    EXPECT_JSON_EQ(t_tool_results(fake_request(srv, 1)), "['[harness] this tool call has no result: the agent process "
                   "stopped before it returned', '[harness] this tool call has no result: the agent process stopped "
                   "before it returned']");
    EXPECT_LACKS(t_user_texts(fake_request(srv, 1)), "loaded your edited transcript");
    EXPECT(!path_exists(second));
    fake_stop(srv);
}

TEST(a_timeout_too_large_for_an_integer_is_refused) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'true', 'timeout_s': 1e300}], ['bash', {'command': "
                          "'true', 'timeout_s': 0.5}], ['bash', {'command': 'true', 'timeout_s': -3}]]}",
                          "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    const char *start = "bash: timeout_s must be between 1 and 86400 seconds, got ";
    char *huge = fmt("%.0f", 1e300);
    cJSON *want = cJSON_CreateArray();
    const char *got[] = {huge, "0", "-3"};
    for (int i = 0; i < 3; i++) {
        char *line = fmt("%s%s; the command was not run", start, got[i]);
        cJSON_AddItemToArray(want, cJSON_CreateString(line));
        free(line);
    }
    char *want_text = json_dump(want, 0);
    cJSON *results = t_tool_results(fake_request(srv, 1));
    if (!cJSON_Compare(results, want, true))
        t_fail(__FILE__, __LINE__, "want %s\ngot %s", want_text, t_dump(results));
    fake_stop(srv);
}

TEST(a_command_does_not_inherit_descriptors_the_agent_had_open) {
    if (!is_dir("/proc/self/fd")) return;           /* needs /proc/self/fd */
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': "
                          "'ls /proc/self/fd | sort -n | tr \\'\\\\n\\' \\' \\''}]]}",
                          "{'content': 'ok'}");
    /* 300 is beyond the 256 the children used to close; bash opens it, and barec inherits it */
    char *line = fmt("exec \"$0\" -p x --api-base %s 300</dev/null", fake_base(srv));
    EXPECT_EXIT(RUN(NULL, "bash", "-c", line, t_barec_bin()), 0);
    char *seen = xstrdup(tool_result(fake_request(srv, 1), 0));
    *strstr(seen, "[exit") = 0;
    int top = -1;
    for (char *n = strtok(seen, " \n"); n; n = strtok(NULL, " \n")) {
        EXPECT(atoi(n) != 300);
        if (atoi(n) > top) top = atoi(n);
    }
    EXPECT(top >= 0 && top < 10);                   /* 0-2 are the command's own; one more is what ls opens */
    fake_stop(srv);
}

TEST(a_new_session_picks_the_first_model_in_any_list_shape) {
    static const char *const shapes[] = {"data", "models", "list"};
    for (int i = 0; i < 3; i++) {
        fake_chat *srv = FAKE("{'content': 'hi'}");
        fake_models(srv, shapes[i], (const char *const[]){"first", "second", NULL});
        settings_with(srv, "{}");
        EXPECT_EXIT(BAREC("-p", "hello"), 0);
        EXPECT_STR_EQ(jstr(fake_request(srv, 0), "model"), "first");
        fake_stop(srv);
    }
}

TEST(a_failing_chdir_is_reported_as_the_shell_would) {
    if (geteuid() == 0) return;                     /* root enters any folder */
    fake_chat *srv = FAKE("{'content': 'ready'}", "{'tool_calls': [['bash', {'command': 'echo hi'}]]}",
                          "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "first"), 0);
    char *d = t_last_session(), *locked = t_path("locked"), *inside = path_join(locked, "inside");
    mkdir_p(locked, 0755);
    cJSON *cfg = read_config(d);
    jset_str(cfg, "workdir", inside);
    char *path = config_of(d), *text = json_dump(cfg, 0);
    t_write(path, text);
    chmod(locked, 0);
    t_result r = BAREC("-p", "go", "-c");
    chmod(locked, 0700);
    EXPECT_EXIT(r, 0);
    char *want = fmt("['bash: cannot enter %s: Permission denied\\n[exit 126, 0.0s]']", inside);
    EXPECT_JSON_EQ(t_tool_results(fake_request(srv, 2)), want);
    fake_stop(srv);
}

TEST(only_the_models_are_asked_of_the_server) {
    fake_chat *srv = FAKE("{'content': 'hi'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    EXPECT_STR_EQ(sl_join(fake_gets(srv), ","), "/v1/models");
    fake_stop(srv);
}

TEST(nothing_is_asked_when_the_model_is_configured) {
    fake_chat *srv = FAKE("{'content': 'hi'}");
    settings_with(srv, "{'model': 'mine'}");
    EXPECT_EXIT(BAREC("-p", "hello"), 0);
    EXPECT_INT_EQ(fake_gets(srv)->n, 0);
    fake_stop(srv);
}

TEST(without_a_server_address_no_session_starts) {
    t_result r = BAREC("-p", "hello");
    EXPECT_EXIT(r, 1);
    EXPECT_STR_EQ(r.out, "");
    EXPECT_CONTAINS(r.err, "no model server is set: give its address with --api-base URL");
    EXPECT_EXIT(BAREC("sessions", "--all"), 0);
    EXPECT_LACKS(BAREC("sessions", "--all").out, "hello");
    r = BAREC("models");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "no model server is set");
}

/* ---- reasoning effort ------------------------------------------------------------------------------------------- */
TEST(thinking_is_shown_by_default) {
    fake_chat *srv = FAKE("{'reasoning': 'secret', 'content': 'Go.'}");
    t_result r = ONE(srv, "hello");
    EXPECT_EXIT(r, 0);
    EXPECT_CONTAINS(r.err, "secret");
    EXPECT_CONTAINS(r.err, "Go.");
    fake_stop(srv);
}

TEST(show_thinking_setting_hides_reasoning) {
    fake_chat *srv = FAKE("{'reasoning': 'secret', 'content': 'Go.'}");
    settings_with(srv, "{'show_thinking': false}");
    t_result r = ONE(srv, "hello");
    EXPECT_EXIT(r, 0);
    EXPECT_LACKS(r.err, "secret");
    EXPECT_CONTAINS(r.err, "Go.");
    cJSON *cfg = read_config(t_last_session());
    EXPECT(cJSON_IsFalse(cJSON_GetObjectItem(cfg, "show_thinking")));   /* the person's setting reached the session */
    cJSON_Delete(cfg);
    fake_stop(srv);
}

TEST(the_effort_is_one_top_level_field) {
    static const char *const levels[] = {NULL, "none", "high", "xhigh"};
    for (int i = 0; i < 4; i++) {
        fake_chat *srv = FAKE("{'content': 'ok'}");
        t_result r = levels[i] ? ONE(srv, "do it", "--effort", levels[i]) : ONE(srv, "do it");
        EXPECT_EXIT(r, 0);
        const cJSON *body = fake_request(srv, 0);
        if (levels[i]) {
            EXPECT_STR_EQ(jstr(body, "reasoning_effort"), levels[i]);
            EXPECT_STR_EQ(jstr(read_config(t_last_session()), "reasoning_effort"), levels[i]);
        } else {
            EXPECT(!cJSON_GetObjectItem(body, "reasoning_effort"));
            EXPECT(!cJSON_GetObjectItem(body, "chat_template_kwargs"));
        }
        EXPECT(!cJSON_GetObjectItem(body, "think"));
        fake_stop(srv);
        sleep_s(1.1);                               /* session ids have one-second stamps: the newest is this run's */
    }
}

TEST(the_effort_can_come_from_the_config_file_and_the_flag_beats_it) {
    fake_chat *srv = FAKE("{'content': 'a'}", "{'content': 'b'}");
    settings_with(srv, "{'reasoning_effort': 'low'}");
    EXPECT_EXIT(BAREC("-p", "x"), 0);
    EXPECT_EXIT(BAREC("-p", "x", "--effort", "high"), 0);
    EXPECT_STR_EQ(jstr(fake_request(srv, 0), "reasoning_effort"), "low");
    EXPECT_STR_EQ(jstr(fake_request(srv, 1), "reasoning_effort"), "high");
    fake_stop(srv);
}

TEST(request_extra_wins_over_the_effort) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    settings_with(srv, "{'request_extra': {'reasoning_effort': 'low', 'chat_template_kwargs': {'x': 1}}}");
    EXPECT_EXIT(BAREC("-p", "x", "--effort", "high"), 0);
    EXPECT_STR_EQ(jstr(fake_request(srv, 0), "reasoning_effort"), "low");
    EXPECT_JSON_EQ(cJSON_GetObjectItem(fake_request(srv, 0), "chat_template_kwargs"), "{'x': 1}");
    fake_stop(srv);
}

TEST(a_400_about_effort_ends_the_turn_instead_of_retrying) {
    fake_chat *srv = FAKE("{'error': 400, 'payload': {'error': {'message': 'invalid reasoning_effort: \\'bogus\\''}}}");
    t_result r = ONE(srv, "do it", "--effort", "bogus");
    EXPECT_EXIT(r, 1);
    EXPECT_INT_EQ(fake_count(srv), 1);
    EXPECT_STR_EQ(jstr(t_state(t_last_session()), "status"), "error");
    EXPECT_CONTAINS(r.err, "effort");
    fake_stop(srv);
}

TEST(effort_on_a_resumed_run_applies_to_that_run_only) {
    fake_chat *srv = FAKE("{'content': 'a'}", "{'content': 'b'}");
    EXPECT_EXIT(ONE(srv, "a"), 0);
    char *d = t_last_session();
    EXPECT_EXIT(BAREC("-c", "-p", "b", "--api-base", fake_base(srv), "--effort", "high"), 0);
    EXPECT(!cJSON_GetObjectItem(fake_request(srv, 0), "reasoning_effort"));
    EXPECT_STR_EQ(jstr(fake_request(srv, 1), "reasoning_effort"), "high");
    EXPECT(cJSON_IsNull(cJSON_GetObjectItem(read_config(d), "reasoning_effort")));
    fake_stop(srv);
}

/* ---- the output limit follows a small context window ------------------------------------------------------------ */
static double output_limit_with(int window, const char *settings, const char *command, fake_chat **out) {
    char *script = fmt("{'tool_calls': [['bash', {'command': '%s'}]]}", command);
    fake_chat *srv = FAKE(script, "{'content': 'ok'}");
    cJSON *v = J(settings ? settings : "{}");
    if (window) jset_num(v, "context_window", window);
    char *text = json_dump(v, 0);
    t_settings(text);
    free(text);
    cJSON_Delete(v);
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    *out = srv;
    return jnum(read_config(t_last_session()), "tool_output_max_chars", -1);
}

TEST(tool_output_is_cut_to_a_small_window) {
    fake_chat *srv;
    EXPECT_INT_EQ(output_limit_with(8192, NULL, "seq 1 30000", &srv), 8192);
    const char *result = tool_result(fake_request(srv, 1), 0);
    long total = 0;
    for (long i = 1; i <= 30000; i++) total += snprintf(NULL, 0, "%ld", i) + 1;
    char *note = fmt("\xe2\x80\xa6[%ld chars truncated; full output: ", total - 8192);
    EXPECT_CONTAINS(result, note);
    EXPECT(utf8_len(result) < 8192 + 500);
    fake_stop(srv);
}

TEST(a_large_window_keeps_the_default_limit) {
    fake_chat *srv;
    EXPECT_INT_EQ(output_limit_with(131072, NULL, "seq 1 30000", &srv), 40000);
    size_t n = utf8_len(tool_result(fake_request(srv, 1), 0));
    EXPECT(n > 40000 && n < 40500);
    fake_stop(srv);
}

TEST(an_unknown_window_keeps_the_default_limit) {
    fake_chat *srv;
    EXPECT_INT_EQ(output_limit_with(0, NULL, "true", &srv), 40000);
    fake_stop(srv);
}

TEST(a_set_limit_wins_over_the_window) {
    fake_chat *srv;
    EXPECT_INT_EQ(output_limit_with(8192, "{'tool_output_max_chars': 40000}", "true", &srv), 40000);
    fake_stop(srv);
}

TEST(a_smaller_set_limit_wins_over_the_window) {
    fake_chat *srv;
    EXPECT_INT_EQ(output_limit_with(8192, "{'tool_output_max_chars': 3000}", "true", &srv), 3000);
    fake_stop(srv);
}

TEST(a_context_window_in_the_config_sets_the_limit_too) {
    fake_chat *srv;
    EXPECT_INT_EQ(output_limit_with(0, "{'context_window': 4096}", "true", &srv), 4096);
    fake_stop(srv);
}

TEST(an_answer_that_cannot_be_written_is_not_a_success) {
    if (!path_exists("/dev/full")) return;          /* needs /dev/full */
    for (int as_json = 0; as_json < 2; as_json++) {
        fake_chat *srv = FAKE("{'content': 'the answer'}");
        t_opts full = {.out_path = "/dev/full"};
        t_result r = as_json ? BAREC_IN(&full, "-p", "x", "--api-base", fake_base(srv), "--json")
                             : BAREC_IN(&full, "-p", "x", "--api-base", fake_base(srv));
        EXPECT_EXIT(r, 1);
        EXPECT_CONTAINS(r.err, "could not be written to standard output");
        fake_stop(srv);
    }
}

/* ---- ported from hax and Freehand: a task that comes late, and replies with nothing in them ---- */
TEST(a_task_from_a_slow_pipe_is_waited_for) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    char *line = fmt("(sleep 0.4; printf 'first '; sleep 0.4; echo second) | '%s' -p - --api-base %s", t_barec_bin(),
                     fake_base(srv));
    EXPECT_EXIT(RUN(NULL, "sh", "-c", line), 0);
    EXPECT_CONTAINS(t_content(fake_request(srv, 0), 1), "first second");
    fake_stop(srv);
}

/* The model empties an old reply in its transcript: most servers refuse an assistant message with nothing in it. */
static cJSON *empty_a_reply(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body, (void)ctx;
    char *d = t_last_session();
    return t_bash(fmt("f=%s/transcript.json\nsed 's/an old reply//' \"$f\" > \"$f.new\" && mv \"$f.new\" \"$f\"", d));
}

TEST(an_assistant_message_with_nothing_in_it_is_not_sent) {
    fake_chat *srv = FAKE("{'content': 'an old reply'}", "{}", "{'content': 'done'}");
    EXPECT_EXIT(ONE(srv, "one"), 0);
    fake_on(srv, 1, empty_a_reply, NULL);
    EXPECT_EXIT(BAREC("-c", "-p", "two"), 0);
    EXPECT_CONTAINS(t_dump(fake_request(srv, 1)), "an old reply");
    const cJSON *sent = fake_request(srv, 2);
    EXPECT_STR_EQ(t_roles(sent), "system,user,user,user,assistant,tool,user,user");     /* only the new one */
    fake_stop(srv);
}

/* ---- the suggestion to fold ---- */
#define FOLD_HINT "[harness] the context is "

/* Request k's answer runs a command; the request after it reports tokens[k + 1] of context. */
typedef struct {
    fake_chat *srv;
    const int *tokens;
} growth;

static cJSON *grow(int k, const cJSON *body, void *ctx) {
    (void)body;
    const growth *g = ctx;
    char *usage = fmt("{'prompt_tokens': %d, 'completion_tokens': 1}", g->tokens[k + 1]);
    fake_usage(g->srv, usage);
    free(usage);
    return t_bash("true");
}

static int hints(const cJSON *body) {
    int n = 0;
    for (const char *p = t_dump(body); (p = strstr(p, FOLD_HINT)); p++) n++;
    return n;
}

TEST(a_model_past_half_its_window_is_told_once_that_it_can_fold) {
    static const int tokens[] = {4000, 4999, 5250, 6000, 3000, 5000, 5100};
    enum { N = sizeof tokens / sizeof *tokens };
    static const int want[N] = {0, 0, 0, 1, 1, 1, 2};       /* in request k: said after an earlier answer */
    fake_chat *srv = FAKE("{}", "{}", "{}", "{}", "{}", "{}", "{'content': 'ok'}");
    growth g = {srv, tokens};
    fake_usage(srv, "{'prompt_tokens': 4000, 'completion_tokens': 1}");
    for (int k = 0; k < N - 1; k++) fake_on(srv, k, grow, &g);
    settings_with(srv, "{'model': 'm', 'context_window': 10000}");
    EXPECT_EXIT(BAREC("-p", "do it"), 0);
    REQUIRE(fake_count(srv) == N);
    for (int k = 0; k < N; k++) EXPECT_INT_EQ(hints(fake_request(srv, k)), want[k]);
    const cJSON *messages = cJSON_GetObjectItem(fake_request(srv, 3), "messages");
    int n = cJSON_GetArraySize(messages);
    /* before the status line, so that folding the turn takes the hint with it */
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(messages, n - 2), "content"),
                  "[harness] the context is 52% full; there is still room. If finished turns are no longer needed in "
                  "full, you can fold them into a summary (the context skill says how).");
    EXPECT(starts_with(jstr(cJSON_GetArrayItem(messages, n - 1), "content"), "[harness] turn 3 | context 5,250 / "));
    fake_stop(srv);
}

TEST(a_hint_from_the_last_answer_waits_for_the_next_message) {
    fake_chat *srv = FAKE("{'content': 'one'}", "{'content': 'two'}");
    fake_usage(srv, "{'prompt_tokens': 9000, 'completion_tokens': 1}");
    settings_with(srv, "{'model': 'm', 'context_window': 10000}");
    EXPECT_EXIT(BAREC("-p", "a"), 0);
    EXPECT_EXIT(BAREC("-c", "-p", "b"), 0);
    EXPECT_INT_EQ(hints(fake_request(srv, 1)), 1);
    EXPECT_CONTAINS(t_dump(fake_request(srv, 1)), "the context is 90% full. If");       /* no room is promised */
    fake_stop(srv);
}

TEST(without_a_known_window_nothing_is_suggested) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'true'}]]}", "{'content': 'ok'}");
    fake_usage(srv, "{'prompt_tokens': 900000, 'completion_tokens': 1}");
    settings_with(srv, "{'model': 'm'}");
    EXPECT_EXIT(BAREC("-p", "a"), 0);
    EXPECT_INT_EQ(hints(fake_request(srv, 1)), 0);
    fake_stop(srv);
}

TEST(fold_hint_percent_moves_the_suggestion_or_turns_it_off) {
    static const struct {
        const char *percent;
        int want;
    } cases[] = {{"80", 0}, {"70", 1}, {"0", 0}, {"null", 1}};      /* at 75%; null is the default */
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'true'}]]}", "{'content': 'ok'}");
        fake_usage(srv, "{'prompt_tokens': 7500, 'completion_tokens': 1}");
        char *more = fmt("{'model': 'm', 'context_window': 10000, 'fold_hint_percent': %s}", cases[i].percent);
        settings_with(srv, more);
        EXPECT_EXIT(BAREC("-p", "a"), 0);
        EXPECT_INT_EQ(hints(fake_request(srv, 1)), cases[i].want);
        free(more);
        fake_stop(srv);
    }
}
