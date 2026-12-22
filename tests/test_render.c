/* What the terminal shows, byte for byte: the marks and colors drawn only when color is on, and plain output as it
   always was. Events go straight to render_event on a memory stream. */
#include "t.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

typedef struct {
    Renderer r;
    char *buf;
    size_t len;
} Screen;

static void screen_open_display(Screen *s, bool color, const DisplayConfig *display) {
    s->buf = NULL;
    s->len = 0;
    render_init(&s->r, open_memstream(&s->buf, &s->len), display);
    s->r.color = color;
    render_set_theme(&s->r, 0);     /* 16 colors: the bytes below do not depend on $TERM */
}

static void screen_open(Screen *s, bool color) {
    screen_open_display(s, color, NULL);
}

static const char *screen_text(Screen *s) {
    fflush(s->r.out);
    return s->buf;
}

static void event(Renderer *r, const char *kind, const char *json) {
    cJSON *data = J(json);
    render_event(r, kind, data);
    cJSON_Delete(data);
}

static void feed(Screen *s, const char *kind, const char *json) {
    event(&s->r, kind, json);
}

static void result(Screen *s, const char *text) {
    cJSON *data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "result", text);
    render_event(&s->r, "tool_result", data);
    cJSON_Delete(data);
}

TEST(plain_output_has_no_marks) {
    Screen s;
    screen_open(&s, false);
    feed(&s, "reasoning", "{'delta': 'hmm\\n'}");
    feed(&s, "text", "{'delta': 'Looking.'}");
    feed(&s, "tool_start", "{'name': 'bash', 'args': {'command': 'seq 8'}, 'output': '/x'}");
    result(&s, "$ seq 8\n1\n2\n3\n4\n5\n6\n7\n8\n[exit 0, 0.0s]");
    EXPECT_STR_EQ(screen_text(&s), "hmm\n\nLooking.\n\n$ seq 8\n  \xe2\x80\xa6 3 more lines above\n"
                                   "  4\n  5\n  6\n  7\n  8\n  [exit 0, 0.0s]\n");
}

TEST(command_output_sits_on_a_rail) {
    Screen s;
    screen_open(&s, true);
    feed(&s, "tool_start", "{'name': 'bash', 'args': {'command': 'ls'}, 'output': null}");
    result(&s, "$ ls\na\n[exit 0, 0.0s]");
    result(&s, "$ true\n[exit 0, 0.0s]");
    EXPECT_STR_EQ(screen_text(&s), "\033[1;33m$\033[0m ls\n"
                                   "\033[2;33m\xe2\x94\x8c \033[0;2ma\033[0m\n"
                                   "\033[2;33m\xe2\x94\x94 \033[0;2m[exit 0, 0.0s]\033[0m\n"
                                   "\033[2;33m\xe2\x80\xba \033[0;2m[exit 0, 0.0s]\033[0m\n");
}

TEST(a_diff_is_colored_and_a_list_is_not) {
    Screen s;
    screen_open(&s, true);
    s.r.tools = TOOLS_FULL;
    result(&s, "$ git diff\ndiff --git a/x b/x\n--- a/x\n+++ b/x\n@@ -1,2 +1,2 @@\n keep\n-old\n+new\n"
               "diff --git a/y b/y\n--- a/y\n+++ b/y\n@@ -1 +1 @@\n-- gone item\n+- new item\n[exit 0, 0.0s]");
    const char *got = screen_text(&s);
    EXPECT_CONTAINS(got, "\033[0;1mdiff --git a/x b/x");
    EXPECT_CONTAINS(got, "\033[0;1m--- a/x");
    EXPECT_CONTAINS(got, "\033[0;36m@@ -1,2 +1,2 @@");
    EXPECT_CONTAINS(got, "\033[0;2m keep");
    EXPECT_CONTAINS(got, "\033[0;31m-old");
    EXPECT_CONTAINS(got, "\033[0;32m+new");
    EXPECT_CONTAINS(got, "\033[0;1m--- a/y");               /* a header again: the second file starts over */
    EXPECT_CONTAINS(got, "\033[0;31m-- gone item");         /* in a hunk: removed, not a header */
    EXPECT_CONTAINS(got, "\033[0;2m[exit 0, 0.0s]");

    Screen list;
    screen_open(&list, true);
    result(&list, "$ cat notes.md\n- one\n+ two\n[exit 0, 0.0s]");
    EXPECT_CONTAINS(screen_text(&list), "\033[0;2m- one");
    EXPECT_CONTAINS(screen_text(&list), "\033[0;2m+ two");
}

