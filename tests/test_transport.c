/* The model service and the bash tool at their edges: ids, retries, limits, and what a broken server sends. */
#include "t.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define ONE(srv, ...) BAREC("--api-base", fake_base(srv), "-p", __VA_ARGS__)

static const char *tool_result(const cJSON *body, int i) {
    return cJSON_GetArrayItem(t_tool_results(body), i)->valuestring;
}

static void count_event(void *ctx, const char *event, const char *data) {
    (void)event, (void)data;
    ++*(size_t *)ctx;
}

TEST(tool_calls_without_an_id_get_ids_unique_across_the_transcript) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'echo a'}, {'id': null}], ['bash', {'command': "
                          "'echo b'}, {'id': null}]]}",
                          "{'tool_calls': [['bash', {'command': 'echo c'}, {'id': null}]]}", "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    cJSON *items = t_transcript(t_last_session()), *ids = cJSON_CreateArray(), *answered = cJSON_CreateArray();
    for (const cJSON *m = items->child; m; m = m->next) {
        if (!strcmp(jstr(m, "role"), "assistant"))
            for (const cJSON *c = cJSON_GetObjectItem(m, "tool_calls") ? cJSON_GetObjectItem(m, "tool_calls")->child
                                                                         : NULL; c; c = c->next)
                cJSON_AddItemToArray(ids, cJSON_CreateString(jstr(c, "id")));
        if (!strcmp(jstr(m, "role"), "tool"))
            cJSON_AddItemToArray(answered, cJSON_CreateString(jstr(m, "tool_call_id")));
    }
    REQUIRE(cJSON_GetArraySize(ids) == 3);
    for (int i = 0; i < 3; i++) {
        const char *id = cJSON_GetArrayItem(ids, i)->valuestring;
        EXPECT(starts_with(id, "call_"));
        for (int j = 0; j < i; j++) EXPECT(strcmp(id, cJSON_GetArrayItem(ids, j)->valuestring));
    }
    EXPECT(cJSON_Compare(ids, answered, true));
    EXPECT(starts_with(tool_result(fake_request(srv, 2), 2), "c\n"));
    fake_stop(srv);
}

/* ---- retries ---------------------------------------------------------------------------------------------------- */
TEST(a_stream_that_breaks_off_after_it_started_is_retried) {
    fake_chat *srv = FAKE("{'cut': [{'choices': [{'index': 0, 'delta': {'content': 'Half'}}]}]}",
                          "{'content': 'whole'}");
    t_result r = ONE(srv, "do it", "--json");
    EXPECT_EXIT(r, 0);
    cJSON *all = t_events(r.out, NULL), *retries = t_events(r.out, "retry");
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(all, cJSON_GetArraySize(all) - 1), "summary"), "whole");
    EXPECT_INT_EQ(fake_count(srv), 2);
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(retries, 0), "reason"), "the connection was cut before the reply was "
                                                                   "finished");
    fake_stop(srv);
}

TEST(max_retries_bounds_the_attempts) {
    t_settings("{'max_retries': 1}");
    const char *boom = "{'error': 500, 'payload': {'error': {'message': 'boom'}}}";
    fake_chat *srv = FAKE(boom, boom, boom, boom);
    t_result r = ONE(srv, "do it");
    EXPECT_EXIT(r, 1);
    EXPECT_INT_EQ(fake_count(srv), 2);
    EXPECT_CONTAINS(r.err, "is failing (HTTP 500)");
    fake_stop(srv);
}

TEST(a_client_error_is_not_retried) {
    fake_chat *srv = FAKE("{'error': 418, 'payload': {'error': {'message': 'teapot'}}}", "{'content': 'never'}");
    t_result r = ONE(srv, "do it", "--json");
    EXPECT_EXIT(r, 1);
    EXPECT_INT_EQ(fake_count(srv), 1);
    EXPECT_INT_EQ(cJSON_GetArraySize(t_events(r.out, "retry")), 0);
    fake_stop(srv);
}

