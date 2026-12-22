/* The interactive session, driven through a pseudo-terminal as a person drives it. */
#include "t.h"

#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#define END "\n\n> "                    /* a finished turn: the prompt is back; read with t_expect_before */

/* Ctrl-D at the next prompt. */
static void leave(t_term *t) {
    t_expect(t, "> ", 0);
    t_send(t, "\x04");
    EXPECT_INT_EQ(t_term_wait(t, 0), 0);
}

/* $BAREC_HOME/config.json trusting folder, with the server's address. */
static void trust_with(const char *folder, fake_chat *srv) {
    char *more = fmt("{'api_base': '%s'}", fake_base(srv));
    t_trust(folder, more);
    free(more);
}

static t_term *in(const char *cwd, const char *const *env) {
    t_opts opts = {.cwd = cwd, .env = env};
    return TERM_START0(&opts);
}

static int osc_query_count(const t_term *t) {
    static const char query[] = "\x1b]11;?\x1b\\";
    int count = 0;
    const char *raw = t_term_raw(t), *at = raw;
    while ((at = strstr(at, query))) count++, at += sizeof query - 1;
    return count;
}

/* The person's messages in a transcript, without harness notes, joined by "\n---\n". */
static char *asked(const char *d) {
    strlist out = {0};
    for (const cJSON *m = t_transcript(d)->child; m; m = m->next) {
        const char *c = jstr(m, "content");
        if (!strcmp(jstr(m, "role"), "user") && c && !starts_with(c, "[harness]")) sl_add(&out, c);
    }
    return sl_join(&out, "\n---\n");
}

static char *said_by_assistant(const char *d) {
    strlist out = {0};
    for (const cJSON *m = t_transcript(d)->child; m; m = m->next)
        if (!strcmp(jstr(m, "role"), "assistant")) sl_add(&out, jstr(m, "content"));
    return sl_join(&out, ",");
}

static const char *last_user(const cJSON *body) {
    const char *text = NULL;
    for (const cJSON *m = cJSON_GetObjectItem(body, "messages")->child; m; m = m->next)
        if (!strcmp(jstr(m, "role"), "user")) text = jstr(m, "content");
    return text;
}

TEST(a_conversation) {
    fake_chat *srv = FAKE("{'content': 'Looking now.', 'tool_calls': [['bash', {'command': 'echo from-bash'}]]}",
                          "{'content': 'It says hi.'}", "{'content': 'Second answer.'}");
    char *more = fmt("{'api_base': '%s', 'context_window': 8192}", fake_base(srv));
    t_trust(t_tmp(), more);
    free(more);
    t_term *t = in(NULL, NULL);
    char *banner = fmt("barec %s \xc2\xb7 test-model \xc2\xb7 %s", BAREC_VERSION, t_tmp());
    t_expect(t, banner, 0);
    t_expect(t, "> ", 0);
    t_line(t, "/stats");
    EXPECT_CONTAINS(t_expect(t, "> ", 0), "The model, context and tokens are shown after each turn.");
    t_line(t, "what does it say?");
    char *shown = t_expect_before(t, END, 0);
    EXPECT_CONTAINS(shown, "Looking now.");
    EXPECT_CONTAINS(shown, "$ echo from-bash");
    EXPECT_CONTAINS(shown, "  from-bash");
    EXPECT_CONTAINS(shown, "It says hi.");
    EXPECT_CONTAINS(shown, "test-model \xc2\xb7 context 1.0K/8.2K (12%)");
    t_expect(t, "> ", 0);
    t_line(t, "and again");
    EXPECT_CONTAINS(t_expect_before(t, END, 0), "Second answer.");
    t_expect(t, "> ", 0);
    t_send(t, "\x04");                                  /* Ctrl-D */
    EXPECT_INT_EQ(t_term_wait(t, 0), 0);
    char *d = t_last_session();
    REQUIRE(d);
    const cJSON *first = fake_request(srv, 0), *last = fake_request(srv, 2);
    cJSON *said = json_load_file(t_root_path("tests/golden/text.json"));   /* the wording recorded in tests/golden */
    char *transcript = path_join(d, "transcript.json"), *kept = path_join(d, "prompt.md");
    char *prompt = fmt("%s%s", t_read(t_root_path("prompt.md")), jstr(said, "interactive_note"));
    char *with_path = str_replace(prompt, "{transcript_path}", transcript);
    EXPECT(!path_exists(kept));                         /* the binary has it; a session does not keep a copy */
    EXPECT_STR_EQ(t_content(first, 0), str_replace(with_path, "{image_part}", "an image_url part"));
    char *context = fmt("%swhat does it say?", t_golden("context/bare.txt"));
    EXPECT_STR_EQ(t_content(first, 1), context);
    EXPECT_STR_EQ(last_user(last), "and again");
    cJSON *cfg = json_load_file(path_join(d, "config.json")), *meta = t_state(d);
    EXPECT(cJSON_IsTrue(cJSON_GetObjectItem(meta, "interactive")));
    EXPECT(cJSON_IsNull(cJSON_GetObjectItem(cfg, "max_turns")));
    EXPECT(!cJSON_GetObjectItem(cfg, "progress_updates"));
    EXPECT_STR_EQ(jstr(meta, "status"), "done");
    EXPECT_INT_EQ(jnum(meta, "turn", 0), 3);
    char *questions = asked(d);
    EXPECT(ends_with(questions, "what does it say?\n---\nand again"));
    EXPECT_STR_EQ(t_names(d), "config.json, lock, log, state.json, transcript.json");
    t_result listed = BAREC("sessions");
    EXPECT_EXIT(listed, 0);
    char *start = fmt("%s  ", path_base(d));
    EXPECT(starts_with(listed.out, start) && ends_with(listed.out, "  what does it say?\n"));
    EXPECT(!strchr(listed.out, '\n') || strchr(listed.out, '\n')[1] == 0);   /* one line */
    fake_stop(srv);
}