TEST(tools_levels_choose_how_much_output_is_shown) {
    char *many = xstrdup("$ seq 50\n");
    for (int i = 1; i <= 50; i++) {
        char *more = fmt("%s%d\n", many, i);
        free(many);
        many = more;
    }
    Screen brief, full;
    screen_open(&brief, false);
    brief.r.tools = TOOLS_BRIEF;
    result(&brief, many);
    EXPECT_STR_EQ(screen_text(&brief), "  \xe2\x80\xa6 50 lines of output\n");
    screen_open(&full, false);
    full.r.tools = TOOLS_FULL;
    result(&full, many);
    const char *got = screen_text(&full);
    EXPECT_CONTAINS(got, "  1\n  2\n");
    EXPECT_CONTAINS(got, "  20\n  \xe2\x80\xa6 10 more lines \xe2\x80\xa6\n  31\n");
    EXPECT_CONTAINS(got, "  50\n");
    EXPECT_LACKS(got, "  25\n");
    free(many);
}

TEST(escapes_in_command_output_are_dropped) {
    char *clean = strip_controls("\033[31mred\033[0m\tx\r\n\033]0;title\aok\033]8;;u\033\\y\xc2\x9b" "1m\x01");
    EXPECT_STR_EQ(clean, "red    x\noky1m");
    free(clean);
    EXPECT_STR_EQ((clean = strip_controls("caf\xc3\xa9 \xe2\x94\x82")), "caf\xc3\xa9 \xe2\x94\x82");
    free(clean);
}

/* Text that would write the clipboard and clear the screen, in every form an escape can take. */
static void expect_inert(const char *shown) {
    EXPECT_LACKS(shown, "\x1b]");
    EXPECT_LACKS(shown, "\x1b[2J");
    EXPECT_LACKS(shown, "\xc2\x9b");
    EXPECT_LACKS(shown, "\a");
}

TEST(escapes_in_a_formatted_reply_are_dropped) {
    MdLook look = {.color = true, .accent = "36", .rail = "2;36", .base = "34", .width = 40};
    const char *text = "a\x1b]52;c;aGk=\a **b\x1b[2J** `c\x1b]52;c;x\x1b\\` [l\x1b[2J](https://x.y/\x1b[2J)\n\n"
                       "| h\x1b[2J |\n|---|\n| \xc2\x9b" "2Jd |\n\n&#27;]52;c;x&#7; &#x9b;2J\n";
    char *got = markdown_render(text, strlen(text), &look);
    expect_inert(got);
    EXPECT_CONTAINS(got, "\033[0;34ma \033[0;1;34mb\033[0;34m \033[0;36mc\033[0;34m");     /* its own styles stay */
    EXPECT_CONTAINS(got, "(https://x.y/)");
    EXPECT_CONTAINS(got, "\xef\xbf\xbd]52;c;x");
    free(got);

    Screen s;                                   /* held back, then drawn: a cut between two pieces is no way through */
    screen_open(&s, true);
    s.r.markdown = true;
    feed(&s, "text", "{'delta': 'one\\u001b'}");
    feed(&s, "text", "{'delta': ']52;c;aGk=\\u0007 two\\u001b['}");
    feed(&s, "text", "{'delta': '2J three'}");
    render_close_line(&s.r);
    expect_inert(screen_text(&s));
    EXPECT_CONTAINS(screen_text(&s), "\033[0;34mone two three\033[0m\n");
}

TEST(escapes_in_a_raw_reply_are_dropped_across_pieces) {
    static const char *const kinds[] = {"text", "reasoning"};
    for (int i = 0; i < 2; i++) {
        Screen s;
        screen_open(&s, true);
        s.r.interactive = true;
        feed(&s, kinds[i], "{'delta': 'one\\u001b'}");
        feed(&s, kinds[i], "{'delta': ']52;c;aG'}");
        feed(&s, kinds[i], "{'delta': 'k=\\u001b'}");
        feed(&s, kinds[i], "{'delta': '\\\\ two\\u001b[2'}");
        feed(&s, kinds[i], "{'delta': 'J\\tcaf\u00e9\\u009b'}");
        feed(&s, kinds[i], "{'delta': '\\u001b]0;never closed\\nlast'}");       /* loses its line, not the rest */
        render_close_line(&s.r);
        const char *got = screen_text(&s);
        expect_inert(got);
        EXPECT_CONTAINS(got, i ? "\033[0;2;3mone two\tcaf\xc3\xa9\033[0m\n" : "\033[0;34mone\033[0m");
        EXPECT_CONTAINS(got, "\tcaf\xc3\xa9");
        EXPECT_CONTAINS(got, i ? "\033[0;2;3mlast\033[0m\n" : "\033[0;34mlast\033[0m\n");
        EXPECT_LACKS(got, "never closed");
        EXPECT_LACKS(got, "52;");
    }
}