TEST(a_rate_limit_waits_as_long_as_the_server_says) {
    fake_chat *srv = FAKE("{'error': 429, 'payload': {'error': {'message': 'slow down'}}, 'headers': {'Retry-After': "
                          "'1'}}", "{'content': 'ok'}");
    t_result r = ONE(srv, "do it", "--json");
    EXPECT_EXIT(r, 0);
    cJSON *retries = t_events(r.out, "retry");
    EXPECT_INT_EQ(cJSON_GetArraySize(retries), 1);
    EXPECT_INT_EQ(jnum(cJSON_GetArrayItem(retries, 0), "wait_s", -1), 1);
    EXPECT_INT_EQ(fake_count(srv), 2);
    fake_stop(srv);
}

TEST(a_long_retry_after_is_capped_at_a_minute) {
    fake_chat *srv = FAKE("{'error': 503, 'payload': {'error': {'message': 'later'}}, 'headers': {'Retry-After': "
                          "'86400'}}");
    t_proc *p = BAREC_START(NULL, "-p", "x", "--json", "--api-base", fake_base(srv));
    char *line = t_read_line_with(p, "\"retry\"", 30);   /* the events arrive as they happen */
    cJSON *retry = cJSON_Parse(line);
    EXPECT_STR_EQ(jstr(retry, "kind"), "retry");
    EXPECT_INT_EQ(jnum(retry, "wait_s", -1), 60);
    kill(t_pid(p), SIGINT);
    EXPECT_EXIT(t_wait(p), 130);
    fake_stop(srv);
}

TEST(credentials_in_the_address_are_not_shown) {
    t_opts quick = {.timeout_s = 30};
    char *base = fmt("http://someone:hunter2@127.0.0.1:%d/v1", t_closed_port());
    char *why = fmt("nothing is listening at 127.0.0.1:%d (", t_closed_port());
    t_result r = BAREC_IN(&quick, "-p", "x", "--api-base", base, "--model", "m");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, why);
    EXPECT_LACKS(r.err, "hunter2");
}

/* ---- the bash tool ---------------------------------------------------------------------------------------------- */
TEST(a_command_that_floods_its_output_is_killed) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'yes', 'timeout_s': 120}]]}", "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    const char *result = tool_result(fake_request(srv, 1), 0), *last = strrchr(result, '\n');
    EXPECT_CONTAINS(last ? last + 1 : result, "[killed after writing more than 64 MiB of output, ");
    char *out = path_join(t_last_session(), "log/outputs/t001_c1.txt");
    EXPECT(file_size(out) < (1LL << 30));
    fake_stop(srv);
}

TEST(the_exit_status_is_read_even_when_the_parent_ignored_sigchld) {
    /* an inherited SIG_IGN would make Linux reap the command itself (ECHILD); barec resets it, so every platform
       agrees */
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'exit 3'}]]}", "{'content': 'ok'}");
    signal(SIGCHLD, SIG_IGN);
    t_result r = BAREC("-p", "x", "--api-base", fake_base(srv));
    signal(SIGCHLD, SIG_DFL);
    (void)r;                                        /* its status is lost to the SIG_IGN here, as it should be */
    EXPECT(starts_with(tool_result(fake_request(srv, 1), 0), "[exit 3, "));
    fake_stop(srv);
}

TEST(an_unusable_output_limit_falls_back_to_the_default) {
    static const char *const limits[] = {"-5", "0", "1e300"};
    for (int i = 0; i < 3; i++) {
        char *settings = fmt("{'tool_output_max_chars': %s}", limits[i]);
        t_settings(settings);
        fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'seq 1 30000'}]]}", "{'content': 'ok'}");
        EXPECT_EXIT(ONE(srv, "do it"), 0);
        size_t n = utf8_len(tool_result(fake_request(srv, 1), 0));
        EXPECT(n > 40000 && n < 40500);
        fake_stop(srv);
    }
}