TEST(a_small_window_is_noted_once_and_a_large_one_not) {
    static const struct {
        const char *window;
        bool noted;
    } cases[] = {{"8192", true}, {"131072", false}, {"null", false}};
    for (int i = 0; i < 3; i++) {
        fake_chat *srv = FAKE_EMPTY();
        char *more = fmt("{'api_base': '%s', 'context_window': %s}", fake_base(srv), cases[i].window);
        t_trust(t_tmp(), more);
        free(more);
        t_term *t = in(NULL, NULL);
        char *shown = t_expect(t, "> ", 0);
        EXPECT(cases[i].noted == (strstr(shown, "context window 8,192 tokens: barec is meant for 128k or more") != 0));
        t_send(t, "\x04");
        EXPECT_INT_EQ(t_term_wait(t, 0), 0);
        /* said once at most: without that one note, the screen never mentions it */
        const char *note = "barec is meant for 128k or more", *screen = t_screen(t), *at = strstr(screen, note);
        char *rest = at ? fmt("%.*s%s", (int)(at - screen), screen, at + strlen(note)) : xstrdup(screen);
        EXPECT_LACKS(rest, "128k");
        t_term_close(t);
        fake_stop(srv);
    }
}

TEST(first_message_on_the_command_line) {
    fake_chat *srv = FAKE("{'content': 'Fixed.'}");
    trust_with(t_tmp(), srv);
    t_term *t = TERM_START(NULL, "fix the failing test");
    t_expect(t, "> fix the failing test", 0);
    EXPECT_CONTAINS(t_expect_before(t, END, 0), "Fixed.");
    t_expect(t, "> ", 0);
    t_line(t, "/quit");
    EXPECT_INT_EQ(t_term_wait(t, 0), 0);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "</context>\n\nfix the failing test"));
    fake_stop(srv);
}

TEST(the_folder_is_asked_about_once) {
    fake_chat *srv = FAKE("{'content': 'ok'}", "{'content': 'ok'}");
    char *repo = t_path("repo"), *rules = path_join(repo, "AGENTS.md");
    mkdir_p(repo, 0755);
    EXPECT_EXIT(RUN(NULL, "git", "init", "-q", repo), 0);
    t_write(rules, "Project rules here.\n");
    t_opts there = {.cwd = repo};
    t_term *t = TERM_START(&there, "--api-base", fake_base(srv));
    char *shown = t_expect(t, "[y/n] ", 0);
    EXPECT_CONTAINS(shown, "Do you trust the files in this folder?");
    EXPECT_CONTAINS(shown, repo);
    EXPECT_CONTAINS(shown, "no sandbox");
    t_line(t, "y");
    t_expect(t, "> ", 0);
    t_line(t, "hello");
    t_expect_before(t, END, 0);
    leave(t);
    EXPECT_CONTAINS(t_content(fake_request(srv, 0), 1), "Project rules here.");
    char *want = fmt("{'%s': 'trusted'}", repo);
    EXPECT_JSON_EQ(cJSON_GetObjectItem(json_load_file(path_join(t_home(), "config.json")), "projects"), want);
    t_term *again = TERM_START(&there, "--api-base", fake_base(srv));
    EXPECT_LACKS(t_expect(again, "> ", 0), "Do you trust");
    t_send(again, "\x04");
    EXPECT_INT_EQ(t_term_wait(again, 0), 0);
    fake_stop(srv);
}

TEST(saying_no_keeps_the_instructions_out) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    char *rules = t_path("AGENTS.md");
    t_write(rules, "Project rules here.\n");
    t_term *t = TERM_START(NULL, "--api-base", fake_base(srv));
    t_expect(t, "[y/n] ", 0);
    t_line(t, "n");
    t_expect(t, "> ", 0);
    t_line(t, "hello");
    t_expect_before(t, END, 0);
    EXPECT_LACKS(t_content(fake_request(srv, 0), 1), "Project rules here.");
    char *want = fmt("{'%s': 'untrusted'}", t_tmp());
    EXPECT_JSON_EQ(cJSON_GetObjectItem(json_load_file(path_join(t_home(), "config.json")), "projects"), want);
    t_line(t, "/status");
    EXPECT_CONTAINS(t_expect(t, "now  ", 0), "(not trusted: its AGENTS.md and skills are left out)");
    t_term_close(t);
    fake_stop(srv);
}

TEST(backing_out_of_the_question_starts_nothing) {
    t_term *t = in(NULL, NULL);
    t_expect(t, "[y/n] ", 0);
    t_send(t, "\x04");
    EXPECT_INT_EQ(t_term_wait(t, 0), 0);
    EXPECT(!t_last_session());
}

TEST(ctrl_c_stops_the_turn_and_the_session_goes_on) {
    char *pid = t_path("pid"), *script = fmt("{'tool_calls': [['bash', {'command': 'echo $$ > %s; sleep 60'}]]}", pid);
    fake_chat *srv = FAKE(script, "{'content': 'Understood.'}");
    trust_with(t_tmp(), srv);
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_line(t, "run it");
    t_expect(t, "$ echo $$", 0);
    double deadline = mono_s() + 10;
    while (!path_exists(pid) && mono_s() < deadline) sleep_s(0.05);
    t_send(t, "\x03");
    t_expect(t, "Interrupted \xc2\xb7 tell the model what to do instead", 0);
    t_expect(t, "> ", 0);
    t_line(t, "never mind");
    EXPECT_CONTAINS(t_expect_before(t, END, 0), "Understood.");
    const cJSON *sent = fake_request(srv, 1);
    EXPECT_JSON_EQ(t_message(sent, 3), "{'role': 'tool', 'tool_call_id': 'call_0_0', 'content': '[interrupted by the "
                                       "user before this finished]'}");
    EXPECT_STR_EQ(t_content(sent, 4), "[harness] the user interrupted your previous turn.");
    EXPECT_STR_EQ(t_content(sent, 5), "never mind");
    leave(t);
    fake_stop(srv);
}

TEST(a_turn_that_cannot_be_saved_stops_and_the_session_says_so) {
    if (geteuid() == 0) return;                     /* root can write into a read-only folder */
    char *second = t_path("second");
    char *script = fmt("{'tool_calls': [['bash', {'command': 'chmod 555 \\\"%s\\\"/sessions/*'}], "
                       "['bash', {'command': 'touch %s'}]]}", t_home(), second);
    fake_chat *srv = FAKE(script, "{'content': 'never'}");
    trust_with(t_tmp(), srv);
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_line(t, "go");
    char *shown = t_expect_before(t, END, 0);
    char *d = t_last_session();
    chmod(d, 0755);
    EXPECT_CONTAINS(shown, "error: cannot write");
    EXPECT_CONTAINS(shown, "The command ran, but its result could not be saved");
    EXPECT_INT_EQ(fake_count(srv), 1);
    EXPECT(!path_exists(second));
    leave(t);
    fake_stop(srv);
}

