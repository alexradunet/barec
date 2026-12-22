# Rules for coding agents in this repository

barec itself loads this file into the first message of a session started here. Other agents that read `AGENTS.md`
do the same.

## Commands

```bash
make                                         # build/barec; must build without warnings
make test T=<name>                           # the tests whose name contains <name> (run this while iterating)
make test                                    # every test (~15 seconds)
make san                                     # every test against an address/undefined-behaviour sanitizer build
make check                                   # source rules the compiler does not check: banned calls, line length
make tidy                                    # (clang-tidy) the checks in .clang-tidy; advisory, read what it reports
make fuzz                                    # (clang) each parser in fuzz/fuzz.c under libFuzzer for FUZZ_SECONDS
```

The tests are C, like the program: `tests/test_*.c`, built with `tests/t.c` (the runner: each `TEST` in a forked
child with its own folder and `$BAREC_HOME`, in parallel) and `tests/fake_chat.c` (the fake model server) into
`build/run-tests`, which links barec's own objects. A test calls barec's functions directly, runs the binary with
`BAREC(...)`, or drives it on a pseudo-terminal with `TERM_START(...)`; `tests/t.h` is the whole API. The binary has no
test hooks: `t_agent_run` runs a turn in-process where a test needs it.

## Layout

- `prompt.md`: the system prompt, compiled into the binary byte for byte.
- `src/agent.c`: the agent loop; `src/bash.c`: the one tool and its description (`tool_specs`); `src/chat.c`: the
  OpenAI-compatible Chat Completions requests, the only model service; `src/http.c`, `src/sse.c`: transport.
- `src/session.c`: sessions on disk (the lock, `state.json`, create and fork), trust, skills and the first message's
  context (`context_block`); `src/config.c`: settings (the `SETTINGS` table: a new setting is one row), defaults and
  the config and state folders.
- `src/repl.c`, `src/render.c`: the interactive session, a readline prompt that scrolls; `src/cli.c`: the commands.
- `skills/`: the built-in skills, compiled into the binary byte for byte like `prompt.md` (`BUILTIN_SKILLS` in
  `src/session.c`).
- `vendor/`: cJSON and md4c; `src/markdown.c` draws md4c's parse for the terminal. `tests/`: the tests;
  `tests/golden/` holds what the model must keep seeing, recorded from barec itself. `fuzz/`: the fuzz targets, one per
  parser of outside input, and their corpus, which `make test` replays.
- `docs/philosophy.md` says what barec is and what it leaves out; `docs/barec-plan.md` is the plan being carried out.

## Safe C

C has no borrow checker, so these rules stand in for one. `make check` and the warning flags enforce what a tool can;
the rest is checked in review.

- Every allocation has one owner, named in a comment where it is not obvious, and one matching `*_free`. A function
  that can fail after allocating releases everything on every path, through one exit (`goto out`) when there are
  several. A pointer that stays reachable after `free` is set to NULL.
- Strings grow through `sb_*` and arrays through `xreallocarray`; never compute `n * size` or `len + extra` for an
  allocation without checking it for overflow first. Copy into a fixed buffer only with `snprintf`, and check its
  return for truncation.
- Banned in `src/` and `fuzz/` (`BANNED` in the Makefile): `strcpy strcat strncpy strncat sprintf vsprintf gets strtok
  sscanf`, `atoi atol atoll atof` (use `strtol`/`strtod` and check `end` and `errno`), `localtime gmtime ctime asctime`
  (the render thread: use the `_r` forms), and `tmpnam mktemp` (another program can take the name first: use `mkstemp`
  or `mkdtemp`). A new function that overruns, truncates silently, or keeps static state is added to the list.
- Check every return that can fail: allocation is `xmalloc`/`xrealloc`, which abort; for files, descriptors, `fork`
  and `exec`, handle the error and close what was opened on every path.
- Fix a warning by fixing the code; never silence it with a cast, a pragma or a removed flag.
- A new parser of outside input (the network, files, the model) gets a target in `fuzz/fuzz.c` and a seed in
  `fuzz/corpus/`; an input the fuzzer crashed on goes into the corpus with its fix.
- A bug fix comes with a test that fails without the fix. Before committing run `make`, `make test` and `make check`,
  and `make san` for any change to memory, parsing, strings or processes.
- A function does one thing a reader can name, in under 50 lines where it can. `make check` fails a function over
  110 (the longest today is 103): split where the meaning splits, never just to get under it. Call or extend code that
  already does a job; do not copy it.
- Keep a change to one purpose: no helper, setting, flag or abstraction the change itself does not use, and no
  reformatting of code it does not touch.

## Rules

- What the model sees (`prompt.md`, the tool description in `tool_specs`, the status line in `agent_status_line`,
  harness notes, the first message's context block in `context_block`) is not changed as part of another task. Ask
  first. The tests in `tests/golden/` guard it.
- A new feature has to pass "The bar for a new feature" in `docs/philosophy.md` before it is written.
- Both front ends run a message the same way: `agent_open`, `agent_submit` (one `Outcome`: what the terminal shows,
  the JSON `result`, the saved status and the exit status), `agent_free`. Output goes through `agent_observe` only;
  nothing writes a history to disk. A save that fails stops the turn: never send, run or retry anything on top of
  state that was not kept ([docs/sessions.md](docs/sessions.md)).
- barec stays as minimal as possible, at its core: at every new generation of models, what the model sees and what the
  harness does is tried without each part, and what is no longer needed goes, measured before and after
  ([docs/philosophy.md](docs/philosophy.md#strip-the-harness-at-every-model-leap)). Such a removal is its own change.
- Do not add a feature that decides something for the model: no plan mode, todo tool, sub-agent tool, automatic
  compaction or approval prompt.
- A change in behaviour comes with a test. Never call a real model API from a test.
- Dependencies are libc, libcurl, readline and the vendored cJSON and md4c (Markdown in the interactive session).
  Do not add another. Code must build with `-std=c11 -Wall -Wextra -Werror` on Linux, macOS and the BSDs: use
  POSIX, and guard anything else.
- The version lives in one place: `BAREC_VERSION` in `src/barec.h`.
- Do not edit `CHANGELOG.md` in ordinary pull requests; maintainers update it at release time to avoid merge conflicts.
- Lines are at most 120 characters. Comments say why, not what.
- Never write credentials or tokens to a log, transcript or test fixture.
- Do not commit temporary debugging or reproduction artifacts (such as local `reproductions/` scripts or screenshots).
- After implementing a feature and verifying that its tests pass, commit your changes for that feature.
- Commit only your own changes; leave unrelated or pre-existing changes untouched unless explicitly asked to
  include them.
- Do not push or tag unless asked.