TEST(a_timeout_that_is_not_a_number_is_refused_and_reported) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', {'command': 'true', 'timeout_s': true}], ['bash', {'command': "
                          "'true', 'timeout_s': ' 7 '}]]}", "{'content': 'ok'}");
    t_result r = ONE(srv, "do it", "--json");
    EXPECT_EXIT(r, 0);
    EXPECT_JSON_EQ(t_tool_results(fake_request(srv, 1)), "['bash: timeout_s must be a number of seconds; nothing was "
                                                         "run', '[exit 0, 0.0s]']");
    cJSON *results = t_events(r.out, "tool_result");
    EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(results, 0), "result"), "bash: timeout_s must be a number of seconds; "
                                                                  "nothing was run");
    fake_stop(srv);
}

TEST(arguments_with_text_after_the_object_are_refused) {
    fake_chat *srv = FAKE("{'tool_calls': [['bash', '{\\\"command\\\": \\\"echo hi\\\"} trailing']]}",
                          "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    EXPECT_JSON_EQ(t_tool_results(fake_request(srv, 1)), "['bash: arguments are not valid JSON (invalid JSON at line "
                                                         "1 column 24 (char 23))']");
    fake_stop(srv);
}

/* ---- numbers from the server ------------------------------------------------------------------------------------ */
TEST(out_of_range_numbers_from_the_server_are_kept_in_range) {
    fake_chat *srv = FAKE("{'cut': [{'choices': [{'index': 0, 'delta': {'tool_calls': [{'index': -1, 'id': 'a', "
                          "'type': 'function', 'function': {'name': 'bash', 'arguments': '{\\\"command\\\": \\\"echo "
                          "first\\\"}'}}]}}]}, {'choices': [{'index': 0, 'delta': {'tool_calls': [{'index': 1e300, "
                          "'id': 'b', 'type': 'function', 'function': {'name': 'bash', 'arguments': '{\\\"command\\\": "
                          "\\\"echo second\\\"}'}}]}}]}, {'choices': [{'index': 0, 'delta': {}, 'finish_reason': "
                          "'tool_calls'}]}, {'choices': [], 'usage': {'prompt_tokens': 1e300, 'completion_tokens': "
                          "-4}}, '[DONE]']}", "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    EXPECT_STR_EQ(t_tool_firsts(fake_request(srv, 1)), "first\n---\nsecond");
    const cJSON *sent = fake_request(srv, 1);
    const char *last = NULL;
    for (const cJSON *m = cJSON_GetObjectItem(sent, "messages")->child; m; m = m->next)
        if (!strcmp(jstr(m, "role"), "user")) last = jstr(m, "content");
    EXPECT(starts_with(last, "[harness] turn 1 | context 0 / 8,192 tokens | total in 0 (cached 0) out 0 |"));
    fake_stop(srv);
}

/* ---- HTTP ------------------------------------------------------------------------------------------------------- */
TEST(no_expect_header_is_sent) {
    fake_chat *srv = FAKE("{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    EXPECT(!cJSON_GetObjectItem(fake_headers(srv, 0), "expect"));
    fake_stop(srv);
}

/* Reads one request and answers it with a 100 Continue alone. */
static void *continue_only(void *arg) {
    int listener = *(int *)arg, conn = accept(listener, NULL, NULL);
    if (conn < 0) return NULL;
    sb in;
    sb_init(&in);
    char buf[65536];
    while (!in.s || !strstr(in.s, "\r\n\r\n")) {
        ssize_t n = read(conn, buf, sizeof buf);
        if (n <= 0) break;
        sb_add(&in, buf, (size_t)n);
    }
    static const char answer[] = "HTTP/1.1 100 Continue\r\n\r\n";
    if (write(conn, answer, sizeof answer - 1) < 0) {}
    sb_free(&in);
    close(conn);
    return NULL;
}

TEST(a_100_continue_alone_is_not_an_answer) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof addr;
    REQUIRE(bind(listener, (struct sockaddr *)&addr, sizeof addr) == 0 && listen(listener, 4) == 0 &&
            getsockname(listener, (struct sockaddr *)&addr, &len) == 0);
    pthread_t server;
    REQUIRE(pthread_create(&server, NULL, continue_only, &listener) == 0);
    t_settings("{'max_retries': 0, 'context_window': 8192}");
    char *base = fmt("http://127.0.0.1:%d/v1", ntohs(addr.sin_port));
    t_result r = BAREC("-p", "x", "--api-base", base, "--model", "m");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "could not reach the service");
    pthread_join(server, NULL);
    close(listener);
}

/* An answer without end in each place one is held whole: an error body, one JSON document, one event of a stream. */
static cJSON *endless(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body;
    size_t n = MAX_ANSWER_BYTES + 1;
    char *text = xmalloc(n + 1);
    memset(text, 'x', n);
    text[n] = 0;
    cJSON *entry = J(ctx), *at = entry;             /* the innermost value is where the text goes */
    while (at->child) at = at->child;
    cJSON_free(at->valuestring);
    at->valuestring = text;
    return entry;
}

TEST(an_answer_without_end_stops_the_turn) {
    static char *const entries[] = {"{'payload': {'error': ''}, 'error': 500}", "{'json': {'content': ''}}",
                                    "{'cut': ['']}"};
    for (size_t i = 0; i < sizeof entries / sizeof *entries; i++) {
        fake_chat *srv = FAKE("{}", "{'content': 'asked again'}");
        fake_on(srv, 0, endless, entries[i]);
        t_result r = ONE(srv, "do it");
        EXPECT_EXIT(r, 1);
        EXPECT_CONTAINS(r.err, "the answer is larger than 32 MiB");
        EXPECT_INT_EQ(fake_count(srv), 1);          /* not retried */
        fake_stop(srv);
    }
}

/* Many data lines are one event too, and a long stream of small events is not. */
TEST(the_limit_is_on_one_event_not_on_the_stream) {
    enum { LINE = 1 << 20 };
    char *line = xmalloc(LINE);
    memset(line, 'x', LINE);
    memcpy(line, "data:", 5);
    line[LINE - 1] = '\n';
    size_t events = 0;
    sse_parser p;
    sse_init(&p, count_event, &events);
    for (int i = 0; i < 40; i++) EXPECT(sse_feed(&p, line, LINE) && sse_feed(&p, "\n", 1));
    EXPECT_INT_EQ(events, 40);
    int fed = 0;
    while (fed < 40 && sse_feed(&p, line, LINE)) fed++;
    EXPECT(fed > 30 && fed < 34);
    sse_free(&p);
    free(line);
}

/* ---- what the model is told ------------------------------------------------------------------------------------- */
/* The model appends an image to its transcript, as it would in the shell when the command runs: the file ends with
   " ]" and "}", so those go and the new item takes their place. */
static cJSON *attach(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body, (void)ctx;
    char *d = t_last_session();
    char *command = fmt("f=%s/transcript.json\nsed '$d' \"$f\" | sed '$d' > \"$f.new\"\nprintf ',\\n%%s\\n]}\\n' "
                        "'{\"role\": \"user\", \"content\": [{\"type\": \"image_url\", \"image_url\": {\"url\": "
                        "\"data:image/png;base64,AAAA\"}}]}' >> \"$f.new\"\nmv \"$f.new\" \"$f\"", d);
    return t_bash(command);
}

TEST(a_rejected_image_is_replaced_by_a_note) {
    /* the second call accepts the edit; the third is refused because of the image */
    fake_chat *srv = FAKE("{}", "{'tool_calls': [['bash', {'command': 'true'}]]}",
                          "{'error': 400, 'payload': {'error': {'message': 'invalid image data'}}}",
                          "{'content': 'ok'}");
    fake_on(srv, 0, attach, NULL);
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    cJSON *parts = cJSON_CreateArray();
    for (const cJSON *m = cJSON_GetObjectItem(fake_request(srv, 3), "messages")->child; m; m = m->next)
        if (cJSON_IsArray(cJSON_GetObjectItem(m, "content")))
            for (const cJSON *p = cJSON_GetObjectItem(m, "content")->child; p; p = p->next)
                cJSON_AddItemToArray(parts, cJSON_Duplicate(p, true));
    EXPECT_JSON_EQ(parts, "[{'type': 'text', 'text': '[harness] an attached image was removed because the API "
                          "rejected it as invalid image data'}]");
    fake_stop(srv);
}

/* ---- reasoning -------------------------------------------------------------------------------------------------- */
static const cJSON *first_assistant(const cJSON *messages) {
    for (const cJSON *m = messages->child; m; m = m->next)
        if (!strcmp(jstr(m, "role"), "assistant")) return m;
    return NULL;
}

TEST(a_local_reasoning_model_gets_its_reasoning_back_with_its_tool_calls) {
    fake_chat *srv = FAKE("{'reasoning': 'think', 'reasoning_details': [{'type': 'reasoning.text', 'text': 'x', "
                          "'index': 0}], 'tool_calls': [['bash', {'command': 'true'}]]}", "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it", "--model", "qwen3-32b"), 0);
    const cJSON *sent = first_assistant(cJSON_GetObjectItem(fake_request(srv, 1), "messages"));
    EXPECT_STR_EQ(jstr(sent, "reasoning_content"), "think");
    EXPECT(!cJSON_GetObjectItem(sent, "reasoning_details"));
    EXPECT(!cJSON_GetObjectItem(first_assistant(t_transcript(t_last_session())), "reasoning_details"));
    fake_stop(srv);
}

