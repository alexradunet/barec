# Plan: from the Freehand C port to barec

This plan turns the C port of Freehand into barec, a project of its own whose approach is set out in
[philosophy.md](philosophy.md). It records the decisions made and the order of the work. All six phases are done.

Some of what the phases added or kept was removed later. The text below is left as it was carried out; as of today:

- **Sessions:** `journal.jsonl` and `outputs/` gave way to `state.json`, `lock` and `log/` ([sessions.md](sessions.md)).
  `--json` prints events that are not stored.
- **Inside a session:** `/effort`, `/model`, `/context` through `$PAGER`, the `fzf` key and the notice when a turn ends
  are gone. `--effort`, `--model`, Tab completion of `@path` and `/edit` stay.
- **Commands:** `trace`, `doctor`, `check`, `gc` and the Markdown export are gone.
- **Tests:** they are C now (`tests/test_*.c`), so the Python files and `uv run pyflakes tests` no longer apply.

## Decisions

| Question | Decision |
|---|---|
| The agent loop | Freehand's: one `bash` tool, a transcript the model edits, a status line. |
| `prompt.md`, the tool description, the status line | Unchanged. |
| Hooks, MCP client, user slash commands, ACP | Removed from the binary. |
| Compaction | None, neither automatic nor typed. |
| File checkpoints, `/undo`, `/diff` | Removed; use git. |
| Compatibility with the Python Freehand | Dropped. The C program becomes the reference for its own fixtures. |
| Model services | OpenAI-compatible Chat Completions servers, local or hosted, detected once per session. |
| Terminal | The scrolling readline prompt; `fzf`, `$EDITOR` and `$PAGER` are run, not linked. |
| Kept | Skills, the call trace and `trace` command, Markdown export, `doctor`, `check`. |
| Sessions | A directory each: `config.json`, `transcript.json`, `journal.jsonl` and command outputs. |
| Added | Reasoning effort, `@path` with `fzf`, exit statuses, a notice, server detection, `/context` in `$PAGER`. |
| Name and paths | `barec`; XDG paths (`$XDG_CONFIG_HOME/barec`, `$XDG_STATE_HOME/barec`). |
| Companions (an MCP CLI, a Neovim plugin, a sandbox script) | Not now. |

## Size

`src/` holds 11,974 lines today, headers included; `vendor/` is not counted.

| Step | Lines |
|---|---|
| Remove MCP (`mcp.c`), ACP (`acp.c`), hooks (`hooks.c`), checkpoints (`snapshots.c`) | −3,964 |
| Remove user commands, the commands and flags that served the removed features, their declarations | about −350 |
| Remove Python compatibility (`py_json_error`, Python-era layouts, Python-style "None" output) | about −200 |
| Simplify the rest (see phase 3) | about −600 |
| Add the new features | about +450 |
| **Result** | **about 7,300** |

## Phases

Each phase ends with `make` free of warnings, `uv run pyflakes tests` silent, `make test` and `make san` passing, and
its own commit.

### 0. Make `main` reliable

Done. The failing tests, the unchecked save, the timeout cast, descriptor closing and the retry jitter are fixed.

- Fix the two failing tests:
  - `test_c_continues_a_session_python_wrote` only passes as root, because its fixture records `as root`.
  - The ACP stdout test raises `BrokenPipeError` while it closes the pipe.
- `agent_save_transcript` (`src/agent.c`) ignores `write_file_atomic`'s result but records the new hash. A failed save
  then reads as a person's edit and drops the turn. Keep the old hash when the write fails.
- `(long)seconds` in `src/bash.c` overflows for a huge `timeout_s`. Check the double's range before the cast.
- Children close only descriptors 3 to 255. Close every inherited descriptor, and use `write`, not `dprintf`, after
  `fork`.
- Seed the retry jitter.

### 1. Cut

Done. ACP, MCP, hooks, checkpoints, user commands and Python compatibility are gone.

One commit per feature, with its tests and docs:

1. ACP: `src/acp.c`, `tests/test_acp_stdio.py`, `docs/acp.md`.
2. MCP: `src/mcp.c`, `tests/test_mcp_cli.py`, the `mcp` command, `/mcp`.
3. Hooks: `src/hooks.c`, the hook tests, the settings.
4. Checkpoints: `src/snapshots.c`, `/undo`, `/diff`, the snapshot tests.
5. User commands: `usercommand_*` in `src/session.c`, their tests and fixtures.
6. Python compatibility: `py_json_error` gives way to cJSON's error position.
   - What the model sees in a JSON error changes. The prompt does not.
   - `py_session*` and `py_snapshot.json` go.
   - `gc` stops emptying `trash/`.
   - Export stops printing "None".
   - The remaining golden fixtures are recorded again from the C program.

### 2. Rename

Done. The binary, headers, variables, docs and CI say `barec`; paths follow XDG.

- Rename `freehand` to `barec`: binary, `freehand.h`, `FREEHAND_VERSION`, environment variables, docs, CI and
  `install.sh`.
- Move to XDG paths. With no migration, `~/.freehand` is not read.
- Keep the MIT notice and the credit to Freehand and hax in `THIRD_PARTY_NOTICES.md` and the README.
- Rewrite `AGENTS.md`:
  - The rule that freezes what the model sees stays.
  - The golden tests are described as recorded from barec.
  - The rules on the removed features go.
  - New features must pass the bar in `philosophy.md`.

### 3. Simplify

Done. One settings table, one command table each, shared helpers, and `--json` streams the journal (since removed).

These changes do not alter what the model sees:

- One settings table, which serves defaults, user config, flags and request fields. Adding a setting becomes one row.
- One table for slash commands, and one for subcommands; `/help` and the usage text are generated from them.
- One retry loop instead of the two nested ones in `src/agent.c`.
- Remove what only hosted providers send:
  - quota and billing codes
  - refusals
  - `max_completion_tokens`
  - the Anthropic and Gemini error wordings
- Chat replies stop being rewrapped as Responses objects.
- Shared helpers, one each, for:
  - starting a child process
  - reading `transcript.json`
  - choosing the session to open
  - reading the `/models` list (this also fixes Ollama's list in `/model` and in the model chosen for a new session)
  - the `TMPDIR`, editor and trailing-slash fallbacks
- Sessions shrink to `config.json`, `transcript.json`, `journal.jsonl` and `outputs/`, and `--json` streams the
  journal's records.
- Test helpers copied between test files move to `tests/c_helpers.py`.

### 4. Add

Done. Exit statuses, `/props` detection, `--effort`, `@path` with `fzf`, the notice and `/context` in `$PAGER`.
Of these, `fzf`, the notice and `/context` were removed later.

Each item comes with tests against the fake server:

- **Exit statuses:**
  - 0 when the task is done
  - 1 on an error
  - 2 when the run stops at a limit (`max_turns`, a full context)
  - 130 when interrupted
- **Server detection:** reduced to llama.cpp's `/props`, asked only when `context_window` is not set. Detecting the
  kind of server (Ollama's `/api/version`) was dropped: every server takes the same top-level `reasoning_effort`, so
  the kind was only displayed, and the probe cost up to 2 s a session and sent the API key to one more address.
- **Reasoning effort:**
  - Set with `--effort` or `/effort`; unset by default, which sends nothing.
  - One top-level `reasoning_effort` field for every server (checked against current llama.cpp and Ollama).
  - `request_extra` still wins.
- **`@path` mentions:** stay as text the model reads. A key runs `fzf` when it is installed.
- **A notice when a turn ends:** a terminal bell, or OSC 9 where the terminal supports it.
- **`/context` through `$PAGER`:** read-only. `$EDITOR` stays for editing the transcript.

### 5. Document

Done. The README, usage, config, philosophy and changelog describe barec.

- The README states barec's idea and links to `philosophy.md`.
- `docs/usage.md` and `docs/config.md` are rewritten for barec.
- `docs/c-migration-plan.md`, `docs/bug-fixes.md` and `docs/releases/0.1.*` go. Git history keeps them.
- `CHANGELOG.md` starts again at barec's first release.

## Open questions

- Whether `max_turns` keeps its current default for `-p` runs, now that exit status 2 reports it.

## Known issues

None known. Fixed since: `/model` reads Ollama's list (one `fetch_models`), `tool_output_max_chars` is a user
setting, and its default follows a small context window.