TEST(a_byte_that_is_a_bare_c1_control_is_dropped) {
    char *clean = strip_controls("a\x9b" "2J \xc2\x1b[m\x9b" "2J \xc3\x9b \xe2\x9b\x94 \xc2\xa0.");
    EXPECT_STR_EQ(clean, "a2J 2J \xc3\x9b \xe2\x9b\x94 \xc2\xa0.");
    free(clean);
}

TEST(escapes_in_a_note_are_dropped) {
    Screen s;
    screen_open(&s, true);
    feed(&s, "retry", "{'reason': 'busy\\u001b[2J\\u001b]52;c;x\\u0007', 'wait_s': 1}");
    EXPECT_STR_EQ(screen_text(&s), "\033[2mbusy; retrying in 1.0s\033[0m\n");
}

TEST(thinking_has_a_mark_or_is_hidden) {
    Screen s;
    screen_open(&s, true);
    feed(&s, "reasoning", "{'delta': 'one\\ntw'}");
    feed(&s, "reasoning", "{'delta': 'o'}");
    feed(&s, "text", "{'delta': 'Done.'}");
    EXPECT_STR_EQ(screen_text(&s), "\033[2;36m\xe2\x94\x8a \033[0;2;3mone\033[0m\n"
                                   "\033[2;36m\xe2\x94\x8a \033[0;2;3mtwo\033[0m\n\nDone.");

    Screen hidden;
    screen_open(&hidden, false);
    hidden.r.show_thinking = false;
    feed(&hidden, "reasoning", "{'delta': 'secret'}");
    feed(&hidden, "text", "{'delta': 'Done.'}");
    EXPECT_STR_EQ(screen_text(&hidden), "Done.");
}

TEST(the_reply_has_its_own_mark_and_color) {
    Screen s;
    screen_open(&s, true);
    s.r.markdown = true;
    feed(&s, "text", "{'delta': 'Hi\\n\\nthere'}");
    render_close_line(&s.r);                     /* draws what is still held */
    const char *got = screen_text(&s);
    /* each line starts with the mark and is drawn in the reply's color */
    EXPECT_CONTAINS(got, "\033[0;34m\xe2\x9d\xaf \033[0m\033[0;34mHi\033[0m\n");
    EXPECT_CONTAINS(got, "\033[0;34m\xe2\x9d\xaf \033[0m\033[0;34mthere\033[0m\n");

    Screen plain;                               /* without color a reply keeps no mark */
    screen_open(&plain, false);
    plain.r.markdown = true;
    feed(&plain, "text", "{'delta': 'Hi\\n\\nthere'}");
    render_close_line(&plain.r);
    EXPECT_LACKS(screen_text(&plain), "\xe2\x9d\xaf");
    EXPECT_CONTAINS(screen_text(&plain), "Hi");
}

TEST(interactive_writes_stay_at_the_margin) {
    Screen s;
    screen_open(&s, true);
    s.r.interactive = true;
    render_write(&s.r, "one\n\ntwo");
    render_close_line(&s.r);
    EXPECT_STR_EQ(screen_text(&s), "one\n\ntwo\n");

    Screen plain;                           /* NO_COLOR and pipes keep their original bytes */
    screen_open(&plain, false);
    plain.r.interactive = true;
    render_write(&plain.r, "one\ntwo");
    render_close_line(&plain.r);
    EXPECT_STR_EQ(screen_text(&plain), "one\ntwo\n");
}

TEST(interactive_raw_replies_and_thinking_have_no_role_marks) {
    Screen reply;
    screen_open(&reply, true);
    reply.r.interactive = true;
    feed(&reply, "text", "{'delta': 'one\\n\\ntw'}");
    feed(&reply, "text", "{'delta': 'o'}");
    render_close_line(&reply.r);
    EXPECT_STR_EQ(screen_text(&reply), "\033[0;34mone\033[0m\n\n"
                                      "\033[0;34mtw\033[0m\033[0;34mo\033[0m\n");

    Screen thinking;
    screen_open(&thinking, true);
    thinking.r.interactive = true;
    feed(&thinking, "reasoning", "{'delta': 'hmm\\n\\nmore'}");
    render_close_line(&thinking.r);
    EXPECT_STR_EQ(screen_text(&thinking), "\033[0;2;3mhmm\033[0m\n\n"
                                         "\033[0;2;3mmore\033[0m\n");
}