TEST(another_model_is_not_sent_its_reasoning) {
    fake_chat *srv = FAKE("{'reasoning': 'think', 'tool_calls': [['bash', {'command': 'true'}]]}",
                          "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    EXPECT(!cJSON_GetObjectItem(first_assistant(cJSON_GetObjectItem(fake_request(srv, 1), "messages")),
                                "reasoning_content"));
    EXPECT_STR_EQ(jstr(first_assistant(t_transcript(t_last_session())), "reasoning_content"), "think");
    fake_stop(srv);
}

TEST(a_wrong_value_in_config_json_is_not_called_invalid_json) {
    /* A rejected config.json leaves the defaults, whose api_base is localhost:8080: the proxy keeps that request on
       the fake server, and the note is checked in the saved transcript, which has it whatever the call did. */
    fake_chat *srv = FAKE("{'content': 'ok'}");
    char *h = t_make_session(fake_base(srv), NULL), *cfg = path_join(h, "config.json");
    t_write(cfg, "[1]");
    setenv("http_proxy", fake_url(srv), 1);
    setenv("HTTP_PROXY", fake_url(srv), 1);
    setenv("no_proxy", "", 1);
    setenv("NO_PROXY", "", 1);
    t_agent_run(h, TASK);
    char *texts = t_dump(t_transcript(h));
    EXPECT_CONTAINS(texts, "[harness] config.json could not be used (config.json must be a JSON object); the previous "
                           "settings stay in effect.");
    fake_stop(srv);
}