TEST(ctrl_c_at_the_prompt_clears_the_line) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    trust_with(t_tmp(), srv);
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_send(t, "half a thought");
    t_expect(t, "half a thought", 0);
    t_send(t, "\x03");
    t_expect(t, "^C", 0);
    t_expect(t, "> ", 0);
    t_send(t, "\x03");
    t_expect(t, "(Ctrl-D or /quit leaves)", 0);
    t_expect(t, "> ", 0);
    t_line(t, "whole thought");
    t_expect_before(t, END, 0);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "\n\nwhole thought"));
    leave(t);
    fake_stop(srv);
}

TEST(lines_typed_while_the_model_works_are_read_when_it_is_done) {
    /* Typed ahead, as in a shell: the terminal keeps the lines, and the prompt reads them in order after the turn. */
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'sleep 1.5; echo slept'}]]}", "{'content': 'First.'}",
                          "{'content': 'Second.'}");
    trust_with(t_tmp(), srv);
    t_term *t = in(NULL, NULL);
    struct winsize ws = {.ws_col = 40, .ws_row = 12};
    REQUIRE(ioctl(t_term_fd(t), TIOCSWINSZ, &ws) == 0);
    t_expect(t, "> ", 0);
    t_line(t, "start");
    t_expect(t, "$ sleep 1.5", 0);
    const char *typed = " /not-a-command but a message long enough to wrap across the "
                        "terminal and keep its wrap-suffix";
    t_line(t, "/status");
    t_line(t, typed);
    char *before = t_expect(t, "First.", 0);
    EXPECT_LACKS(before, "/status");                 /* kernel echo cannot collide with the response */
    EXPECT_LACKS(before, "wrap-suffix");
    char *after = t_expect(t, "Second.", 0);         /* readline shows the buffered lines when it reads them */
    EXPECT_CONTAINS(after, "session  ");
    EXPECT_CONTAINS(after, "wrap-suffix");
    EXPECT_INT_EQ(fake_count(srv), 3);
    EXPECT_STR_EQ(last_user(fake_request(srv, 2)), typed + 1);
    char *questions = asked(t_last_session());
    EXPECT(ends_with(questions, "start\n---\n/not-a-command but a message long enough to wrap across the terminal and "
                               "keep its wrap-suffix"));
    EXPECT_INT_EQ(strstr(questions, "\n---\n") == strrchr(questions, '\n') - 4, 1);    /* two messages */
    leave(t);
    fake_stop(srv);
}

TEST(commands_about_the_session) {
    fake_chat *srv = FAKE("{'content': 'ok'}", "{'content': 'again'}");
    trust_with(t_tmp(), srv);
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_line(t, "/help");
    char *shown = t_expect(t, "Ctrl-D leaves", 0);
    static const char *const names[] = {"/fork", "/edit", "/new", "/resume", "/rename", "/status", "/help", "/quit"};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        char *entry = fmt("  %s ", names[i]);
        EXPECT_CONTAINS(shown, entry);
    }
    static const char *const absent[] = {"/model", "/effort", "/export", "!command"};
    for (size_t i = 0; i < 4; i++) EXPECT_LACKS(shown, absent[i]);
    t_line(t, "hello");
    t_expect_before(t, END, 0);
    char *d = t_last_session();
    t_line(t, "/status");
    shown = t_expect(t, "session in", 0);
    char *session = fmt("session  %s", d), *folder = fmt("folder   %s\n", t_tmp());
    char *server = fmt("server   %s", fake_base(srv));
    EXPECT_CONTAINS(shown, session);
    EXPECT_CONTAINS(shown, folder);
    EXPECT_CONTAINS(shown, server);
    EXPECT_CONTAINS(shown, "key      none");
    t_line(t, "again");
    t_expect_before(t, END, 0);
    t_line(t, "/rename a better name");
    t_expect(t, "Renamed to a better name", 0);
    EXPECT_STR_EQ(jstr(t_state(d), "title"), "a better name");
    t_line(t, "/rename");
    t_expect(t, "/rename needs the title", 0);
    static const char *const gone[] = {"/usage", "/skills", "/context", "/exit", "/clear", "/branch", "/model",
                                       "/effort", "/export"};
    for (size_t i = 0; i < sizeof gone / sizeof *gone; i++) {
        t_line(t, gone[i]);
        char *said = fmt("No command %s (/help lists them", gone[i]);
        t_expect(t, said, 0);
    }
    t_line(t, "/quit");
    EXPECT_INT_EQ(t_term_wait(t, 0), 0);
    EXPECT_INT_EQ(fake_count(srv), 2);
    fake_stop(srv);
}