TEST(stop_flushes_held_markdown) {
    Screen s;
    screen_open(&s, true);
    s.r.interactive = true;
    s.r.markdown = true;
    feed(&s, "text", "{'delta': 'last'}");
    EXPECT_STR_EQ(screen_text(&s), "");
    render_stop(&s.r);
    EXPECT_STR_EQ(screen_text(&s), "\033[0;34mlast\033[0m\n");
}

TEST(interactive_markdown_and_tool_rows_have_no_role_marks) {
    Screen reply;
    screen_open(&reply, true);
    reply.r.interactive = true;
    reply.r.markdown = true;
    feed(&reply, "text", "{'delta': 'Hi\\n\\nthere'}");
    render_close_line(&reply.r);
    EXPECT_STR_EQ(screen_text(&reply), "\033[0;34mHi\033[0m\n\n\033[0;34mthere\033[0m\n");

    Screen quote;                           /* a quote's own Markdown rail remains, at the margin */
    screen_open(&quote, true);
    quote.r.interactive = true;
    quote.r.markdown = true;
    feed(&quote, "text", "{'delta': '> one\\n>\\n> two'}");
    render_close_line(&quote.r);
    EXPECT_CONTAINS(screen_text(&quote), "\033[0;2;36m\xe2\x94\x82\033[0m\n");
    EXPECT_LACKS(screen_text(&quote), "  \033[0;2;36m");

    Screen tool;
    screen_open(&tool, true);
    tool.r.interactive = true;
    feed(&tool, "tool_start", "{'name': 'bash', 'args': {'command': 'ls'}, 'output': null}");
    result(&tool, "$ ls\na\n[exit 0, 0.0s]");
    EXPECT_STR_EQ(screen_text(&tool), "\033[1;33m[bash]\033[0m ls\n"
                                     "  \033[0;2ma\033[0m\n"
                                     "  \033[0;2m[exit 0, 0.0s]\033[0m\n");

    Screen unknown;                         /* a model-provided name is never terminal text */
    screen_open(&unknown, true);
    unknown.r.interactive = true;
    feed(&unknown, "tool_start", "{'name': 'nope', 'args': {'command': 'true'}, 'output': null}");
    EXPECT_STR_EQ(screen_text(&unknown), "\033[1;33m[tool]\033[0m true\n");
}

TEST(the_working_row_is_erased_by_what_comes_next) {
    Screen s;
    screen_open(&s, true);
    s.r.live = true;
    s.r.show_thinking = false;
    render_busy(&s.r, "working\xe2\x80\xa6");
    feed(&s, "reasoning", "{'delta': 'hmm'}");
    feed(&s, "reasoning", "{'delta': 'more'}");                 /* the same label is not drawn again */
    feed(&s, "text", "{'delta': 'Hi'}");
    render_close_line(&s.r);
    EXPECT_STR_EQ(screen_text(&s), "\033[2mworking\xe2\x80\xa6\033[0m\r\033[K"
                                   "\033[2mthinking\xe2\x80\xa6\033[0m\r\033[KHi\n");

    Screen off;                                                 /* not live (a headless run): never drawn */
    screen_open(&off, true);
    render_busy(&off.r, "working\xe2\x80\xa6");
    feed(&off, "tool_start", "{'name': 'bash', 'args': {'command': 'ls'}, 'output': '/x'}");
    EXPECT_LACKS(screen_text(&off), "working");
    EXPECT_LACKS(screen_text(&off), "running");
}

TEST(the_user_mark_is_a_prompt_only_interactively) {
    Screen plain, color, other;
    screen_open(&plain, false);
    screen_open(&color, true);
    screen_open(&other, true);
    color.r.interactive = true;
    char *a = render_user_mark(&plain.r, true), *b = render_user_mark(&color.r, true);
    char *c = render_user_mark(&color.r, false), *d = render_user_mark(&other.r, false);
    EXPECT_STR_EQ(a, "> ");
    EXPECT_STR_EQ(b, "\001\033[95m\002>\001\033[0m\002 ");
    EXPECT_STR_EQ(c, "\033[95m>\033[0m ");
    EXPECT_STR_EQ(d, "\033[95m\xe2\x96\x8c\033[0m ");
    free(a);
    free(b);
    free(c);
    free(d);
}

