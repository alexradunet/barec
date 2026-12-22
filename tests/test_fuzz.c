/* Every input in fuzz/corpus/ through its fuzz target, under the same sanitizers as the rest (`make san`): the seeds,
   and each crash `make fuzz` found and was fixed, keep passing where libFuzzer does not build. */
#include "t.h"

#include "../fuzz/fuzz.h"

/* Returns how many inputs ran, so an emptied or misnamed corpus folder fails instead of passing on nothing. */
static size_t replay(const char *name, int (*target)(const uint8_t *, size_t)) {
    char *rel = fmt("fuzz/corpus/%s", name), *dir = t_root_path(rel);
    strlist files = {0};
    EXPECT_INT_EQ(list_dir(dir, &files), 0);
    for (size_t i = 0; i < files.n; i++) {
        char *path = path_join(dir, files.v[i]);
        size_t len = 0;
        char *data = read_file(path, &len);
        EXPECT(data != NULL);
        if (data) target((const uint8_t *)data, len);
        free(data);
        free(path);
    }
    size_t n = files.n;
    sl_free(&files);
    free(dir);
    free(rel);
    return n;
}

TEST(fuzz_corpus_sse) {
    EXPECT(replay("sse", fuzz_sse) > 0);
}

TEST(fuzz_corpus_markdown) {
    EXPECT(replay("markdown", fuzz_markdown) > 0);
}

TEST(fuzz_corpus_json) {
    EXPECT(replay("json", fuzz_json) > 0);
}

TEST(fuzz_corpus_osc11) {
    EXPECT(replay("osc11", fuzz_osc11) > 0);
}

TEST(fuzz_corpus_display_config) {
    EXPECT(replay("display_config", fuzz_display_config) > 0);
}

TEST(fuzz_corpus_chat_stream) {
    EXPECT(replay("chat_stream", fuzz_chat_stream) > 0);
}

TEST(fuzz_corpus_strip_controls) {
    EXPECT(replay("strip_controls", fuzz_strip_controls) > 0);
}

TEST(fuzz_corpus_bash_timeout) {
    EXPECT(replay("bash_timeout", fuzz_bash_timeout) > 0);
}