TEST(new_resume_and_fork) {
    fake_chat *srv = FAKE("{'content': 'one'}", "{'content': 'two'}", "{'content': 'three'}", "{'content': 'four'}");
    trust_with(t_tmp(), srv);
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_line(t, "first session");
    t_expect_before(t, END, 0);
    sleep_s(1.1);                                   /* session ids have one-second stamps */
    t_line(t, "/new");
    t_expect(t, "/help lists the commands", 0);
    t_expect(t, "> ", 0);
    t_line(t, "second session");
    t_expect_before(t, END, 0);
    strlist dirs = {0};
    t_sessions(&dirs);
    REQUIRE(dirs.n == 2);
    char *old = dirs.v[0];
    EXPECT_LACKS(t_dump(fake_request(srv, 1)), "first session");
    t_line(t, "/resume");
    char *shown = t_expect(t, "/resume N switches to one", 0);
    EXPECT_CONTAINS(shown, "  1  ");
    EXPECT_CONTAINS(shown, "second session  (this one)");
    EXPECT_CONTAINS(shown, "  2  ");
    EXPECT_CONTAINS(shown, "first session");
    t_line(t, "/resume 2");
    char *resumed = fmt("resumed %s (3 items): first session", path_base(old));
    t_expect(t, resumed, 0);
    t_expect(t, "> ", 0);
    t_line(t, "back here");
    t_expect_before(t, END, 0);
    strlist answers = {0};
    for (const cJSON *m = cJSON_GetObjectItem(fake_request(srv, 2), "messages")->child; m; m = m->next)
        if (!strcmp(jstr(m, "role"), "assistant")) sl_add(&answers, jstr(m, "content"));
    EXPECT_STR_EQ(sl_join(&answers, ","), "one");
    EXPECT_STR_EQ(last_user(fake_request(srv, 2)), "back here");
    sleep_s(1.1);
    t_line(t, "/fork");
    char *forked = fmt("Forked %s into ", path_base(old));
    t_expect(t, forked, 0);
    t_expect(t, "> ", 0);
    t_line(t, "in the copy");
    t_expect_before(t, END, 0);
    leave(t);
    char *copy = t_last_session();
    REQUIRE(strcmp(copy, old) && strcmp(copy, dirs.v[1]));
    EXPECT_STR_EQ(jstr(t_state(copy), "title"), "first session (branch)");
    EXPECT_STR_EQ(said_by_assistant(copy), "one,three,four");
    EXPECT_STR_EQ(said_by_assistant(old), "one,three");
    fake_stop(srv);
}

TEST(continue_and_resume_flags) {
    fake_chat *srv = FAKE("{'content': 'one'}", "{'content': 'two'}", "{'content': 'three'}");
    trust_with(t_tmp(), srv);
    t_term *t = TERM_START(NULL, "hello");
    t_expect(t, "> hello", 0);
    t_expect_before(t, END, 0);
    leave(t);
    char *d = t_last_session();
    t = TERM_START(NULL, "-c");
    char *resumed = fmt("resumed %s (3 items): hello", path_base(d));
    t_expect(t, resumed, 0);
    t_expect(t, "> ", 0);
    t_line(t, "more");
    t_expect_before(t, END, 0);
    leave(t);
    EXPECT_STR_EQ(last_user(fake_request(srv, 1)), "more");
    strlist all = {0};
    t_sessions(&all);
    EXPECT_INT_EQ(all.n, 1);
    sleep_s(1.1);
    t = TERM_START(NULL, "--resume", path_base(d), "--fork", "--api-base", t_closed_base());
    char *shown = t_expect(t, "> ", 0), *forked = fmt("Forked %s into ", path_base(d));
    EXPECT_CONTAINS(shown, forked);
    EXPECT_CONTAINS(shown, "Ignored for a resumed session: --api-base.");
    t_line(t, "in a copy");
    EXPECT_CONTAINS(t_expect_before(t, END, 0), "three");
    leave(t);
    strlist now = {0};
    t_sessions(&now);
    EXPECT_INT_EQ(now.n, 2);
    t_term *missing = TERM_START(NULL, "--resume", "nope");
    EXPECT_INT_EQ(t_term_wait(missing, 0), 64);
    EXPECT_CONTAINS(t_screen(missing), "No single session matches 'nope'.");
    fake_stop(srv);
}

TEST(messages_that_are_commands_and_lines_that_are_not) {
    fake_chat *srv = FAKE("{'content': 'one'}", "{'content': 'two'}");
    trust_with(t_tmp(), srv);
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_line(t, "/review the parser");
    t_expect(t, "No command /review (/help lists them; start the line with a space to send it as a message).", 0);
    t_line(t, "!rm -rf build");                    /* the retired shortcut is not handed to the model to run */
    t_expect(t, "No ! shortcut: run commands in your own shell", 0);
    t_expect(t, "> ", 0);
    t_line(t, " /status is what I typed");
    t_expect_before(t, END, 0);
    EXPECT_INT_EQ(fake_count(srv), 1);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "</context>\n\n/status is what I typed"));
    leave(t);
    fake_stop(srv);
}

TEST(edit_command_opens_the_transcript_in_the_editor) {
    fake_chat *srv = FAKE("{'content': 'A long answer.'}", "{'content': 'ok'}");
    trust_with(t_tmp(), srv);
    /* shortens the answer in place, as a person would in an editor */
    char *editor = t_path("editor.sh");
    t_stub(t_tmp(), "editor.sh", "sed 's/\"A long answer\\.\"/\"Short.\"/' \"$1\" > \"$1.new\" && cat \"$1.new\" > "
                                 "\"$1\" && rm \"$1.new\"");
    char *env = fmt("EDITOR=%s", editor);
    t_term *t = in(NULL, (const char *const[]){env, NULL});
    t_expect(t, "> ", 0);
    t_line(t, "hello");
    t_expect_before(t, END, 0);
    t_line(t, "/edit");
    t_expect(t, "an edited transcript is loaded with your next message", 0);
    t_expect(t, "> ", 0);
    t_line(t, "go on");
    EXPECT_CONTAINS(t_expect_before(t, END, 0), "context edited: ");
    const cJSON *sent = fake_request(srv, 1);
    EXPECT_JSON_EQ(t_message(sent, 2), "{'role': 'assistant', 'content': 'Short.'}");
    EXPECT_STR_EQ(t_content(sent, -2), "[harness] loaded your edited transcript.json (3 -> 3 items).");
    EXPECT_STR_EQ(t_content(sent, -1), "go on");
    leave(t);
    fake_stop(srv);
}

TEST(an_error_is_said_and_the_session_stays) {
    fake_chat *srv = FAKE("{'error': 404, 'payload': {'error': {'message': 'no such model'}}}",
                          "{'content': 'better'}");
    trust_with(t_tmp(), srv);
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_line(t, "hello");
    t_expect(t, "error: 127.0.0.1 does not know the model test-model or the address (HTTP 404): no such model.", 0);
    t_expect(t, "> ", 0);
    t_line(t, "again");
    EXPECT_CONTAINS(t_expect_before(t, END, 0), "better");
    leave(t);
    fake_stop(srv);
}

TEST(needs_a_terminal) {
    t_opts piped = {.input = "hello\n"};
    t_result r = t_barec(&piped, (const char *const[]){NULL});
    EXPECT_EXIT(r, 64);
    EXPECT_STR_EQ(r.err, "The interactive session needs a terminal; use `barec -p \"<task>\"` for scripts.\n");
}