TEST(the_working_row_spins_and_counts_while_nothing_comes) {
    Screen s;
    screen_open(&s, true);
    s.r.live = s.r.animate = true;
    render_busy(&s.r, "working\xe2\x80\xa6");
    sleep_s(0.3);
    s.r.busy_since -= 75;           /* as if the model had been quiet for over a minute */
    sleep_s(0.2);
    feed(&s, "text", "{'delta': 'Hi'}");
    sleep_s(0.2);                   /* nothing is drawn once the row is down */
    render_stop(&s.r);
    const char *got = screen_text(&s);
    int frames = 0;
    for (const char *p = got; (p = strstr(p, " working\xe2\x80\xa6")); p++) frames++;
    EXPECT(frames >= 3);
    EXPECT_CONTAINS(got, "\r\033[2m\xe2\xa0");                  /* a braille frame starts each redraw */
    EXPECT_CONTAINS(got, " working\xe2\x80\xa6 1m 15s\033[0m\033[K");
    EXPECT_LACKS(got, " working\xe2\x80\xa6\033[0m\033[K\r\033[2m\xe2\xa0\x8b working\xe2\x80\xa6 0s");
    EXPECT(ends_with(got, "\r\033[KHi"));
}

TEST(one_blank_line_separates_blocks) {
    Screen s;
    screen_open(&s, false);
    fputs("> fix it\n", s.r.out);  /* the line the person typed, as readline leaves it */
    render_shown(&s.r);
    s.r.block = BLOCK_USER;
    feed(&s, "text", "{'delta': '\\n\\nLet me'}");               /* the model's own leading blank lines go */
    feed(&s, "text", "{'delta': ' look.\\n\\n'}");                /* and its trailing one is not doubled */
    feed(&s, "tool_start", "{'name': 'bash', 'args': {'command': 'ls'}, 'output': '/x'}");
    result(&s, "$ ls\na\n[exit 0, 0.0s]");
    feed(&s, "tool_start", "{'name': 'bash', 'args': {'command': 'true'}, 'output': '/x'}");
    result(&s, "$ true\n[exit 0, 0.0s]");
    feed(&s, "text", "{'delta': 'Done.'}");
    render_pad(&s.r);
    render_pad(&s.r);                                               /* one blank line, however often asked */
    EXPECT_STR_EQ(screen_text(&s), "> fix it\n\nLet me look.\n\n$ ls\n  a\n  [exit 0, 0.0s]\n\n$ true\n"
                                   "  [exit 0, 0.0s]\n\nDone.\n\n");
}

TEST(the_working_row_starts_where_the_next_block_will) {
    Screen s;
    screen_open(&s, true);
    s.r.live = true;
    fputs("x\n", s.r.out);
    render_shown(&s.r);
    s.r.block = BLOCK_USER;
    render_busy(&s.r, "working\xe2\x80\xa6");
    feed(&s, "text", "{'delta': 'Hi'}");
    EXPECT_STR_EQ(screen_text(&s), "x\n\n\033[2mworking\xe2\x80\xa6\033[0m\r\033[KHi");
}

/* ---- Markdown -------------------------------------------------------------------------------------------------- */
static char *md_plain(const char *text) {
    MdLook look = {.color = false, .accent = "36", .rail = "2;36", .width = 80};
    return markdown_render(text, strlen(text), &look);
}

TEST(markdown_marks_give_way_to_structure) {
    EXPECT_STR_EQ(md_plain("# Title\n\nSome **bold**, *it*, `code` and [a link](https://x.y).\n"),
                  "Title\n\nSome bold, it, `code` and a link (https://x.y).\n");
    EXPECT_STR_EQ(md_plain("- one\n- two\n  - nested\n- [x] done\n\nafter\n"),
                  "\xe2\x80\xa2 one\n\xe2\x80\xa2 two\n  \xe2\x80\xa2 nested\n"
                  "\xe2\x80\xa2 \xe2\x98\x91 done\n\nafter\n");
    EXPECT_STR_EQ(md_plain("3. three\n\n4. four\n   more\n"), "3. three\n\n4. four\n   more\n");
    EXPECT_STR_EQ(md_plain("> quoted\n> on\n"), "\xe2\x94\x82 quoted\n\xe2\x94\x82 on\n");
    EXPECT_STR_EQ(md_plain("```sh\nls\n\n  cd x\n```\n"), "\xe2\x96\x8e ls\n\xe2\x96\x8e \n\xe2\x96\x8e   cd x\n");
    EXPECT_STR_EQ(md_plain("| a | n |\n|---|--:|\n| long | 5 |\n"),
                  "a    \xe2\x94\x82 n\n\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\xbc"
                  "\xe2\x94\x80\xe2\x94\x80\nlong \xe2\x94\x82 5\n");
    EXPECT_STR_EQ(md_plain("Tom &amp; Jerry &#x2713; <b>raw</b> see https://x.y\n"),
                  "Tom & Jerry \xe2\x9c\x93 <b>raw</b> see https://x.y\n");
    EXPECT_STR_EQ(md_plain(""), "");
}

