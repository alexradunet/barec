# barec, for GNU make (gmake on the BSDs). `make` builds build/barec, `make install` copies it to
# $(DESTDIR)$(PREFIX)/bin. `make test` also builds the test runner build/run-tests, which links the same objects, and
# runs every test against build/barec; `make test T=name` runs those whose name contains name. `make san` does the same
# in build/san-test with the address and undefined-behaviour sanitizers.
# -pthread: the working row animates from a thread of its own (src/render.c).
CC ?= cc
PREFIX ?= /usr/local
CFLAGS ?= -O2 -g
BUILD ?= build
# -Wformat=2 checks every printf-style format, so none is built at run time; -Wimplicit-fallthrough wants a case that
# runs into the next to say so. The rest catch what -Wall leaves: a name that hides another, a narrowing or
# sign-changing conversion, a function without a prototype, a cast that drops const, a variable-length array.
WARN = -std=c11 -Wall -Wextra -Werror -Wformat=2 -Wimplicit-fallthrough -Wshadow -Wconversion -Wstrict-prototypes \
       -Wmissing-prototypes -Wcast-qual -Wvla -Wpointer-arith -Wundef
DEFS = -D_XOPEN_SOURCE=700 -D_DEFAULT_SOURCE
UNAME := $(shell uname -s)
# _XOPEN_SOURCE hides the BSD calls (flock, ...) on macOS unless they are asked for, and the system readline there
# is libedit: use Homebrew's GNU readline when it is installed.
ifeq ($(UNAME),Darwin)
DEFS += -D_DARWIN_C_SOURCE
READLINE_PREFIX := $(shell brew --prefix readline 2>/dev/null)
ifneq ($(READLINE_PREFIX),)
DEFS += -I$(READLINE_PREFIX)/include
LDFLAGS += -L$(READLINE_PREFIX)/lib
endif
endif
ifneq ($(filter FreeBSD OpenBSD NetBSD DragonFly,$(UNAME)),)
DEFS += -D__BSD_VISIBLE=1 -I/usr/local/include
LDFLAGS += -L/usr/local/lib
endif
ifdef SAN
CFLAGS = -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer
LDFLAGS += -fsanitize=address,undefined
endif
LIBS = $(shell curl-config --libs 2>/dev/null || echo -lcurl) -lreadline -lm
PROMPT = prompt.md
SRCS = $(wildcard src/*.c)
OBJS = $(SRCS:src/%.c=$(BUILD)/%.o) $(BUILD)/cJSON.o $(BUILD)/md4c.o $(BUILD)/prompt_md.o $(BUILD)/skill_context_md.o \
	$(BUILD)/skill_memory_md.o

all: $(BUILD)/barec

$(BUILD)/barec: $(OBJS)
	$(CC) $(LDFLAGS) -pthread -o $@ $(OBJS) $(LIBS)

$(BUILD)/%.o: src/%.c src/barec.h vendor/cJSON.h vendor/md4c.h | $(BUILD)
	$(CC) $(WARN) $(DEFS) $(CFLAGS) -pthread -c -o $@ $<

$(BUILD)/cJSON.o: vendor/cJSON.c vendor/cJSON.h | $(BUILD)
	$(CC) -std=c11 $(CFLAGS) -c -o $@ $<

$(BUILD)/md4c.o: vendor/md4c.c vendor/md4c.h | $(BUILD)
	$(CC) -std=c11 $(CFLAGS) -c -o $@ $<

# The system prompt and the built-in skills go into the binary byte for byte, as NAME[] and NAME_LEN.
EMBED = { echo 'const char $(1)[] = {'; od -An -v -tx1 $< | sed 's/ \([0-9a-f][0-9a-f]\)/0x\1,/g'; \
	  echo '0x00};'; echo 'const unsigned int $(1)_LEN = sizeof($(1)) - 1;'; } > $@

$(BUILD)/prompt_md.c: $(PROMPT) | $(BUILD)
	$(call EMBED,PROMPT_MD)

$(BUILD)/skill_context_md.c: skills/context/SKILL.md | $(BUILD)
	$(call EMBED,SKILL_CONTEXT_MD)

$(BUILD)/skill_memory_md.c: skills/memory/SKILL.md | $(BUILD)
	$(call EMBED,SKILL_MEMORY_MD)

$(BUILD)/%_md.o: $(BUILD)/%_md.c
	$(CC) -std=c11 $(CFLAGS) -c -o $@ $<

# The C tests: every program object but main.o, so a test calls barec's functions directly, and the runner in tests/.
TEST_SRCS = $(wildcard tests/*.c)
TEST_OBJS = $(TEST_SRCS:tests/%.c=$(BUILD)/tests/%.o) $(BUILD)/tests/fuzz.o

$(BUILD)/run-tests: $(filter-out $(BUILD)/main.o,$(OBJS)) $(TEST_OBJS)
	$(CC) $(LDFLAGS) -pthread -o $@ $^ $(LIBS)

$(BUILD)/tests/%.o: tests/%.c tests/t.h src/barec.h vendor/cJSON.h
	@mkdir -p $(BUILD)/tests
	$(CC) $(WARN) $(DEFS) $(CFLAGS) -pthread -DBAREC_ROOT='"$(CURDIR)"' -c -o $@ $<

$(BUILD)/tests/fuzz.o: fuzz/fuzz.c fuzz/fuzz.h src/barec.h vendor/cJSON.h
	@mkdir -p $(BUILD)/tests
	$(CC) $(WARN) $(DEFS) $(CFLAGS) -pthread -c -o $@ $<

$(BUILD):
	mkdir -p $(BUILD)

test: $(BUILD)/barec $(BUILD)/run-tests
	ASAN_OPTIONS=detect_leaks=1 BAREC_BIN=$(BUILD)/barec $(BUILD)/run-tests $(T)

san:
	$(MAKE) SAN=1 BUILD=build/san-test test

# The source rules a compiler does not check (AGENTS.md): no call to a libc function that overruns a buffer, cuts a
# string without saying so, parses without reporting errors or shares static state between threads; no function over
# FUNC_LINES lines; no line over 120 characters. Tests may use the calls on input they write themselves.
BANNED = gets sprintf vsprintf strcpy strcat strncpy strncat strtok sscanf atoi atol atoll atof localtime gmtime \
	 asctime ctime tmpnam mktemp
empty :=
BANNED_RE = ($(subst $(empty) $(empty),|,$(strip $(BANNED))))
CHECKED = src/*.c src/*.h fuzz/*.c fuzz/*.h
# A function's body, from the line ending in ") {" to the "}" in column 0. The longest today is 103 lines: this stops
# growth past it, and AGENTS.md asks for much less in new code.
FUNC_LINES = 110
check:
	@bad=$$(grep -nE '(^|[^A-Za-z0-9_])$(BANNED_RE)[[:space:]]*\(' $(CHECKED)); \
	if [ -n "$$bad" ]; then echo "$$bad"; echo "make check: a banned function (AGENTS.md, Safe C)"; exit 1; fi
	@big=$$(awk -v max=$(FUNC_LINES) 'FNR == 1 {f = 0} !f && /\) \{$$/ {f = FNR; next} \
	    f && /^\}/ {if (FNR - f - 1 > max) print FILENAME ":" f ": " FNR - f - 1 " lines"; f = 0}' $(CHECKED)); \
	if [ -n "$$big" ]; then echo "$$big"; echo "make check: functions over $(FUNC_LINES) lines (AGENTS.md)"; exit 1; fi
	@long=$$(awk 'length > 120 {print FILENAME ":" FNR}' $(CHECKED) tests/*.c tests/*.h Makefile install.sh); \
	if [ -n "$$long" ]; then echo "$$long"; echo "make check: lines over 120 characters"; exit 1; fi

# .clang-tidy says which checks and why. The flags are the build's, so clang also reports its own warnings here.
TIDY ?= clang-tidy
tidy:
	$(TIDY) --quiet $(SRCS) fuzz/fuzz.c -- $(WARN) $(DEFS) -pthread

# libFuzzer, so clang: `make fuzz` builds barec's objects with coverage and the sanitizers in build/fuzz, then runs each
# target in fuzz/fuzz.c for FUZZ_SECONDS on fuzz/corpus/<target> plus what earlier runs found in build/fuzz/corpus.
# An input that crashes is written as build/fuzz/crash-*: fix the bug, then copy the input into fuzz/corpus/<target>,
# where every `make test` replays it.
FUZZ_CC ?= clang
FUZZ_SECONDS ?= 60
FUZZ_TARGETS = sse markdown json osc11 display_config chat_stream strip_controls bash_timeout
FUZZ_SAN = -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer
ifdef FUZZ
CC = $(FUZZ_CC)
CFLAGS = -O1 -g $(FUZZ_SAN) -fsanitize=fuzzer-no-link
endif

$(BUILD)/fuzz-%: fuzz/fuzz.c fuzz/fuzz.h $(filter-out $(BUILD)/main.o,$(OBJS))
	$(CC) $(WARN) $(DEFS) $(CFLAGS) -fsanitize=fuzzer -pthread -DFUZZ_TARGET=fuzz_$* -o $@ \
	    fuzz/fuzz.c $(filter-out $(BUILD)/main.o,$(OBJS)) $(LIBS)

fuzz:
	$(MAKE) FUZZ=1 BUILD=build/fuzz $(FUZZ_TARGETS:%=build/fuzz/fuzz-%)
	for t in $(FUZZ_TARGETS); do \
	    mkdir -p build/fuzz/corpus/$$t && \
	    build/fuzz/fuzz-$$t -max_total_time=$(FUZZ_SECONDS) -artifact_prefix=build/fuzz/ \
	        build/fuzz/corpus/$$t fuzz/corpus/$$t || exit 1; \
	done

# Copied beside the old binary, then renamed over it: cp onto a barec that is running fails (ETXTBSY), and a rename
# is atomic, so a barec started meanwhile gets the old binary or the new one, never half of one.
install: $(BUILD)/barec
	mkdir -p $(DESTDIR)$(PREFIX)/bin
	cp $(BUILD)/barec $(DESTDIR)$(PREFIX)/bin/.barec.new
	chmod 755 $(DESTDIR)$(PREFIX)/bin/.barec.new
	mv -f $(DESTDIR)$(PREFIX)/bin/.barec.new $(DESTDIR)$(PREFIX)/bin/barec

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/barec

clean:
	rm -rf $(BUILD) build/test build/san-test build/fuzz

.PHONY: all test san check tidy fuzz install uninstall clean