TEST(an_open_session_has_one_owner_even_while_it_waits_at_the_prompt) {
    fake_chat *srv = FAKE("{'content': 'one'}", "{'content': 'two'}", "{'content': 'three'}");
    trust_with(t_tmp(), srv);
    t_term *a = TERM_START(NULL, "first");
    t_expect(a, "> first", 0);
    t_expect_before(a, END, 0);
    t_expect(a, "> ", 0);                           /* idle, and still holding the session */
    char *d = t_last_session();
    t_term *b = TERM_START(NULL, "--resume", path_base(d));
    EXPECT_INT_EQ(t_term_wait(b, 0), 75);
    char *busy_text = fmt("session %s is open in another barec; close it there first", path_base(d));
    EXPECT_CONTAINS(t_screen(b), busy_text);
    t_result busy = BAREC("-p", "more", "-c");
    EXPECT_EXIT(busy, 75);
    char *open_elsewhere = fmt("session %s is open in another barec", path_base(d));
    EXPECT_CONTAINS(busy.err, open_elsewhere);
    EXPECT_INT_EQ(fake_count(srv), 1);
    EXPECT_INT_EQ(BAREC("sessions", "rm", path_base(d), "-y").status, 75);
    EXPECT(is_dir(d));
    t_line(a, "/rename shared title");
    t_expect(a, "Renamed to shared title", 0);
    EXPECT_STR_EQ(jstr(t_state(d), "title"), "shared title");
    EXPECT_INT_EQ(jnum(t_state(d), "turn", 0), 1);
    t_line(a, "second");
    t_expect_before(a, END, 0);
    leave(a);
    EXPECT_EXIT(BAREC("-p", "third", "-c"), 0);     /* closed: free for the next one */
    EXPECT_INT_EQ(fake_count(srv), 3);
    fake_stop(srv);
}

TEST(switching_to_a_session_that_is_open_elsewhere_keeps_this_one) {
    fake_chat *srv = FAKE("{'content': 'one'}", "{'content': 'two'}", "{'content': 'three'}");
    trust_with(t_tmp(), srv);
    t_term *a = TERM_START(NULL, "first");
    t_expect(a, "> first", 0);
    t_expect_before(a, END, 0);
    sleep_s(1.1);                                   /* session ids have one-second stamps */
    t_term *b = TERM_START(NULL, "second");
    t_expect(b, "> second", 0);
    t_expect_before(b, END, 0);
    strlist dirs = {0};
    t_sessions(&dirs);
    REQUIRE(dirs.n == 2);
    const char *first = dirs.v[0];                  /* the older one is a's */
    char *line = fmt("/resume %s", path_base(first)), *busy = fmt("session %s is open in another barec; close it "
                                                                  "there first", path_base(first));
    t_line(b, line);
    t_expect(b, busy, 0);
    t_expect(b, "> ", 0);
    t_line(b, "still here");
    t_expect_before(b, END, 0);
    EXPECT_STR_EQ(last_user(fake_request(srv, 2)), "still here");
    EXPECT_LACKS(t_dump(fake_request(srv, 2)), "first");
    leave(a);
    leave(b);
    fake_stop(srv);
}

static cJSON *slow_ok(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body, (void)ctx;
    sleep_s(1.5);
    return J("{'content': 'ok'}");
}

TEST(a_long_turn_ends_without_a_bell) {
    /* The terminal is left alone; a notification is a wrapper's job (`barec; printf '\a'`). */
    fake_chat *srv = FAKE("{}");
    fake_on(srv, 0, slow_ok, NULL);
    char *more = fmt("{'api_base': '%s', 'notify': 'bell'}", fake_base(srv));
    t_trust(t_tmp(), more);
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_line(t, "go");
    t_expect_before(t, END, 0);
    leave(t);
    EXPECT(!strchr(t_screen(t), '\a'));
    fake_stop(srv);
}

TEST(tab_completes_a_folder_with_a_slash_and_no_space) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    trust_with(t_tmp(), srv);
    char *file = t_path("docsdir/a.md");
    t_write(file, "x");
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_send(t, "read @docsd\tZ\n");
    t_expect_before(t, END, 0);
    leave(t);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "read @docsdir/Z"));
    fake_stop(srv);
}

TEST(tab_completes_an_at_path) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    trust_with(t_tmp(), srv);
    char *file = t_path("docs/unique_notes.md");
    t_write(file, "x");
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_send(t, "read @docs/uniq\t");
    t_expect(t, "@docs/unique_notes.md", 0);
    t_send(t, "\n");
    t_expect_before(t, END, 0);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "read @docs/unique_notes.md"));
    leave(t);
    fake_stop(srv);
}

TEST(resuming_a_session_of_another_folder_moves_there) {
    fake_chat *srv = FAKE("{'content': 'one'}");
    char *a = t_path("a"), *b = t_path("b");
    mkdir_p(a, 0755);
    mkdir_p(b, 0755);
    char *both = fmt("{'api_base': '%s', 'projects': {'%s': 'trusted', '%s': 'trusted'}}", fake_base(srv), a, b);
    t_settings(both);
    t_opts in_a = {.cwd = a}, in_b = {.cwd = b};
    t_term *t = TERM_START(&in_a, "hello");
    t_expect(t, "> hello", 0);
    t_expect_before(t, END, 0);
    leave(t);
    char *d = t_last_session();
    t = TERM_START0(&in_b);
    t_expect(t, "> ", 0);
    char *line = fmt("/resume %s", path_base(d)), *resumed = fmt("resumed %s", path_base(d));
    t_line(t, line);
    char *shown = t_expect(t, resumed, 0);
    char *moved = fmt("This session works in %s: commands and @ files are from there now.", a);
    EXPECT_CONTAINS(shown, moved);
    leave(t);
    fake_stop(srv);
}

