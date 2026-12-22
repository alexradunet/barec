/* The build, JSON layout, hashes, server-sent events, HTTP and the settings file. */
#include "t.h"

#include <signal.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Python's json.dumps of SAMPLE with each layout: what other programs reading barec's files expect. */
static const char SAMPLE[] =
    "{\"a\": [1, 2.5, -3, true, null, {}], \"text\": \"h\\u00e9llo \\\"q\\\" \\\\ \\n\\t \\u8bf4\\u660e "
    "\\ud83d\\ude42 \\u0001\", \"nested\": {\"k\": [], \"z\": {\"y\": 1e-07}}, \"big\": 12345678901234, \"empty\": "
    "\"\"}";
#define SAMPLE_TEXT "\"h\xc3\xa9llo \\\"q\\\" \\\\ \\n\\t \xe8\xaf\xb4\xe6\x98\x8e \xf0\x9f\x99\x82 \\u0001\""

TEST(version_and_usage) {
    t_result r = BAREC("--version");
    EXPECT_EXIT(r, 0);
    EXPECT_STR_EQ(r.out, "barec " BAREC_VERSION "\n");
}

TEST(help_and_bad_arguments_list_the_subcommands_from_one_table) {
    t_result help = BAREC("--help");
    EXPECT_EXIT(help, 0);
    EXPECT_CONTAINS(help.out, "  barec models");
    EXPECT_CONTAINS(help.out, "  barec sessions");
    EXPECT_CONTAINS(help.out, "  barec skills");
    EXPECT_CONTAINS(help.out, "  barec fold");
    t_result bad = BAREC("sessions", "--bogus");
    EXPECT_EXIT(bad, 64);
    EXPECT_CONTAINS(bad.err, "usage: barec sessions [list|rm] [ID] [--all] [--limit N] [-y]");
    t_result models = BAREC("models", "x");
    EXPECT_EXIT(models, 64);
    EXPECT_CONTAINS(models.err, "usage: barec models\n");
}

TEST(builds_without_warnings) {
    char *said = path_join(t_release(), "../release.ok");
    EXPECT_LACKS(t_read(said), "warning");
}

TEST(prompt_is_embedded_byte_for_byte) {
    char *path = t_root_path("prompt.md");
    size_t len = 0;
    char *text = read_file(path, &len);
    REQUIRE(text);
    EXPECT(len == PROMPT_MD_LEN && !memcmp(text, PROMPT_MD, len));
}

TEST(json_is_laid_out_like_json_dumps) {
    static const struct {
        int flags;
        const char *want;
    } layouts[] = {
        {0, "{\"a\": [1, 2.5, -3, true, null, {}], \"text\": " SAMPLE_TEXT ", \"nested\": {\"k\": [], \"z\": {\"y\": "
            "1e-07}}, \"big\": 12345678901234, \"empty\": \"\"}"},
        {JF_INDENT, "{\n \"a\": [\n  1,\n  2.5,\n  -3,\n  true,\n  null,\n  {}\n ],\n \"text\": " SAMPLE_TEXT ",\n "
                    "\"nested\": {\n  \"k\": [],\n  \"z\": {\n   \"y\": 1e-07\n  }\n },\n \"big\": 12345678901234,\n "
                    "\"empty\": \"\"\n}"},
        {JF_TIGHT, "{\"a\":[1,2.5,-3,true,null,{}],\"text\":" SAMPLE_TEXT ",\"nested\":{\"k\":[],\"z\":{\"y\":1e-07}},"
                   "\"big\":12345678901234,\"empty\":\"\"}"},
        {JF_ASCII, SAMPLE},
    };
    cJSON *sample = cJSON_Parse(SAMPLE);
    REQUIRE(sample);
    for (size_t i = 0; i < sizeof layouts / sizeof *layouts; i++) {
        char *out = json_dump(sample, layouts[i].flags);
        EXPECT_STR_EQ(out, layouts[i].want);
        cJSON *back = cJSON_Parse(out);
        EXPECT(back && cJSON_Compare(back, sample, true));
    }
}