TEST(markdown_styles_with_color) {
    MdLook look = {.color = true, .accent = "36", .rail = "2;36", .width = 40};
    const char *text = "## Head\n\n**b** *i* `c` ~~s~~\n\n- item\n";
    char *got = markdown_render(text, strlen(text), &look);
    EXPECT_CONTAINS(got, "\033[0;1;36mHead\033[0m\n");
    EXPECT_CONTAINS(got, "\033[0;1mb\033[0m");
    EXPECT_CONTAINS(got, "\033[0;3mi\033[0m");
    EXPECT_CONTAINS(got, "\033[0;36mc\033[0m");
    EXPECT_CONTAINS(got, "\033[0;9ms\033[0m");
    EXPECT_CONTAINS(got, "\033[0;36m\xe2\x80\xa2 \033[0mitem\n");
    EXPECT_LACKS(got, "`");
    free(got);
}

TEST(markdown_reply_color_yields_to_accents) {
    MdLook look = {.color = true, .accent = "36", .rail = "2;36", .base = "34", .mark = "\xe2\x9d\xaf ", .width = 40};
    const char *text = "a **b** `c`\n";
    char *got = markdown_render(text, strlen(text), &look);
    /* the mark and the text are the reply's color; bold keeps it, a code span keeps its accent */
    EXPECT_CONTAINS(got, "\033[0;34m\xe2\x9d\xaf \033[0m\033[0;34ma ");
    EXPECT_CONTAINS(got, "\033[0;1;34mb\033[0;34m");
    EXPECT_CONTAINS(got, "\033[0;36mc\033[0;34m");
    EXPECT(ends_with(got, "\033[0m\n"));                                      /* no color leaks past the reply */
    free(got);
}

static char *md_at(const char *text, int width, bool color) {
    MdLook look = {.color = color, .accent = "36", .rail = "2;36", .width = width};
    return markdown_render(text, strlen(text), &look);
}

TEST(markdown_breaks_long_lines_between_words) {
    EXPECT_STR_EQ(md_at("one two three four five six\n", 20, false), "one two three four\nfive six\n");
    /* the next line keeps the item's indent and the quote's rail */
    EXPECT_STR_EQ(md_at("- one two three four five six\n", 20, false),
                  "\xe2\x80\xa2 one two three four\n  five six\n");
    EXPECT_STR_EQ(md_at("> one two three four five six\n", 20, false),
                  "\xe2\x94\x82 one two three four\n\xe2\x94\x82 five six\n");
    /* a word made of two spans is one word, and a character of several bytes is one column */
    EXPECT_STR_EQ(md_at("aaaa bbbb **cc**dd eeee ffff\n", 12, false), "aaaa bbbb\nccdd eeee\nffff\n");
    EXPECT_STR_EQ(md_at("\xc3\xa9\xc3\xa9 \xc3\xa9\xc3\xa9\n", 3, false), "\xc3\xa9\xc3\xa9\n\xc3\xa9\xc3\xa9\n");
    /* what has no space to break at is the terminal's; code is as it was written; no width, no breaks */
    EXPECT_STR_EQ(md_at("abcdefghijklmnop qr\n", 5, false), "abcdefghijklmnop\nqr\n");
    EXPECT_STR_EQ(md_at("```\none two three four five six\n```\n", 20, false),
                  "\xe2\x96\x8e one two three four five six\n");
    EXPECT_STR_EQ(md_at("one two three four five six\n", 0, false), "one two three four five six\n");
    /* a style goes on after the break, and does not run over the line's end */
    EXPECT_STR_EQ(md_at("aaaa **bbbb cccc** dd\n", 9, true),
                  "aaaa \033[0;1mbbbb\033[0m\n\033[0;1mcccc\033[0m dd\n");
}

/* A renderer on a pseudo-terminal 20 columns wide: only a terminal has a width to break lines at. */
static int narrow_open(Renderer *r) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    REQUIRE(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    REQUIRE(fcntl(master, F_SETFL, O_NONBLOCK) == 0);          /* reading it stops at what was shown */
    int slave = open(ptsname(master), O_RDWR | O_NOCTTY);
    REQUIRE(slave >= 0);
    struct winsize ws = {.ws_col = 20, .ws_row = 10};
    REQUIRE(ioctl(slave, TIOCSWINSZ, &ws) == 0);
    render_init(r, fdopen(slave, "w"), NULL);
    r->color = false;
    return master;
}