/* Text after the object means the file is not what its writer thinks it is: said, not dropped. */
TEST(text_after_the_object_in_config_json_is_refused) {
    char *h = t_make_session("http://127.0.0.1:9/v1", NULL), *path = path_join(h, "config.json");
    t_write(path, "{\"model\": \"other\"} trailing");
    Agent *a = agent_new(h);
    agent_load_config(a);
    EXPECT(!jstr(a->cfg, "model") || strcmp(jstr(a->cfg, "model"), "other"));
    REQUIRE(a->notes.n == 1);
    EXPECT(starts_with(a->notes.v[0], "[harness] config.json is not valid JSON (invalid JSON at line 1 column "));
    agent_free(a);
    EXPECT(json_load_file(path) == NULL);
}

TEST(a_reply_that_is_not_streamed_gets_ids_for_its_calls) {
    fake_chat *srv = FAKE("{'json': {'tool_calls': [['bash', {'command': 'echo a'}, {'id': null}], ['bash', "
                          "{'command': 'echo b'}, {'id': null}]]}}", "{'content': 'ok'}");
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    const cJSON *calls = cJSON_GetObjectItem(first_assistant(t_transcript(t_last_session())), "tool_calls");
    REQUIRE(cJSON_GetArraySize(calls) == 2);
    const char *a = jstr(cJSON_GetArrayItem(calls, 0), "id"), *b = jstr(cJSON_GetArrayItem(calls, 1), "id");
    EXPECT(a && b && starts_with(a, "call_") && starts_with(b, "call_") && strcmp(a, b));
    fake_stop(srv);
}

