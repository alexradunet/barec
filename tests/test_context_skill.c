/* The context skill built into the binary, and `barec fold`, which the model runs through the bash tool. */
#include "t.h"

#include <sys/stat.h>
#include <unistd.h>

static void skill(const char *root, const char *name, const char *front) {
    char *path = fmt("%s/%s/SKILL.md", root, name), *text = fmt("---\n%s\n---\nBody of %s.\n", front, name);
    t_write(path, text);
    free(path);
    free(text);
}

static bool same_file(const char *a, const char *b) {
    size_t na = 0, nb = 0;
    char *x = read_file(a, &na), *y = read_file(b, &nb);
    bool same = x && y && na == nb && !memcmp(x, y, na);
    free(x);
    free(y);
    return same;
}

TEST(the_context_skill_is_built_in_and_written_where_the_model_can_read_it) {
    t_result r = BAREC("skills");
    EXPECT_EXIT(r, 0);
    EXPECT_CONTAINS(r.out, "context  Keep transcript.json small by folding finished turns");
    EXPECT_CONTAINS(r.out, "(built in)");
    char *path = path_join(t_home(), "builtin-skills/context/SKILL.md");
    char *source = t_root_path("skills/context/SKILL.md");
    EXPECT(same_file(path, source));
    t_write(path, "stale");
    EXPECT_EXIT(BAREC("skills"), 0);
    EXPECT(same_file(path, source));
}

TEST(the_memory_skill_is_built_in_beside_it) {
    t_result r = BAREC("skills");
    EXPECT_EXIT(r, 0);
    EXPECT_CONTAINS(r.out, "memory  Keep what later sessions will need in your memory folder");
    char *path = path_join(t_home(), "builtin-skills/memory/SKILL.md");
    EXPECT(same_file(path, t_root_path("skills/memory/SKILL.md")));
}

TEST(a_built_in_skill_that_cannot_be_written_is_not_listed) {
    if (geteuid() == 0) return;                     /* root can write into a read-only folder */
    char *folder = path_join(t_home(), "builtin-skills");
    mkdir_p(folder, 0755);
    chmod(folder, 0555);
    fake_chat *srv = FAKE("{'content': 'ok'}");
    t_result r = BAREC("-p", "hi", "--api-base", fake_base(srv));
    chmod(folder, 0755);
    EXPECT_EXIT(r, 0);
    EXPECT_LACKS(t_content(fake_request(srv, 0), 1), "builtin-skills");
    EXPECT_LACKS(t_content(fake_request(srv, 0), 1), "<skills>");
    const char *said = strstr(r.err, "barec: cannot write ");
    REQUIRE(said);
    EXPECT_CONTAINS(said, "builtin-skills/context/SKILL.md: Permission denied");
    EXPECT(!strstr(said + 1, "barec: cannot write "));      /* once, however often skills are looked for */
    fake_stop(srv);
}

TEST(a_skill_named_context_replaces_the_built_in_one) {
    char *mine = path_join(t_home(), "skills");
    skill(mine, "context", "name: context\ndescription: my own folding");
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(BAREC("-p", "hi", "--api-base", fake_base(srv)), 0);
    const char *first = t_content(fake_request(srv, 0), 1);
    char *line = fmt("- context: my own folding (%s/context/SKILL.md)", mine);
    EXPECT_CONTAINS(first, line);
    EXPECT_LACKS(first, "builtin-skills/context");
    EXPECT_LACKS(BAREC("skills").out, "builtin-skills/context");
    fake_stop(srv);
    skill(mine, "context", "name: context\ndescription: off\ndisable-model-invocation: true");
    srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(BAREC("-p", "hi", "--api-base", fake_base(srv)), 0);
    EXPECT_LACKS(t_content(fake_request(srv, 0), 1), "- context:");
    fake_stop(srv);
}

static cJSON *fold_two(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body, (void)ctx;
    char *d = t_last_session(), *command =
        fmt("barec fold %s/transcript.json 2 - <<'EOF'\nhello.txt holds hello; left: nothing\nEOF", d);
    cJSON *entry = t_bash(command);
    free(d);
    free(command);
    return entry;
}

TEST(fold_puts_a_summary_in_place_of_the_finished_turns) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo one'}]]}",
                          "{'tool_calls': [['bash', {'command': 'echo two'}]]}", "{}", "{'content': 'ok'}");
    fake_on(srv, 2, fold_two, NULL);
    t_opts opts = {.env = (const char *const[]){t_barec_on_path(), NULL}};
    EXPECT_EXIT(BAREC_IN(&opts, "-p", "do it", "--api-base", fake_base(srv)), 0);
    const cJSON *sent = fake_request(srv, 3);
    EXPECT_STR_EQ(t_roles(sent), "system,user,user,assistant,tool,user,user");
    EXPECT(ends_with(t_content(sent, 1), "do it\n"));
    EXPECT_STR_EQ(t_content(sent, 2), "[summary of turns 1-2]\nhello.txt holds hello; left: nothing");
    EXPECT(starts_with(t_content(sent, 4), "fold: 7 -> 2 items"));
    EXPECT(starts_with(t_content(sent, 5), "[harness] loaded your edited transcript.json (7 -> 2 items"));
    EXPECT(starts_with(t_content(sent, 6), "[harness] turn 3 | "));
    fake_stop(srv);
}

static cJSON *fold_missing_turn(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body, (void)ctx;
    char *d = t_last_session(), *command = fmt("echo x | barec fold %s/transcript.json 7 -", d);
    cJSON *entry = t_bash(command);
    free(d);
    free(command);
    return entry;
}

TEST(fold_refuses_a_turn_without_a_status_line) {
    fake_chat *srv = FAKE("{}", "{'content': 'ok'}");
    fake_on(srv, 0, fold_missing_turn, NULL);
    t_opts opts = {.env = (const char *const[]){t_barec_on_path(), NULL}};
    EXPECT_EXIT(BAREC_IN(&opts, "-p", "do it", "--api-base", fake_base(srv)), 0);
    const cJSON *sent = fake_request(srv, 1);
    EXPECT_CONTAINS(t_content(sent, -2), "barec fold: no status line for turn 7");
    EXPECT_LACKS(t_dump(cJSON_GetObjectItem(sent, "messages")), "loaded your edited");
    fake_stop(srv);
}

TEST(fold_wants_a_transcript_a_turn_and_a_summary) {
    char *t = t_path("transcript.json");
    t_write(t, "{\"items\": [{\"role\": \"user\", \"content\": \"task\"}, "
               "{\"role\": \"user\", \"content\": \"[harness] turn 1 | x\"}]}");
    t_opts s = {.input = "s"}, blank = {.input = " \n"};
    EXPECT_INT_EQ(BAREC_IN(&s, "fold", t, "one", "-").status, 64);
    t_result r = BAREC_IN(&blank, "fold", t, "1", "-");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "the summary (-) is empty");
    r = BAREC_IN(&s, "fold", t, "1", "-");
    EXPECT_EXIT(r, 0);
    EXPECT_CONTAINS(r.out, "fold: 2 -> 2 items");
    cJSON *items = cJSON_GetObjectItem(json_load_file(t), "items");
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(items, 0), "content"), "task");
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(items, 1), "content"), "[summary of turns 1-1]\ns");
    EXPECT_INT_EQ(cJSON_GetArraySize(items), 2);
}