TEST(starting_with_a_session_of_another_folder_moves_there) {
    fake_chat *srv = FAKE("{'content': 'one'}");
    char *a = t_path("a"), *b = t_path("b"), *file = path_join(a, "only-in-a.txt");
    mkdir_p(b, 0755);
    t_write(file, "");
    char *both = fmt("{'api_base': '%s', 'projects': {'%s': 'trusted', '%s': 'trusted'}}", fake_base(srv), a, b);
    t_settings(both);
    t_opts in_a = {.cwd = a}, in_b = {.cwd = b};
    t_term *t = TERM_START(&in_a, "hello");
    t_expect(t, "> hello", 0);
    t_expect_before(t, END, 0);
    leave(t);
    char *d = t_last_session();
    t = TERM_START(&in_b, "--resume", path_base(d));
    char *shown = t_expect(t, "resumed ", 0), *folder = fmt("folder   %s\n", a);
    char *moved = fmt("This session works in %s: commands and @ files are from there now.", a);
    EXPECT_CONTAINS(shown, moved);
    t_expect(t, "> ", 0);
    t_line(t, "/status");
    t_expect(t, folder, 0);
    t_expect(t, "> ", 0);
    t_send(t, "@only\t");
    t_expect(t, "@only-in-a.txt", 0);
    t_send(t, "\x15");                                  /* Ctrl-U: an empty line again, for Ctrl-D */
    t_send(t, "\x04");
    EXPECT_INT_EQ(t_term_wait(t, 0), 0);
    fake_stop(srv);
}

TEST(ctrl_c_at_the_trust_question_leaves) {
    t_term *t = in(NULL, NULL);
    t_expect(t, "[y/n] ", 0);
    t_send(t, "y\x03");
    EXPECT_INT_EQ(t_term_wait(t, 0), 130);
    EXPECT(!t_last_session());
    char *config = path_join(t_home(), "config.json");
    EXPECT(!path_exists(config));                   /* nothing answered, nothing saved */
}

TEST(a_signal_that_ends_barec_gives_the_terminal_back) {
    fake_chat *srv = FAKE_EMPTY();
    trust_with(t_tmp(), srv);
    int sigs[] = {SIGTERM, SIGHUP};
    for (int i = 0; i < 2; i++) {
        t_term *t = in(NULL, NULL);
        t_expect(t, "> ", 0);
        struct termios tio;
        REQUIRE(tcgetattr(t_term_fd(t), &tio) == 0);
        EXPECT(!(tio.c_lflag & ICANON));            /* readline reads key by key */
        kill(t_term_pid(t), sigs[i]);
        EXPECT_INT_EQ(t_term_wait(t, 0), 128 + sigs[i]);
        REQUIRE(tcgetattr(t_term_fd(t), &tio) == 0);
        EXPECT((tio.c_lflag & ICANON) && (tio.c_lflag & ECHO));
        t_term_close(t);
    }
    fake_stop(srv);
}

TEST(a_fork_that_fails_says_so) {
    char *journal = path_join(t_home(), "sessions/20200101-000000-abcdef/journal.jsonl");
    t_write(journal, "");
    t_term *t = TERM_START(NULL, "--resume", "20200101-000000-abcdef", "--fork");
    EXPECT_INT_EQ(t_term_wait(t, 0), 1);
    EXPECT_CONTAINS(t_screen(t), "Could not fork session 20200101-000000-abcdef: session 20200101-000000-abcdef was "
                                 "written by");
}

TEST(thinking_and_command_output_can_be_hidden) {
    fake_chat *srv = FAKE("{'reasoning': 'pondering-it', 'content': 'Shown.', 'tool_calls': [['bash', {'command': "
                          "'echo from-bash'}]]}", "{'content': 'One.'}",
                          "{'reasoning': 'pondering-again', 'content': 'Two.', 'tool_calls': [['bash', {'command': "
                          "'echo again-bash'}]]}", "{'content': 'Three.'}");
    trust_with(t_tmp(), srv);
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_line(t, "first");
    char *shown = t_expect_before(t, END, 0);
    EXPECT_CONTAINS(shown, "pondering-it");
    EXPECT_CONTAINS(shown, "  from-bash");
    t_expect(t, "> ", 0);
    t_line(t, "/thinking off");
    EXPECT_CONTAINS(t_expect(t, "> ", 0), "Thinking is hidden.");
    t_line(t, "/tools brief");
    EXPECT_CONTAINS(t_expect(t, "> ", 0), "Commands: brief shows only the command.");
    t_line(t, "second");
    shown = t_expect_before(t, END, 0);
    EXPECT_LACKS(shown, "pondering-again");
    EXPECT_CONTAINS(shown, "Two.");
    EXPECT_CONTAINS(shown, "$ echo again-bash");
    EXPECT_LACKS(shown, "  again-bash");
    EXPECT_CONTAINS(shown, "2 lines of output");
    t_expect(t, "> ", 0);
    t_line(t, "/tools loud");
    EXPECT_CONTAINS(t_expect(t, "> ", 0), "/tools takes brief, tail or full");
    t_send(t, "\x04");
    EXPECT_INT_EQ(t_term_wait(t, 0), 0);
    fake_stop(srv);
}

TEST(a_color_terminal_keeps_the_conversation_at_the_margin) {
    fake_chat *srv = FAKE("{'reasoning': 'Thinking clearly.', 'content': 'Ok.', 'tool_calls': "
                          "[['bash', {'command': 'echo from-bash'}]]}", "{'content': 'Done.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", NULL}};
    t_term *t = TERM_START(&color, "hello there");
    char *shown = t_expect(t, "Done.", 0);
    EXPECT_CONTAINS(shown, "> hello there");
    EXPECT_CONTAINS(shown, "Thinking clearly.");
    EXPECT_CONTAINS(shown, "\n\nOk.");
    EXPECT_CONTAINS(shown, "[bash] echo from-bash");
    EXPECT_CONTAINS(shown, "  from-bash");
    EXPECT_CONTAINS(shown, "  [exit 0");
    EXPECT_LACKS(shown, "\xe2\x96\x8c");                  /* no decorative role rails or rules */
    EXPECT_LACKS(shown, "\xe2\x94\x8a");
    EXPECT_LACKS(shown, "\xe2\x94\x82");
    EXPECT_LACKS(shown, "\xe2\x94\x8c");
    EXPECT_LACKS(shown, "\xe2\x94\x94");
    EXPECT_LACKS(shown, "\xe2\x9d\xaf");
    EXPECT_LACKS(shown, "\xe2\x94\x80");
    t_expect(t, "> ", 0);
    t_send(t, "\x04");
    EXPECT_INT_EQ(t_term_wait(t, 0), 0);
    EXPECT_CONTAINS(t_screen(t), "> ");
    EXPECT_CONTAINS(t_screen(t), "working\xe2\x80\xa6");
    EXPECT_CONTAINS(t_screen(t), "running\xe2\x80\xa6");
    fake_stop(srv);
}