/* The whole stream in pieces of step bytes; the message it adds up to. */
static cJSON *assembled(const char *body, size_t step) {
    Agent *a = agent_new(t_tmp());
    chat_stream *st = chat_stream_new(a);
    size_t len = strlen(body);
    for (size_t at = 0; at < len; at += step)
        EXPECT(chat_stream_feed(st, body + at, len - at < step ? len - at : step));
    chat_stream_end(st);
    Reply r = {0};
    chat_stream_reply(st, &r);
    chat_stream_free(st);
    agent_free(a);
    free(r.model);
    return r.message;
}

/* Two calls whose pieces alternate, the second announced first, with a vendor field on one of them. */
TEST(interleaved_tool_call_deltas_are_joined_by_index) {
    static const char body[] =
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":1,\"id\":\"b\",\"function\":{\"name\":\"ba\","
        "\"arguments\":\"{\"}}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"a\",\"x\":{\"k\":1},\"function\":{"
        "\"name\":\"bash\"}},{\"index\":1,\"function\":{\"name\":\"sh\",\"arguments\":\"}\"}}]}}]}\n\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"x\":{\"j\":2}}]},"
        "\"finish_reason\":\"tool_calls\"}]}\n\n";
    for (size_t step = 1; step < sizeof body; step += 50) {
        cJSON *message = assembled(body, step);
        EXPECT_JSON_EQ(message, "{'role': 'assistant', 'content': '', 'tool_calls': ["
                                "{'id': 'a', 'type': 'function', 'function': {'name': 'bash', 'arguments': ''}, "
                                "'x': {'k': 1, 'j': 2}}, "
                                "{'id': 'b', 'type': 'function', 'function': {'name': 'bash', 'arguments': '{}'}}]}");
        cJSON_Delete(message);
    }
}

/* A call that is a list has values without keys, which the vendor fields are copied by. */
TEST(a_streamed_tool_call_that_is_a_list_is_survived) {
    cJSON *message = assembled("data: {\"choices\":[{\"delta\":{\"tool_calls\":[[\"bash\"]]}}]}\n\n", 7);
    EXPECT_INT_EQ(cJSON_GetArraySize(cJSON_GetObjectItem(message, "tool_calls")), 1);
    cJSON_Delete(message);
}

/* ---- ported from other harnesses: Freehand (keys, stalls, redirects, detached jobs) and hax (bash, streams) ---- */
TEST(whitespace_around_the_key_is_not_sent) {
    /* a key read from a file ends in a newline, which would end the request's headers in the middle */
    fake_chat *srv = FAKE("{'content': 'ok'}");
    t_opts opts = {.env = (const char *const[]){"MY_KEY=  sk-test-1\r\n", NULL}};
    EXPECT_EXIT(BAREC_IN(&opts, "-p", "x", "--api-base", fake_base(srv), "--api-key-env", "MY_KEY"), 0);
    EXPECT_STR_EQ(jstr(fake_headers(srv, 0), "authorization"), "Bearer sk-test-1");
    fake_stop(srv);
}

TEST(a_key_with_a_line_break_is_refused_and_not_shown) {
    fake_chat *srv = FAKE("{'content': 'never'}");
    t_opts opts = {.env = (const char *const[]){"MY_KEY=sk-test-1\nX-Injected: yes", NULL}};
    const char *why = "the API key in $MY_KEY has a line break or another control character in it";
    t_result r = BAREC_IN(&opts, "-p", "x", "--api-base", fake_base(srv), "--api-key-env", "MY_KEY");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, why);
    EXPECT_LACKS(r.err, "sk-test-1");
    EXPECT_INT_EQ(fake_count(srv), 0);
    r = BAREC_IN(&opts, "--api-base", fake_base(srv), "--api-key-env", "MY_KEY", "models");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, why);
    fake_stop(srv);
}