TEST(sha256) {
    static const struct {
        char fill;
        size_t n;
        const char *hex;
    } cases[] = {
        {0, 0, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"},
        {'x', 55, "d5e285683cd4efc02d021a5c62014694958901005d6f71e89e0989fac77e4072"},     /* one block, padding fits */
        {'y', 56, "4877e564e5e36e367c7c8d59670774becd3350610b6df4c399c9fa9b66da5813"},     /* padding spills over */
        {'z', 64, "72996563049cc84daa2c3f31fd5c3d10770e69d6ebbb8da5b6d76db303dbae43"},
    };
    char hex[65], data[64];
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        memset(data, cases[i].fill, cases[i].n);
        sha256_hex(data, cases[i].n, hex);
        EXPECT_STR_EQ(hex, cases[i].hex);
    }
    sha256_hex("abc", 3, hex);
    EXPECT_STR_EQ(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    sb many;
    sb_init(&many);
    for (int i = 0; i < 1000; i++) sb_adds(&many, "说明");
    sha256_hex(many.s, many.len, hex);
    EXPECT_STR_EQ(hex, "81e6e782913f25dbe8c10bc37a9439b517f30e4a312963e2712de719d61a1a34");
}

static void collect_event(void *ctx, const char *event, const char *data) {
    cJSON *row = cJSON_CreateArray();
    cJSON_AddItemToArray(row, event ? cJSON_CreateString(event) : cJSON_CreateNull());
    cJSON_AddItemToArray(row, cJSON_CreateString(data));
    cJSON_AddItemToArray(ctx, row);
}

TEST(sse_pairs_whatever_the_chunking) {
    static const char stream[] = "event: a\ndata: one\n\n: comment\ndata: two\ndata: lines\r\n\r\ndata:nospace\n\n"
                                 "event: last\ndata: {\"x\": 1}";
    size_t len = sizeof stream - 1, steps[] = {len, 1, 3, 7};
    for (size_t s = 0; s < sizeof steps / sizeof *steps; s++) {
        cJSON *events = cJSON_CreateArray();
        sse_parser p;
        sse_init(&p, collect_event, events);
        for (size_t at = 0; at < len; at += steps[s])
            sse_feed(&p, stream + at, len - at < steps[s] ? len - at : steps[s]);
        sse_finish(&p);
        sse_free(&p);
        EXPECT_JSON_EQ(events, "[['a', 'one'], [null, 'two\\nlines'], [null, 'nospace'], ['last', '{\\\"x\\\": 1}']]");
        cJSON_Delete(events);
    }
}

TEST(truncate_middle_counts_characters) {
    char *path = t_root_path("tests/golden/text.json");
    cJSON *golden = json_load_file(path);
    REQUIRE(golden);
    const cJSON *want = cJSON_GetObjectItem(golden, "truncate_middle");
    sb text;
    sb_init(&text);
    for (int i = 0; i < 5; i++) sb_adds(&text, "说明 abc 🙂 ");
    static const char *const limits[] = {"0", "10", "11", "40"};
    for (size_t i = 0; i < 4; i++) {
        char *cut = truncate_middle(text.s, atol(limits[i]), NULL);
        EXPECT_STR_EQ(cut, jstr(want, limits[i]));
        free(cut);
    }
}

TEST(invalid_utf8_becomes_replacement_characters) {
    static const char bad[] = "ok \xff\xfe \xe8\xaf\xb4 \xc3";
    char *clean = utf8_clean(bad, sizeof bad - 1);
    EXPECT_STR_EQ(clean, "ok \xef\xbf\xbd\xef\xbf\xbd \xe8\xaf\xb4 \xef\xbf\xbd");
}

TEST(http_get_json_and_bearer) {
    fake_chat *srv = FAKE_EMPTY();
    char *error = NULL, *models = fmt("%s/models", fake_base(srv)), *nope = fmt("%s/nope", fake_url(srv));
    cJSON *data = http_get_json(models, NULL, 5, &error);
    EXPECT_JSON_EQ(data, "{'object': 'list', 'data': [{'id': 'test-model'}]}");
    EXPECT(!http_get_json(nope, NULL, 5, &error));
    EXPECT_CONTAINS(error, "HTTP 404: not found");
    fake_stop(srv);
}

TEST(http_refused_is_an_error_not_a_crash) {
    char *error = NULL;
    char *closed = fmt("%s/models", t_closed_base());
    EXPECT(!http_get_json(closed, NULL, 5, &error));
    EXPECT_CONTAINS(error, "could not reach");
}

TEST(settings_file) {
    char *error = NULL, *path = path_join(t_home(), "config.json");
    EXPECT_JSON_EQ(read_settings(&error), "{}");
    REQUIRE(save_setting("model", cJSON_CreateString("qwen3"), &error) == 0);
    EXPECT_JSON_EQ(read_settings(&error), "{'model': 'qwen3'}");
    EXPECT_STR_EQ(t_read(path), "{\n \"model\": \"qwen3\"\n}\n");
    struct stat st;
    REQUIRE(stat(t_home(), &st) == 0);
    EXPECT_INT_EQ(st.st_mode & 0777, 0700);
    t_write(path, "{broken");
    EXPECT(!read_settings(&error));
    EXPECT_CONTAINS(error, "is not valid JSON");
    EXPECT(save_setting("model", cJSON_CreateString("x"), &error) != 0);
    EXPECT_STR_EQ(t_read(path), "{broken");                 /* never written over */
    t_write(path, "[1]");
    EXPECT(!read_settings(&error));
    EXPECT_CONTAINS(error, "must hold a JSON object");
}

TEST(display_config_validation_and_layering) {
    DisplayConfig config;
    display_config_init(&config);
    char *error = NULL;
    cJSON *object = J("{'theme': 'dark', 'colors': {'reply': '35', 'user': '1;95', "
                      "'add': '38;2;1;2;3', 'del': '38;5;200'}}");
    REQUIRE(display_config_apply(&config, object, &error) == 0);
    EXPECT_INT_EQ(config.theme, DISPLAY_THEME_DARK);
    EXPECT_STR_EQ(config.reply, "35");
    EXPECT_STR_EQ(config.user, "1;95");
    EXPECT_STR_EQ(config.add, "38;2;1;2;3");
    EXPECT_STR_EQ(config.del, "38;5;200");
    cJSON_Delete(object);
    static const char *const bad[] = {
        "{'theme': 'blue'}", "{'colors': []}", "{'colors': {'reply': 34}}",
        "{'colors': {'reply': ''}}", "{'colors': {'reply': '34;'}}",
        "{'colors': {'reply': '34;;31'}}", "{'colors': {'reply': '256'}}",
        "{'colors': {'reply': '1;2;3;4;5;6;7;8;9'}}",
        "{'colors': {'reply': '34\\u001b[31m'}}", "{'colors': {'unknown': '34'}}",
        "{'unknown': true}", NULL
    };
    for (size_t i = 0; bad[i]; i++) {
        object = J(bad[i]);
        EXPECT(display_config_apply(&config, object, &error) != 0);
        EXPECT(error != NULL);
        EXPECT_STR_EQ(config.reply, "35");       /* a rejected object changes nothing */
        free(error);
        error = NULL;
        cJSON_Delete(object);
    }
    object = J("{'theme': 'light', 'colors': {'reply': null, 'tool': '38;5;201'}}");
    REQUIRE(display_config_apply(&config, object, &error) == 0);
    EXPECT_INT_EQ(config.theme, DISPLAY_THEME_LIGHT);
    EXPECT(config.reply == NULL);
    EXPECT_STR_EQ(config.user, "1;95");           /* omitted roles retain the earlier layer */
    EXPECT_STR_EQ(config.tool, "38;5;201");
    cJSON_Delete(object);
    display_config_free(&config);
}

TEST(display_defaults_are_layered_below_user_json) {
    char *path = t_path("display-defaults.json");
    t_write(path, "{\"theme\":\"dark\",\"colors\":{\"reply\":\"31\",\"tool\":\"32\"}}");
    REQUIRE(setenv("BAREC_DISPLAY_DEFAULTS", path, 1) == 0);
    cJSON *user = J("{'display': {'theme': 'light', 'colors': {'reply': '35'}}}");
    DisplayConfig config;
    char *error = NULL;
    REQUIRE(display_config_load(&config, user, &error) == 0);
    EXPECT_INT_EQ(config.theme, DISPLAY_THEME_LIGHT);
    EXPECT_STR_EQ(config.reply, "35");
    EXPECT_STR_EQ(config.tool, "32");
    display_config_free(&config);
    cJSON_Delete(user);
    user = J("{'display': {'colors': {'tool': null}}}");
    REQUIRE(display_config_load(&config, user, &error) == 0);
    EXPECT_INT_EQ(config.theme, DISPLAY_THEME_DARK);
    EXPECT_STR_EQ(config.reply, "31");
    EXPECT(config.tool == NULL);                   /* null clears the inherited override */
    display_config_free(&config);
    cJSON_Delete(user);
    REQUIRE(setenv("BAREC_DISPLAY_DEFAULTS", "relative", 1) == 0);
    EXPECT(display_config_load(&config, NULL, &error) != 0);
    EXPECT_CONTAINS(error, "absolute path");
    free(error);
    unsetenv("BAREC_DISPLAY_DEFAULTS");
    free(path);
}

/* An element count times its size that overflows size_t stops barec, instead of allocating a short block that later
   writes run past. */
TEST(xreallocarray_grows_and_aborts_on_overflow) {
    int *grown = xreallocarray(NULL, 4, sizeof *grown);
    grown[3] = 7;
    grown = xreallocarray(grown, 8, sizeof *grown);
    EXPECT_INT_EQ(grown[3], 7);
    free(grown);
    pid_t pid = fork();
    if (pid == 0) {
        if (!freopen("/dev/null", "w", stderr)) _exit(2);
        xreallocarray(NULL, SIZE_MAX / 2 + 1, 2);
        _exit(0);
    }
    int st = 0;
    EXPECT(pid > 0 && waitpid(pid, &st, 0) == pid);
    EXPECT(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT);
}

/* An empty path is not a folder to create, and the walk over its slashes must not start past its end. */
TEST(mkdir_p_on_an_empty_path_reads_nothing_past_it) {
    EXPECT(mkdir_p("", 0700) != 0);
    EXPECT_INT_EQ(mkdir_p("a/b", 0700), 0);
    EXPECT(is_dir("a/b"));
}

/* More hex than its random bytes can fill is cut to what they fill, never read from past them. */
TEST(random_hex_stops_at_what_its_bytes_fill) {
    char out[301];
    memset(out, 'x', sizeof out);
    random_hex(out, 300);
    EXPECT_INT_EQ(strlen(out), 128);
    random_hex(out, 6);
    EXPECT_INT_EQ(strlen(out), 6);
}

/* A length of SIZE_MAX has no room for the NUL: stop, rather than allocate one byte and copy SIZE_MAX into it. */
TEST(xstrndup_aborts_when_the_length_overflows) {
    pid_t pid = fork();
    if (pid == 0) {
        if (!freopen("/dev/null", "w", stderr)) _exit(2);
        xstrndup("", SIZE_MAX);
        _exit(0);
    }
    int st = 0;
    EXPECT(pid > 0 && waitpid(pid, &st, 0) == pid);
    EXPECT(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT);
}

/* The same for a string that grows: a length that wraps round would pass for one that fits. */
TEST(sb_add_aborts_when_the_length_overflows) {
    pid_t pid = fork();
    if (pid == 0) {
        if (!freopen("/dev/null", "w", stderr)) _exit(2);
        sb b;
        sb_init(&b);
        sb_adds(&b, "x");
        sb_add(&b, "", SIZE_MAX - 1);
        _exit(0);
    }
    int st = 0;
    EXPECT(pid > 0 && waitpid(pid, &st, 0) == pid);
    EXPECT(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT);
}

/* ---- ported from hax: bytes that are not UTF-8, folders, and what servers answer errors with ---- */
#define FFFD "\xef\xbf\xbd"

TEST(only_well_formed_utf8_is_kept) {
    static const struct {
        const char *in, *want;
        size_t n;
    } cases[] = {
        {"\x80", FFFD, 1},                                          /* a continuation with nothing before it */
        {"\xc0\xaf", FFFD FFFD, 2},                                 /* overlong: '/' in two bytes */
        {"\xe0\x80\xaf", FFFD FFFD FFFD, 3},                        /* and in three */
        {"\xed\xa0\x80", FFFD FFFD FFFD, 3},                        /* a surrogate */
        {"\xf4\x90\x80\x80", FFFD FFFD FFFD FFFD, 4},               /* past U+10FFFF */
        {"\xf0\x9f\x99", FFFD FFFD FFFD, 3},                        /* cut off at the end */
        {"\xe2\x82" "A", FFFD FFFD "A", 3},                         /* cut off by another character */
        {"a\0b", "a" FFFD "b", 3},
        {"\xc3\xa9\xe2\x82\xac\xf0\x9f\x99\x82", "\xc3\xa9\xe2\x82\xac\xf0\x9f\x99\x82", 9},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        char *clean = utf8_clean(cases[i].in, cases[i].n);
        EXPECT_STR_EQ(clean, cases[i].want);
        free(clean);
    }
}

TEST(mkdir_p_makes_what_is_missing_and_reports_a_file_in_the_way) {
    char *deep = t_path("a/b/c/"), *file = t_path("file"), *under = t_path("file/x/y"), *link = t_path("link");
    char *through = t_path("link/new"), *made = t_path("a/new");
    EXPECT(mkdir_p(deep, 0755) == 0 && is_dir(deep));
    EXPECT(mkdir_p(deep, 0755) == 0);
    t_write(file, "x");
    EXPECT(mkdir_p(under, 0755) != 0);
    char *a = t_path("a");
    REQUIRE(symlink(a, link) == 0);
    EXPECT(mkdir_p(through, 0755) == 0 && is_dir(made));
}

TEST(an_error_body_is_read_whatever_its_shape) {
    static const char *const cases[][2] = {
        {"{\"error\": {\"message\": \"m\", \"code\": 5}}", "m"},
        {"{\"error\": \"plain\"}", "plain"},
        {"{\"message\": \"top\"}", "top"},
        {"{\"detail\": \"fastapi\"}", "fastapi"},
        {"[{\"error\": {\"message\": \"listed\"}}]", "listed"},
        {"<html><head><title>502 Bad Gateway</title></head><body><h1>x</h1></body></html>", "502 Bad Gateway"},
        {"<html><body><h1>Oops</h1></body></html>", "Oops"},
        {"", "no details"},
        {"<br>", "no details"},
        {NULL, "no details"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        char *detail = error_detail(cases[i][0]);
        EXPECT_STR_EQ(detail, cases[i][1]);
        free(detail);
    }
}