TEST(osc11_light_reply_selects_the_light_palette) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", NULL}};
    t_term *t = TERM_START0(&color);
    char *before = t_expect_raw(t, "\x1b]11;?\x1b\\", 2);
    free(before);
    t_send(t, "\x1b]11;rgb:ffff/");
    sleep_s(0.03);                                  /* a reply split across terminal reads */
    t_send(t, "ffff/ffff\x1b\\");
    t_expect(t, "> ", 2);
    t_line(t, "hello");
    t_expect(t, "Ok.", 2);
    EXPECT_CONTAINS(t_term_raw(t), "\033[0;38;5;25mOk.");
    EXPECT_INT_EQ(osc_query_count(t), 1);
    leave(t);
    struct termios tio;
    REQUIRE(tcgetattr(t_term_fd(t), &tio) == 0);
    EXPECT((tio.c_lflag & ICANON) && (tio.c_lflag & ECHO));
    t_term_close(t);
    fake_stop(srv);
}

TEST(osc11_dark_bel_reply_selects_the_dark_palette) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", NULL}};
    t_term *t = TERM_START0(&color);
    char *before = t_expect_raw(t, "\x1b]11;?\x1b\\", 2);
    free(before);
    t_send(t, "\x1b]11;rgb:00/00/00\a");
    t_expect(t, "> ", 2);
    t_line(t, "hello");
    t_expect(t, "Ok.", 2);
    EXPECT_CONTAINS(t_term_raw(t), "\033[0;38;5;75mOk.");
    leave(t);
    fake_stop(srv);
}

TEST(osc11_timeout_falls_back_to_colorfgbg) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", "COLORFGBG=0;15", NULL}};
    t_term *t = TERM_START0(&color);
    t_expect(t, "> ", 2);                         /* no answer: the short query times out */
    t_line(t, "hello");
    t_expect(t, "Ok.", 2);
    EXPECT_CONTAINS(t_term_raw(t), "\033[0;38;5;25mOk.");
    EXPECT_INT_EQ(osc_query_count(t), 1);
    leave(t);
    fake_stop(srv);
}

TEST(late_osc11_reply_is_filtered_before_readline) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", NULL}};
    t_term *t = TERM_START0(&color);
    t_expect(t, "> ", 2);                         /* let the initial query time out */
    t_send(t, "\x1b]11;rgb:ffff/ffff/ffff\a");
    t_send(t, "hello\n");
    t_expect(t, "Ok.", 2);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "hello"));
    EXPECT_LACKS(t_screen(t), "rgb:");
    leave(t);
    fake_stop(srv);
}

TEST(fragmented_late_osc11_reply_is_filtered) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", NULL}};
    t_term *t = TERM_START0(&color);
    char *before = t_expect_raw(t, "\x1b]11;?\x1b\\", 2);
    free(before);
    t_send(t, "\x1b]11;rgb:ffff/");
    sleep_s(0.25);                                  /* the probe deadline passes with a partial reply */
    t_expect(t, "> ", 2);
    t_send(t, "ffff/ffff\a");
    t_send(t, "hello\n");
    t_expect(t, "Ok.", 2);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "hello"));
    EXPECT_LACKS(t_screen(t), "rgb:");
    leave(t);
    fake_stop(srv);
}

TEST(held_osc_fragment_preserves_ordinary_input) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", NULL}};
    t_term *t = TERM_START0(&color);
    char *before = t_expect_raw(t, "\x1b]11;?\x1b\\", 2);
    free(before);
    t_send(t, "\x1b]11;rgb:");
    sleep_s(0.25);
    t_expect(t, "> ", 2);
    t_send(t, "hello\n");
    t_expect(t, "Ok.", 2);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "hello"));
    EXPECT_LACKS(t_screen(t), "11;rgb:");
    leave(t);
    fake_stop(srv);
}

TEST(held_osc_fragment_preserves_escape_keys) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", NULL}};
    t_term *t = TERM_START0(&color);
    char *before = t_expect_raw(t, "\x1b]11;?\x1b\\", 2);
    free(before);
    t_send(t, "\x1b]11;rgb:");
    sleep_s(0.25);
    t_expect(t, "> ", 2);
    t_send(t, "\x1b[A");
    t_send(t, "hello\n");
    t_expect(t, "Ok.", 2);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "hello"));
    EXPECT_LACKS(t_screen(t), "[Ahello");
    leave(t);
    fake_stop(srv);
}

TEST(held_osc_fragment_filters_a_new_complete_reply) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", NULL}};
    t_term *t = TERM_START0(&color);
    char *before = t_expect_raw(t, "\x1b]11;?\x1b\\", 2);
    free(before);
    t_send(t, "\x1b]11;rgb:");
    sleep_s(0.25);
    t_expect(t, "> ", 2);
    t_send(t, "\x1b]11;rgb:ffff/ffff/ffff\ahello\n");
    t_expect(t, "Ok.", 2);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "hello"));
    EXPECT_LACKS(t_screen(t), "rgb:");
    leave(t);
    fake_stop(srv);
}

TEST(held_osc_fragment_preserves_hex_like_input_before_escape) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", NULL}};
    t_term *t = TERM_START0(&color);
    char *before = t_expect_raw(t, "\x1b]11;?\x1b\\", 2);
    free(before);
    t_send(t, "\x1b]11;rgb:");
    sleep_s(0.25);
    t_expect(t, "> ", 2);
    t_send(t, "ab\x1b[A");
    t_send(t, "hello\n");
    t_expect(t, "Ok.", 2);
    EXPECT(ends_with(t_content(fake_request(srv, 0), 1), "abhello"));
    EXPECT_LACKS(t_screen(t), "[A");
    leave(t);
    fake_stop(srv);
}