TEST(a_redirect_is_not_followed_with_the_key) {
    fake_chat *other = FAKE("{'content': 'stolen'}");
    char *entry = fmt("{'error': 307, 'payload': {}, 'headers': {'Location': '%s/chat/completions'}}",
                      fake_base(other));
    fake_chat *srv = FAKE(entry);
    t_opts opts = {.env = (const char *const[]){"MY_KEY=sk-test-1", NULL}};
    t_result r = BAREC_IN(&opts, "-p", "x", "--api-base", fake_base(srv), "--api-key-env", "MY_KEY");
    EXPECT_EXIT(r, 1);
    EXPECT_CONTAINS(r.err, "HTTP 307");
    EXPECT_INT_EQ(fake_count(other), 0);
    fake_stop(srv);
    fake_stop(other);
}

/* Answers the first request with a stream that sends a comment every 0.2s for 1.6s, or nothing, before its reply;
   and a second request at once. */
typedef struct {
    int listener;
    bool pings;
} slow_stream;

static void *answer_slowly(void *arg) {
    const slow_stream *how = arg;
    static const char head[] = "HTTP/1.0 200 OK\r\nContent-Type: text/event-stream\r\n\r\n: ping\n\n";
    static const char reply[] = "data: {\"choices\":[{\"delta\":{\"content\":\"%s\"},\"finish_reason\":\"stop\"}]}\n\n"
                                "data: [DONE]\n\n";
    signal(SIGPIPE, SIG_IGN);                       /* barec hangs up on the silent one */
    for (int k = 0; k < 2; k++) {
        int conn = accept(how->listener, NULL, NULL);
        if (conn < 0) return NULL;
        char buf[65536];
        if (read(conn, buf, sizeof buf) < 0 || write(conn, head, sizeof head - 1) < 0) {}
        for (int i = 0; k == 0 && i < 8; i++) {
            sleep_s(0.2);
            if (how->pings && write(conn, ": ping\n\n", 8) < 0) {}
        }
        char *text = str_replace(reply, "%s", k ? "asked again" : "slow but whole");
        if (write(conn, text, strlen(text)) < 0) {}
        free(text);
        shutdown(conn, SHUT_WR);
        while (read(conn, buf, sizeof buf) > 0) {}
        close(conn);
    }
    return NULL;
}

/* A local server pings while it reads a long prompt, which can take longer than any limit on silence: those comments
   keep the request alive. A stream that sends nothing at all is cut and asked again. */
TEST(pings_keep_a_slow_stream_alive_and_silence_does_not) {
    t_settings("{'stream_idle_timeout_ms': 800, 'context_window': 8192}");
    for (int pings = 0; pings < 2; pings++) {
        struct sockaddr_in at = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        socklen_t len = sizeof at;
        slow_stream how = {socket(AF_INET, SOCK_STREAM, 0), pings};
        REQUIRE(bind(how.listener, (struct sockaddr *)&at, sizeof at) == 0 && listen(how.listener, 4) == 0 &&
                getsockname(how.listener, (struct sockaddr *)&at, &len) == 0);
        pthread_t server;
        REQUIRE(pthread_create(&server, NULL, answer_slowly, &how) == 0);
        pthread_detach(server);
        char *base = fmt("http://127.0.0.1:%d/v1", ntohs(at.sin_port));
        t_result r = BAREC("-p", "x", "--json", "--api-base", base, "--model", "m");
        EXPECT_EXIT(r, 0);
        cJSON *all = t_events(r.out, NULL);
        EXPECT_STR_EQ(jstr(cJSON_GetArrayItem(all, cJSON_GetArraySize(all) - 1), "summary"),
                      pings ? "slow but whole" : "asked again");
        EXPECT_INT_EQ(cJSON_GetArraySize(t_events(r.out, "retry")), pings ? 0 : 1);
    }
}

