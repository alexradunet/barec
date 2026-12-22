/* The fuzz targets: barec's parsers of bytes it does not control. The SSE stream and error bodies come from a server,
   transcripts from files anyone can edit, Markdown from the model. `make fuzz` builds each as a libFuzzer program
   (-DFUZZ_TARGET names it); tests/test_fuzz.c replays fuzz/corpus/ through the same functions in every `make test`,
   so a crash the fuzzer found and saved there stays fixed on compilers without libFuzzer. */
#include "fuzz.h"

#include <stdlib.h>
#include <string.h>

/* An input as the C string the parsers expect: a NUL byte inside it ends the string early, as it would on disk. */
static char *text_of(const uint8_t *data, size_t n) {
    char *s = xmalloc(n + 1);
    if (n) memcpy(s, data, n);
    s[n] = '\0';
    return s;
}

static void on_event(void *ctx, const char *event, const char *data) {
    size_t *seen = ctx;
    *seen += (event ? strlen(event) : 0) + strlen(data);
}

/* The first byte picks where the rest is split, so an event or a line arriving in two reads is covered. */
int fuzz_sse(const uint8_t *data, size_t n) {
    if (!n) return 0;
    size_t rest = n - 1, cut = rest ? data[0] % (rest + 1) : 0;
    size_t seen = 0;
    sse_parser p;
    sse_init(&p, on_event, &seen);
    sse_feed(&p, (const char *)data + 1, cut);
    sse_feed(&p, (const char *)data + 1 + cut, rest - cut);
    sse_finish(&p);
    sse_free(&p);
    return 0;
}

/* The same split, through the chat chunks inside the events to the message they add up to. */
int fuzz_chat_stream(const uint8_t *data, size_t n) {
    if (!n) return 0;
    size_t rest = n - 1, cut = rest ? data[0] % (rest + 1) : 0;
    Agent a = {0};                                  /* no observer: nothing is shown */
    Reply reply = {0};
    chat_stream *st = chat_stream_new(&a);
    chat_stream_feed(st, (const char *)data + 1, cut);
    chat_stream_feed(st, (const char *)data + 1 + cut, rest - cut);
    chat_stream_end(st);
    chat_stream_reply(st, &reply);
    chat_stream_free(st);
    cJSON_Delete(reply.message);
    free(reply.model);
    return 0;
}

/* The looks: with color the styles are tracked, without them the structure alone is drawn, and a reply's own color
   and mark are drawn over the plain styles. */
int fuzz_markdown(const uint8_t *data, size_t n) {
    static const MdLook looks[] = {{.color = true, .accent = "36", .rail = "2", .width = 80},
                                   {.color = false, .accent = "", .rail = "", .width = 0},
                                   {.color = true, .accent = "36", .rail = "2", .base = "34", .mark = "\xe2\x9d\xaf ",
                                    .width = 80}};
    for (size_t i = 0; i < sizeof looks / sizeof *looks; i++) free(markdown_render((const char *)data, n, &looks[i]));
    return 0;
}

/* A transcript as a resumed session reads it, then the repairs run on what it held; an error body as a failed
   request reports it. */
int fuzz_json(const uint8_t *data, size_t n) {
    char *raw = text_of(data, n), *why = NULL;
    cJSON *items = transcript_parse(raw, n, &why);
    free(why);
    if (items) {
        cJSON_Delete(chat_open_calls(items));
        chat_pair_calls(items, "interrupted");
        chat_strip_images(items);
        chat_strip_reasoning(items);
        cJSON_Delete(items);
    }
    free(json_error(raw));
    free(error_detail(raw));
    free(error_code(raw));
    free(raw);
    return 0;
}

/* A terminal reply is length-delimited, so NUL and fragmented prefixes are ordinary fuzz input. */
int fuzz_osc11(const uint8_t *data, size_t n) {
    size_t used = 0, cut = n ? data[0] % n : 0;
    osc11_theme((const char *)data, cut, &used);
    osc11_theme((const char *)data, n, &used);
    return 0;
}

/* The display schema is another parser of a file outside the program's control. */
int fuzz_display_config(const uint8_t *data, size_t n) {
    char *raw = text_of(data, n);
    cJSON *object = cJSON_ParseWithOpts(raw, NULL, true);
    if (object) {
        DisplayConfig config;
        display_config_init(&config);
        char *error = NULL;
        display_config_apply(&config, object, &error);
        free(error);
        display_config_free(&config);
        cJSON_Delete(object);
    }
    free(raw);
    return 0;
}

/* A command's output on its way to the terminal: no control byte but the newline may be left. */
int fuzz_strip_controls(const uint8_t *data, size_t n) {
    char *raw = text_of(data, n), *clean = strip_controls(raw);
    for (const char *p = clean; *p; p++)
        if (((unsigned char)*p < 0x20 && *p != '\n') || *p == 0x7f) abort();
    free(clean);
    free(raw);
    return 0;
}

/* The arguments of a bash call, which the model writes: a timeout that is let through is one that can be waited for. */
int fuzz_bash_timeout(const uint8_t *data, size_t n) {
    char *raw = text_of(data, n);
    cJSON *args = cJSON_ParseWithOpts(raw, NULL, true);
    long seconds = 0;
    char *refused = bash_timeout(NULL, args, &seconds);
    if (!refused && (seconds < 1 || seconds > 86400)) abort();
    free(refused);
    cJSON_Delete(args);
    free(raw);
    return 0;
}

#ifdef FUZZ_TARGET
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t n);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t n) {
    return FUZZ_TARGET(data, n);
}
#endif
