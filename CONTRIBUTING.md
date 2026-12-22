# Contributing

Contributions and suggestions are welcome.

## Before you write code

Open an issue first for anything larger than a small fix, and say what you intend to change. It saves you from
writing something that will not be merged.

barec has one design rule: **minimal for the model, complete for the human.**

- Changes that serve the person at the keyboard (display, sessions, export, installation) are welcome.
- Changes that decide something for the model are out of scope: plan mode, todo tools, built-in sub-agents, automatic
  compaction, per-command approval prompts, fixed poll intervals.
- Changes to what the model sees (the system prompt in `prompt.md`, the tool description, the status line, harness
  notes, the first message's context block) change benchmark behaviour. Such a pull request needs evidence that it
  helps. The tests compare these byte for byte with recordings in `tests/golden/`.
- A new feature has to pass "The bar for a new feature" in [docs/philosophy.md](docs/philosophy.md).

## Pull requests

```bash
make                       # must build without warnings (-Wall -Wextra -Werror)
make test                  # the C tests drive the binary against a fake model server
make san                   # the same tests under the address and undefined-behaviour sanitizers
```

All of these must pass; CI runs them on Linux, and the first two on macOS too (see [docs/ci.md](docs/ci.md)). In
addition:

- Add or update a test for any change in behaviour. Tests never call a real model API.
- Keep the dependencies to libc, libcurl, readline and the vendored cJSON and md4c.
- Lines are at most 120 columns. Comments say why, not what.
- Do not edit [CHANGELOG.md](CHANGELOG.md) in ordinary pull requests; maintainers update it at release time.
- Keep a pull request to one change.
- For changes to the terminal interface, paste a before/after terminal snippet in the pull request description.

AI-assisted pull requests are welcome. Please test the change yourself, describe in plain language what changed and
how you verified it, and disclose AI assistance in the pull request template. Run your agent from the repository root
so it loads [AGENTS.md](AGENTS.md).

## Layout

```
prompt.md          the system prompt, compiled into the binary ({transcript_path} and {image_part} filled in at start)
src/main.c         entry point; cli.c the command line and its commands
src/agent.c        the agent loop: open, submit and close a session, and the saves; bash.c the one tool; chat.c the
                   Chat Completions requests; sse.c, http.c transport
src/session.c      sessions on disk (lock, state.json, create, fork), trust, skills and the first message's context
src/config.c       barec's folders, the person's settings and defaults, what the model server says about itself
src/repl.c         the interactive session; render.c its output
src/text.c         wording shared by several parts; util.c strings, files, hashes, JSON and processes
vendor/            cJSON, md4c (the Markdown parser that src/markdown.c draws from)
tests/             the C tests (t.h is their API); golden/ holds what the model must keep seeing
```

## Reporting bugs

Use the bug template. Include the version (`barec --version`), the operating system, the model server and model,
and the steps to reproduce. A session's `transcript.json` and `state.json`, or the output of `barec -p --json`, show
what happened; check them for secrets before you attach them.

Security problems are not reported in issues: see [SECURITY.md](SECURITY.md).

## Releases

See [the release checklist](docs/releasing.md).