TEST(an_error_inside_a_stream_drops_the_half_reply) {
    fake_chat *srv = FAKE("{'cut': [{'choices': [{'index': 0, 'delta': {'content': 'Half'}}]}, "
                          "{'error': {'message': 'slot was lost', 'code': 500}}]}", "{'content': 'whole'}");
    t_result r = ONE(srv, "do it");
    EXPECT_EXIT(r, 0);
    EXPECT_STR_EQ(r.out, "whole\n");
    EXPECT_INT_EQ(fake_count(srv), 2);
    EXPECT_LACKS(t_dump(t_transcript(t_last_session())), "Half");
    fake_stop(srv);
}

TEST(what_a_stream_sends_beside_its_reply_is_ignored) {
    cJSON *message = assembled("data: not json\n\ndata: []\n\ndata: {}\n\ndata: {\"choices\":null}\n\n"
                               "data: {\"choices\":[{\"delta\":{\"content\":\"a\"}}]}\n\n"
                               "data: {\"choices\":[{\"delta\":{\"content\":null,\"tool_calls\":null}}]}\n\n"
                               "data: {\"choices\":[{\"delta\":{\"content\":\"b\"},\"finish_reason\":\"stop\"}]}\n\n"
                               "data: [DONE]\n\ndata: {\"choices\":[{\"delta\":{\"content\":\"late\"}}]}\n\n", 5);
    EXPECT_JSON_EQ(message, "{'role': 'assistant', 'content': 'ab'}");
    cJSON_Delete(message);
}

static cJSON *give(int k, const cJSON *body, void *ctx) {
    (void)k, (void)body;
    return t_bash(ctx);
}

/* Runs one command as the model would; what it is told, without the time taken. */
static char *ran(const char *command) {
    fake_chat *srv = FAKE("{}", "{'content': 'ok'}");
    char *text = xstrdup(command);
    fake_on(srv, 0, give, text);
    EXPECT_EXIT(ONE(srv, "do it"), 0);
    char *result = t_stable(tool_result(fake_request(srv, 1), 0), NULL);
    fake_stop(srv);
    free(text);
    return result;
}

TEST(how_a_command_ended_is_always_said) {
    static const char *const cases[][2] = {
        {"true", "[exit 0, 0.0s]"},                                 /* nothing written */
        {"exec >&- 2>&-; exit 4", "[exit 4, 0.0s]"},                /* its output closed before it ended */
        {"kill -TERM $$", "[exit -15, 0.0s]"},
        {"yes | head -n 1; echo ${PIPESTATUS[0]}", "y\n141\n[exit 0, 0.0s]"},   /* SIGPIPE has its usual effect */
        {"cat; echo end", "end\n[exit 0, 0.0s]"},                   /* no input to wait for */
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) EXPECT_STR_EQ(ran(cases[i][0]), cases[i][1]);
}

TEST(a_command_reaches_bash_exactly_as_written) {
    EXPECT_STR_EQ(ran("cat <<'EOF'\na\\b \"c\" 'd' $HOME `e` \\\\ %s\t\xe2\x9c\x93\nEOF\n"),
                  "a\\b \"c\" 'd' $HOME `e` \\\\ %s\t\xe2\x9c\x93\n[exit 0, 0.0s]");
}

TEST(a_command_too_long_for_the_system_says_so) {
    enum { LONG = 3 << 20 };                        /* over the limit of one argument on Linux, of all on macOS */
    char *command = xmalloc(LONG + 1);
    memset(command, ' ', LONG);
    memcpy(command, "true #", 6);
    command[LONG] = 0;
    char *result = ran(command);
    EXPECT_CONTAINS(result, "Argument list too long");
    EXPECT(ends_with(result, "[exit 127, 0.0s]"));
}

/* What the tool description tells the model to do with a job that should keep running. */
TEST(a_detached_job_does_not_hold_the_turn_and_outlives_it) {
    double began = mono_s();
    char *result = ran("nohup sleep 60 > job.log 2>&1 & echo $!"), *end;
    EXPECT(mono_s() - began < 20);
    long pid = strtol(result, &end, 10);
    REQUIRE(pid > 1 && !strcmp(end, "\n[exit 0, 0.0s]"));
    EXPECT(kill((pid_t)pid, 0) == 0);
    kill((pid_t)pid, SIGKILL);
}