/* What it has shown since it was last asked, without the terminal's carriage returns. */
static char *narrow_shown(Renderer *r, int master) {
    char buf[1024];
    size_t len = 0;
    fflush(r->out);
    for (ssize_t n; (n = read(master, buf + len, sizeof buf - 1 - len)) > 0;) len += (size_t)n;
    buf[len] = 0;
    return str_replace(buf, "\r", "");
}

TEST(raw_text_breaks_between_words_as_it_streams) {
    Renderer r;
    int master = narrow_open(&r);
    r.markdown = false;
    event(&r, "reasoning", "{'delta': 'one two three fo'}");
    EXPECT_STR_EQ(narrow_shown(&r, master), "one two three");      /* "fo" may go on: held */
    event(&r, "reasoning", "{'delta': 'ur five six'}");
    event(&r, "text", "{'delta': 'seven eight nine ten eleven abcdefghijklmnopqrstuvwxyz'}");
    render_close_line(&r);
    EXPECT_STR_EQ(narrow_shown(&r, master), " four\nfive six\n\nseven eight nine ten\neleven\n"
                                            "abcdefghijklmnopqrstuvwxyz\n");
    r.markdown = true;                                              /* the formatted reply has the same width */
    event(&r, "reasoning", "{'delta': 'hm'}");
    event(&r, "text", "{'delta': '- one two three four five six'}");
    render_stop(&r);
    EXPECT_STR_EQ(narrow_shown(&r, master), "\nhm\n\n\xe2\x80\xa2 one two three four\n  five six\n");
    fclose(r.out);
    close(master);
}

TEST(a_markdown_reply_is_drawn_a_block_at_a_time) {
    Screen s;
    screen_open(&s, false);
    s.r.markdown = true;
    feed(&s, "text", "{'delta': '# Ti'}");
    feed(&s, "text", "{'delta': 'tle\\n\\n'}");
    EXPECT_STR_EQ(screen_text(&s) ? screen_text(&s) : "", "");     /* the heading might go on: held */
    feed(&s, "text", "{'delta': 'Some **bo'}");
    EXPECT_STR_EQ(screen_text(&s), "Title\n");
    feed(&s, "text", "{'delta': 'ld** text\\n\\n```\\na\\n\\nb'}");
    EXPECT_STR_EQ(screen_text(&s), "Title\n\nSome bold text\n");    /* a blank line in a code block ends nothing */
    feed(&s, "text", "{'delta': '\\n```\\n\\n  indented\\n\\nEnd'}");
    feed(&s, "tool_start", "{'name': 'bash', 'args': {'command': 'ls'}, 'output': null}");
    EXPECT_STR_EQ(screen_text(&s), "Title\n\nSome bold text\n\n\xe2\x96\x8e a\n\xe2\x96\x8e \n\xe2\x96\x8e b\n\n"
                                   "indented\n\nEnd\n\n$ ls\n");
    EXPECT(s.r.said);
}

TEST(held_markdown_is_drawn_when_the_turn_ends) {
    Screen s;
    screen_open(&s, false);
    s.r.markdown = true;
    feed(&s, "text", "{'delta': '1. a\\n2. *b*'}");
    render_close_line(&s.r);
    EXPECT_STR_EQ(screen_text(&s), "1. a\n2. b\n");
    feed(&s, "reasoning", "{'delta': 'hmm'}");                     /* thinking is never Markdown */
    feed(&s, "text", "{'delta': 'x'}");
    feed(&s, "reasoning", "{'delta': '**y**'}");
    render_close_line(&s.r);
    EXPECT_STR_EQ(screen_text(&s), "1. a\n2. b\n\nhmm\n\nx\n\n**y**\n");
}

TEST(display_colors_override_the_palette_and_output) {
    DisplayConfig display;
    display_config_init(&display);
    display.user = xstrdup("36");
    display.chrome = xstrdup("35");
    display.rail = xstrdup("2;35");
    display.add = xstrdup("34");
    display.del = xstrdup("33");
    display.reply = xstrdup("35");
    display.tool = xstrdup("32");
    Screen s;
    screen_open_display(&s, true, &display);
    EXPECT_STR_EQ(s.r.palette.user, "36");
    EXPECT_STR_EQ(s.r.palette.chrome, "35");
    EXPECT_STR_EQ(s.r.palette.rail, "2;35");
    EXPECT_STR_EQ(s.r.palette.add, "34");
    EXPECT_STR_EQ(s.r.palette.del, "33");
    EXPECT_STR_EQ(s.r.palette.reply, "35");
    EXPECT_STR_EQ(s.r.palette.tool, "32");
    s.r.interactive = true;
    char *mark = render_user_mark(&s.r, true);
    EXPECT_STR_EQ(mark, "\001\033[36m\002>\001\033[0m\002 ");
    free(mark);
    feed(&s, "text", "{'delta': 'Hi'}");
    render_close_line(&s.r);
    EXPECT_CONTAINS(screen_text(&s), "\033[0;35mHi\033[0m");
    feed(&s, "tool_start", "{'name': 'bash', 'args': {'command': 'ls'}, 'output': null}");
    EXPECT_CONTAINS(screen_text(&s), "\033[1;32m[bash]\033[0m ls");
    display_config_free(&display);
}