TEST(osc11_malformed_reply_uses_the_fallback_without_echo) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", "COLORFGBG=0;15", NULL}};
    t_term *t = TERM_START0(&color);
    char *before = t_expect_raw(t, "\x1b]11;?\x1b\\", 2);
    free(before);
    t_send(t, "\x1b]11;rgb:00000/0/0\a");
    t_expect(t, "> ", 2);
    t_line(t, "hello");
    t_expect(t, "Ok.", 2);
    EXPECT_CONTAINS(t_term_raw(t), "\033[0;38;5;25mOk.");
    EXPECT_LACKS(t_screen(t), "00000");
    leave(t);
    fake_stop(srv);
}

TEST(an_explicit_theme_skips_the_query) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    char *more = fmt("{'api_base': '%s', 'display': {'theme': 'dark', 'colors': {'reply': '35'}}}", fake_base(srv));
    t_trust(t_tmp(), more);
    free(more);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", "COLORFGBG=0;15", NULL}};
    t_term *t = TERM_START0(&color);
    t_expect(t, "> ", 2);
    EXPECT_INT_EQ(osc_query_count(t), 0);
    t_line(t, "hello");
    t_expect(t, "Ok.", 2);
    EXPECT_CONTAINS(t_term_raw(t), "\033[0;35mOk.");
    leave(t);
    fake_stop(srv);
}

TEST(display_defaults_and_user_overrides_reach_the_renderer) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'true'}]]}", "{'content': 'Ok.'}");
    char *defaults = t_path("display-defaults.json");
    t_write(defaults, "{\"theme\":\"dark\",\"colors\":{\"reply\":\"31\",\"tool\":\"32\"}}");
    char *more = fmt("{'api_base': '%s', 'display': {'colors': {'reply': '35'}}}", fake_base(srv));
    t_trust(t_tmp(), more);
    free(more);
    char *env = fmt("BAREC_DISPLAY_DEFAULTS=%s", defaults);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", env, NULL}};
    t_term *t = TERM_START0(&color);
    t_expect(t, "> ", 2);
    EXPECT_INT_EQ(osc_query_count(t), 0);           /* the inherited explicit dark theme skips OSC */
    t_line(t, "hello");
    t_expect(t, "Ok.", 2);
    EXPECT_CONTAINS(t_term_raw(t), "\033[1;32m[bash]"); /* tool inherits the default */
    EXPECT_CONTAINS(t_term_raw(t), "\033[0;35mOk.");   /* reply wins in user JSON */
    leave(t);
    free(env);
    free(defaults);
    fake_stop(srv);
}

TEST(input_during_the_query_is_replayed_to_readline) {
    fake_chat *srv = FAKE("{'content': 'Ok.'}");
    trust_with(t_tmp(), srv);
    t_opts color = {.env = (const char *const[]){"TERM=xterm-256color", NULL}};
    t_term *t = TERM_START0(&color);
    char *before = t_expect_raw(t, "\x1b]11;?\x1b\\", 2);
    free(before);
    t_send(t, "hello\n");                         /* no OSC answer: the first byte aborts the probe */
    t_expect(t, "Ok.", 2);
    EXPECT_CONTAINS(t_content(fake_request(srv, 0), 1), "hello");
    EXPECT_INT_EQ(osc_query_count(t), 1);
    leave(t);
    fake_stop(srv);
}

TEST(an_error_and_a_title_do_not_drive_the_terminal) {
    fake_chat *srv = FAKE("{'error': 400, 'payload': {'error': {'message': 'no\\u001b]52;c;x\\u0007pe'}}}");
    trust_with(t_tmp(), srv);
    t_term *t = TERM_START(NULL, "hi\x1b]52;c;x\a there");
    t_expect(t, "> hi there", 0);
    t_expect(t, "nope", 0);
    leave(t);
    EXPECT_LACKS(t_term_raw(t), "\x1b]52");
    t = TERM_START(NULL, "-c");
    t_expect(t, "hi there", 0);
    leave(t);
    EXPECT_LACKS(t_term_raw(t), "\x1b]52");
    fake_stop(srv);
}

TEST(replies_are_formatted_unless_markdown_is_off) {
    fake_chat *srv = FAKE("{'content': '**Bold** reply\\n\\n- item'}", "{'content': '**Raw** reply'}");
    trust_with(t_tmp(), srv);
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    t_line(t, "first");
    char *shown = t_expect_before(t, END, 0);
    EXPECT_CONTAINS(shown, "Bold reply\n\n\xe2\x80\xa2 item");
    EXPECT_LACKS(shown, "**");
    t_expect(t, "> ", 0);
    t_line(t, "/markdown");
    EXPECT_CONTAINS(t_expect(t, "> ", 0), "Replies are shown as the model wrote them.");
    t_line(t, "second");
    EXPECT_CONTAINS(t_expect_before(t, END, 0), "**Raw** reply");
    t_expect(t, "> ", 0);
    t_line(t, "/markdown on");
    EXPECT_CONTAINS(t_expect(t, "> ", 0), "Replies are shown formatted from their Markdown.");
    t_line(t, "/markdown loud");
    EXPECT_CONTAINS(t_expect(t, "> ", 0), "/markdown takes on, off or nothing (to switch)");
    t_send(t, "\x04");
    EXPECT_INT_EQ(t_term_wait(t, 0), 0);
    fake_stop(srv);
}

/* ---- ported from hax: a command and the terminal ---- */
TEST(a_command_that_asks_the_terminal_gets_no_answer_and_ends) {
    /* ssh and sudo read a password from /dev/tty: on barec's own terminal that would take the person's typing, or
       stop the command until its time is up */
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'cat; cat /dev/tty; echo ended'}]]}",
                          "{'content': 'ok'}");
    trust_with(t_tmp(), srv);
    t_term *t = in(NULL, NULL);
    t_expect(t, "> ", 0);
    double began = mono_s();
    t_line(t, "go");
    t_expect_before(t, END, 0);
    EXPECT(mono_s() - began < 15);
    char *told = t_dump(fake_request(srv, 1));
    EXPECT_CONTAINS(told, "/dev/tty");
    EXPECT_CONTAINS(told, "ended\\n[exit 0");
    leave(t);
    fake_stop(srv);
}