TEST(osc11_replies_are_incremental_and_classified) {
    static const char dark[] = "\x1b]11;rgb:0000/0000/0000\a";
    static const char light[] = "\x1b]11;rgb:ffff/ffff/ffff\x1b\\";
    for (size_t i = 0; i < sizeof dark - 1; i++) {
        size_t used = 99;
        EXPECT_INT_EQ(osc11_theme(dark, i, &used), OSC11_INCOMPLETE);
    }
    for (size_t i = 0; i < sizeof light - 1; i++) {
        size_t used = 99;
        EXPECT_INT_EQ(osc11_theme(light, i, &used), OSC11_INCOMPLETE);
    }
    size_t used = 0;
    EXPECT_INT_EQ(osc11_theme(dark, sizeof dark - 1, &used), OSC11_DARK);
    EXPECT_INT_EQ(used, sizeof dark - 1);
    EXPECT_INT_EQ(osc11_theme(light, sizeof light - 1, &used), OSC11_LIGHT);
    EXPECT_INT_EQ(used, sizeof light - 1);
    const char *short_light = "\x1b]11;rgb:f/f/f\a", *short_dark = "\x1b]11;rgb:0/0/0\a";
    EXPECT_INT_EQ(osc11_theme(short_light, strlen(short_light), &used), OSC11_LIGHT);
    EXPECT_INT_EQ(osc11_theme(short_dark, strlen(short_dark), &used), OSC11_DARK);
    static const char trailing[] = "\x1b]11;rgb:ffff/ffff/ffff\aXYZ";
    EXPECT_INT_EQ(osc11_theme(trailing, sizeof trailing - 1, &used), OSC11_LIGHT);
    EXPECT_INT_EQ(used, sizeof dark - 1);
    static const char *const bad[] = {
        "\x1b]10;rgb:0/0/0\a", "\x1b]11;rgb:00000/0/0\a", "\x1b]11;rgb:0/0\a",
        "\x1b]11;rgb:0/0/0x\a", "\x1b]11;rgb:0/0/0\x1bX", "\x1b]11;rgb:0//0\a", NULL
    };
    for (size_t i = 0; bad[i]; i++) EXPECT_INT_EQ(osc11_theme(bad[i], strlen(bad[i]), &used), OSC11_INVALID);
}

/* ---- ported from hax: control sequences, whole and in pieces of any size ---- */
TEST(control_sequences_are_dropped_however_they_are_cut) {
    static const char *const cases[][2] = {
        {"a\033[1;31mred\033[0mb", "aredb"},
        {"a\033]0;title\ab", "ab"},                                 /* OSC ended by BEL, by ST */
        {"a\033]52;c;ZXZpbA==\033\\b", "ab"},                       /* a write to the clipboard */
        {"a\033Pq#0\033\\b\033_apc\033\\c\033^pm\033\\d", "abcd"},  /* DCS, APC, PM */
        {"a\033(Bb\033cc", "abc"},                                  /* a character set, a reset */
        {"one\r\ntwo\rthree\b\f\v\016\017\177", "one\ntwothree"},
        {"a\033[31\nb", "a\nb"},                                    /* unfinished: a newline ends it */
        {"a\033]0;never ended\nb", "a\nb"},
        {"caf\xc3\xa9 \xe2\x9c\x93", "caf\xc3\xa9 \xe2\x9c\x93"},
        {"a\xc2\x9b" "31mb", "a31mb"},                              /* CSI as one character */
        {"end\033[", "end"},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        size_t len = strlen(cases[i][0]);
        for (size_t step = 1; step <= len; step++) {
            ControlFilter f = {0};
            sb out;
            sb_init(&out);
            for (size_t at = 0; at < len; at += step)
                strip_feed(&f, cases[i][0] + at, len - at < step ? len - at : step, &out);
            EXPECT_STR_EQ(out.s, cases[i][1]);
            sb_free(&out);
        }
    }
}
