# Usage

## Commands

```bash
cd your/project
barec                  # interactive session in this directory
barec "fix the failing test"      # the same, with a first message
barec -c               # continue the last interactive session here (--resume ID for another)
barec -p "fix the failing test"   # headless: activity on stderr, the final reply on stdout
barec -p "..." --json  # headless with its events, one JSON object per line, on stdout
barec -c -p "and now the tests"   # headless: the next message of the last session here (--resume ID for another)
git diff | barec -p -  # headless: the task is read from standard input
barec --model qwen3-coder --api-base http://localhost:11434/v1    # another server or model for this session
barec -c --model NAME --effort high   # go on in the last session here with another model and effort
barec models           # the models the server lists
barec skills           # the skills a session here is told about
barec fold T N FILE    # replace turns 1..N of transcript T with the summary in FILE (- for stdin)
barec sessions         # list (--all, --limit N); `sessions rm ID [-y]` deletes one
```

`--model`, `--api-base`, `--api-key-env` and `--effort` (reasoning effort: `none`, `low`, `medium`, `high`, ...)
go before a command (`barec --api-base URL models`). `--fork` with
`-c` or `--resume` goes on in a copy of the session and leaves the one picked as it was. `barec --version` prints
the version.

## The model server

barec talks to one kind of service: an OpenAI-compatible Chat Completions server (`POST <api_base>/chat/completions`
with tools and streaming). It can run on your own machine or be hosted. For example, with local servers:

```bash
llama-server -m MODEL.gguf --jinja                    # llama.cpp: barec's default address, http://localhost:8080/v1
barec

ollama serve                                          # Ollama
barec --api-base http://localhost:11434/v1 --model qwen3-coder

barec --api-base http://localhost:1234/v1          # LM Studio's server
```

For a hosted provider, set `--api-base` to its OpenAI-compatible `/v1` endpoint and `--model` to its model name.
Authentication is optional. When the server wants a key, put it in an environment variable and name the variable:
`--api-key-env MY_KEY` (or `"api_key_env": "MY_KEY"` in `~/.config/barec/config.json`). The key is sent as
`Authorization: Bearer ...` to that address only; without `api_key_env` no key is sent. The model's commands inherit
your environment without that variable.

When a new session starts without a model named (`--model` or `"model"` in config.json), barec asks the server's
`/models` once and takes the first model it lists, or `local` if there is no answer. It also asks llama.cpp's
`/props` for the context size the server was started with, but only when `context_window` is not set; other servers
do not answer that, and the context window is then unknown unless you set `context_window` in config.json. The window is only shown (status line, `/status`);
nothing is done automatically when the context fills up: a request the server refuses as too long ends the turn
with "the context no longer fits the model's window", and the model, or you with `/edit`, shortens the
transcript.

A session keeps the `api_base` and `api_key_env` it was started with: on a resumed session `--api-base` and
`--api-key-env` are ignored (barec says so), while `--model` and `--effort` apply for that run. There is no command
inside a session to change them: leave it and start it again, `barec -c --model NAME --effort high`. To make a
model or effort your default, set `model` or `reasoning_effort` in `~/.config/barec/config.json`.

The model needs to call tools reliably; with llama.cpp that usually means `--jinja` and a model with a tool-calling
chat template. To see that a server works, list its models and run one small task in an empty folder:

```bash
barec models
cd "$(mktemp -d)" && barec -p "run pwd with bash, then say what it printed" --json
```

The events show whether the model called the tool (`tool_start`, `tool_result`) and how the run ended (`result`).

Every setting is in [config.md](config.md).

## In a session

The interactive session is a line-based prompt (readline) in a terminal that scrolls: there is no full-screen view.
Above the prompt you see the model's reply as it streams (its reasoning dimmed, when the server sends it), a line for
each command it runs followed by the last six lines of the output (all of it is in the session's `log/outputs/`), a
line when the transcript was edited, and retries. One blank line separates what you sent, the reasoning, the reply and
each command. `/stats` adds a dim line after each turn with the model, the context used (of the window, when known) and
the session's tokens; `/status` shows them at any time.

On a terminal with color (not `NO_COLOR`, not `TERM=dumb`), the interactive display keeps the conversation at the left
margin: your prompt is `> `, reasoning is dim and italic, replies keep their own color, commands are labeled
`[bash] command`, and command output is indented two spaces. Blank lines alone separate roles; there are no decorative
role rails or separator rules to end up in copied text. Markdown's own markers, such as bullets and quote rails, remain.
A line of a reply or of reasoning longer than the terminal is wide breaks between words and keeps its indent; code
blocks, tables and a word longer than a line are left to the terminal, and output that is not a terminal gets no
breaks. Plain output, `NO_COLOR` and headless runs keep their original layout. A command's output is cut to the terminal's width.
Output that is a unified diff (it has a `@@ -a,b +c,d @@` hunk or a
`diff --git` line, as `git diff` prints) shows added lines green and removed ones red. While the model works, a dim
spinner with `working…`, `thinking…` (when reasoning is hidden) or `running…` (while a command runs) holds the last
line until something is shown; after 10 seconds it counts them. Escape sequences in a command's output, the model's replies and thinking, and error texts are never
passed to the terminal. 256 colors are used when `TERM` says `256color` or `COLORTERM` is set. In `auto` mode an
interactive startup asks the terminal its background once with OSC 11, then falls back to `COLORFGBG` and the
built-in default; explicit `dark` and `light` modes skip the query. Reply, prompt, Markdown, diff and command colors
are configurable globally in `config.json` and through `programs.barec.display` on NixOS, without entering session
or model configuration ([display settings](config.md#global-display-settings)).

| Key | What it does |
|---|---|
| Enter | send the line |
| Enter while the model works | buffer the line without echo, then read it at the next prompt |
| Ctrl-C while the model works | stop the turn: the model call and the running command |
| Ctrl-C at the prompt | clear what is typed |
| Ctrl-D, `/quit` | leave; the conversation stays in the terminal's scrollback |
| Tab on a word that starts with `@` | complete a file path of the working folder, keeping the `@` |
| ↑, ↓, Ctrl-R | readline's history of what you sent in this run (it is not saved between runs) |

An `@path` is sent as typed: barec does not read the file for you; the model opens it itself. That makes a prompt file
reusable: `review @prompts/review.md`.

Limits: a path with spaces is inserted as it is, unquoted, so the model sees the words split; write it in a way the
model will understand (barec invents no quoting rules).

| Command | What it does |
|---|---|
| `/help` | the commands and the keys |
| `/status` | the session directory, the folder and its trust, the server, the key variable, context, tokens |
| `/edit` | open the model's transcript in `$VISUAL` or `$EDITOR` (else `vi`); the edited file is used from your next message |
| `/new` | start a new session in this directory |
| `/resume`, `/resume N`, `/resume ID` | list this directory's sessions, or switch to one by number or ID prefix; a session of another folder moves `@` files and skills to that folder |
| `/fork` | go on in a copy of this session; the original stays as it was |
| `/rename TITLE` | give this session a title |
| `/thinking`, `/thinking on\|off` | show or hide the model's reasoning from now on, in this run (shown at start, or hidden when the session's `show_thinking` setting is false); the model's side does not change |
| `/markdown`, `/markdown on\|off` | show replies formatted from their Markdown (bold, lists, code, tables), as at start, or as the model wrote them; a formatted reply appears a block at a time. Output that is not a terminal always gets the text as written |
| `/stats`, `/stats on\|off` | show or hide the model, context and tokens after each turn (hidden at start) |
| `/tools brief\|tail\|full` | how much of each command's output is shown: none, the last six lines (at start), or all of it with a long output cut in the middle (a diff in full) |

A word after `/` that is no command is not sent: barec says so. A line that starts with `!` is not sent either: barec
runs no commands for you. Run them in your own shell (another terminal, or after leaving with Ctrl-D, which keeps the
session), and paste what the model should see, only that. To send a line that starts with `/` or `!` as a message,
start it with a space. A path such as `/usr/local/bin/foo ...` is sent as a message.

Only one barec can have a session open: a second one is told it is open elsewhere ([sessions.md](sessions.md)).

## What the model is given

The system prompt is [`prompt.md`](../prompt.md), built into the binary; an interactive session adds two sentences
saying that a person is there. A session does not keep a copy: it is rebuilt each time it is opened. barec asks the
model for no progress updates and reminds it of nothing: it says what it wants to, when it wants to.

The first message of a session carries the environment (cwd, OS, shell, date, git root), your
`~/.config/barec/SOUL.md` and global `AGENTS.md` (by default `~/.config/barec/AGENTS.md`) if you keep them, every
`AGENTS.md` from the repository root down to the current directory (`CLAUDE.md` where a directory has no
`AGENTS.md`), the model's memory index `MEMORY.md` (by default `~/.config/barec/memory/MEMORY.md`) if there is one, and one line per skill. Each file is cut
at 40,000 characters.
After each step the harness appends one status line to the transcript: turn,
context size, tokens and elapsed time (`status_line` in a session's config.json turns it off).
When the context grows past 60% of a known window (`fold_hint_percent` in config.json; `0` turns it off), one more line suggests that the model fold finished turns into a
summary. It comes once, and again only if the context was brought below 60% in between; whether to fold is the model's
decision. It is also off when `status_line` is.

The model has one tool, `bash`. A command runs as `bash -lc` in the session's working directory, in its own process
group, with standard input from `/dev/null`. It is killed after `timeout_s` seconds if the model gives one (1 to
86400), else after `bash_timeout_s` (default 120). Its output (stdout and stderr together) is written to
`log/outputs/` in the session; the model gets it with `[exit N, 1.2s]` (or `[killed after Ns timeout]`) at the end,
cut in the middle to `tool_output_max_chars` (default 40,000) with the path of the whole file. A command that writes
more than 64 MiB is killed, so that it cannot fill the disk.

## Skills

A skill is a directory with a `SKILL.md` that opens with its name and description (the
[Agent Skills](https://agentskills.io) format):

```markdown
---
name: release
description: Cut a release: bump the version, tag, build, publish.
---
1. ...
```

barec looks in `~/.config/barec/skills/` (or `BAREC_SKILLS_DIR` when set to an absolute path),
and in a folder you trust also in `.agents/skills/` and
`.barec/skills/` of the repository root and of the current directory; a skill of the project replaces one of
yours with the same name. The model is told each skill's name, description and path, and reads the file itself when
a task matches; nothing more of a skill is in the context until then. `disable-model-invocation: true` leaves a
skill out of that list. `barec skills` lists what a session is told about. To point the model at a
skill yourself, name it or `@`-mention its `SKILL.md`.

Two skills are built into the binary and offered in every session. [context](../skills/context/SKILL.md) has
the model keep a running summary at the head of `transcript.json` and fold finished turns into it with
`barec fold TRANSCRIPT N SUMMARY_FILE` (`-` for stdin), which cuts only after turn N's status line. barec writes it to
`~/.local/state/barec/builtin-skills/context/SKILL.md` for the model to read. A skill of yours or of the project named
`context` replaces it; one with `disable-model-invocation: true` turns it off.
[memory](../skills/memory/SKILL.md) has the model keep facts that later sessions need in the memory folder
(see [Persona and memory](#persona-and-memory)); a skill named `memory` replaces it in the same way.

## Persona and memory

`~/.config/barec/SOUL.md` is the voice the model speaks in, in every session and every folder: tone, stance,
how blunt or brief to be. `AGENTS.md` files are how to work; `SOUL.md` is who is working. Keep it short and
behavioural, and keep it under version control like any other configuration:

```markdown
Direct and brief. Say what you think and why; no flattery, no "Great question".
Disagree when the plan is wrong. Admit uncertainty in one sentence, not a paragraph.
```

The model can rewrite it for you: ask it to. A mode for one session is a file you `@`-mention
(`@~/.config/barec/personas/teacher.md`), not a setting.

`~/.config/barec/memory/` is the model's long-term memory: Markdown files, one fact per file, and an index,
`MEMORY.md`, that goes into the first message of every session. `BAREC_MEMORY_DIR`, set to a nonempty absolute path,
moves the folder alone to exactly that path (a relative or empty value counts as unset); `SOUL.md`, `AGENTS.md`,
`skills/` and the sessions stay where they are. The model writes them with the shell when the `memory` skill says to:
corrections, preferences, decisions and facts a later session would otherwise have to find out again. The other files
are read only when the model opens them. They are plain files: read, edit, delete or commit them as you like. To tidy
them up now and then, run a session for it:
`barec -p "merge, shorten and prune the notes in ~/.config/barec/memory"`.

Both come from your config folder, never from a project, so trust does not gate them. `BAREC_AGENTS_FILE`, set to a
nonempty absolute path, moves the global instructions to exactly that file without moving memory or changing project
trust; a relative or empty value keeps `config_dir()/AGENTS.md`.

A request you make often is a file, not a command: `@`-mention it. [prompts/](prompts/) has two to copy, one that has
the model write an `AGENTS.md` for a repository and one that reviews the uncommitted changes:
`@docs/prompts/review.md, only the parser`.

## Headless runs

`barec -p TASK` works on one task and prints the model's final reply on stdout; what it does on the way goes to
stderr. The exit status says how the run ended; with `--json` the `result` event's `status` says why:

| Status | Meaning | `result` status |
|---|---|---|
| 0 | the task is done: the model replied without a tool call | `done` |
| 1 | an error: the server, the config or a file failed, or the run could not read what it needs | `error` |
| 2 | stopped at a limit before the model finished: `max_turns` (default 1000 model calls in one headless run) or a context that no longer fits the window | `stopped_max_turns`, `context_full` |
| 64 | usage error: bad flag, no task, no such session | |
| 75 | the session is busy in another barec | |
| 130 | interrupted (Ctrl-C) | `interrupted` |

The last stderr line gives the reason in words. A script can treat 2 as "run again": `barec -c -p "keep going"`.

- `-p -` reads the task from standard input. Standard input is read only when asked for like this.
- `-c -p TASK` sends TASK as the next message of the most recent session in this directory, and
  `--resume ID -p TASK` of a given one. `--model` applies to that run; the session keeps its server.
- Nobody is asked whether to trust the folder, so a folder you have not trusted runs without its `AGENTS.md` and
  project skills, and stderr says so when it has them.
- A task is sent as typed, one that starts with `/` too: barec's own commands (`/fork`, `/edit`, ...) are
  interactive only.
- stdout is the answer and nothing else: `x=$(barec -p ...)` gets the reply or, when the run failed, nothing (the
  reason is on stderr). A reply that cannot be written to stdout makes the run fail with status 1.

With `--json`, stdout carries one JSON object per line instead, written as things happen; nothing is drawn on
stderr, which keeps only barec's own messages. The events are not stored anywhere; redirect them to keep them: `barec -p TASK --json > run.jsonl`.

| `kind` | Fields | When |
|---|---|---|
| `session` | `schema`, `id`, `path`, `version`, `resumed` | first |
| `usage` | `model`, `request_model`, `status`, token counts, `latency_s`, `incomplete` | after each request to the model |
| `assistant` | `text` | the model's reply, when it has text |
| `tool_start` | `name`, `args`, `output` (the file its output is written to, or null) | before a tool runs |
| `tool_result` | `name`, `args`, `result` (what the model got) | after it |
| `transcript_edit` | `when`, `items_before`, `items_after`, `tail`, `bytes_before`, `bytes_after` | the model (or you) edited the transcript |
| `retry` | `reason`, `status`, `wait_s`, `attempt`, `max_retries`, `detail` | a failed model call is tried again |
| `result` | `status`, `summary`, `session`, `model`, `usage` | last, once for every run that started |

A run that cannot start (the session is busy, or cannot be read) prints no events: the reason is on stderr and the
exit status says which. `schema` is 3. It goes up when an event changes its meaning or loses a field; new events and
new fields do not change it, so ignore what you do not know. If a line cannot be written, the run ends with status 1.

## Trust and permissions

barec has no sandbox and does not ask before a command runs. Every command the model runs, does whatever your account can do: read and write any of your files, use the network, push with your git
credentials. That is by design: you draw the boundary around barec, not inside it. For a repository or a task
you do not trust, run barec as a separate user, in a container or in a VM ([isolation.md](isolation.md) compares
them).

The first interactive start in a folder asks whether you trust it (`y` or `n`; anything else, or Ctrl-C, leaves
without starting); the answer is kept per repository (or per folder outside one) under `projects` in
`~/.config/barec/config.json`. Trust decides one thing: whether the folder's `AGENTS.md` (or `CLAUDE.md`), its project
skills are used. A folder you have not trusted cannot add instructions to the model that way.
It does not limit what commands can do. The decision is recorded in each session when it starts.

What still keeps a mistake small:

- **Environment.** Commands get your environment without the `api_key_env` variable. Leave other variables out by
  starting barec without them: `env -u AWS_SECRET_ACCESS_KEY barec`.

See the [security model](security.md).

## Files

| Path | Contents |
|---|---|
| `~/.config/barec/config.json` | your settings: every key is in [config.md](config.md) |
| `~/.config/barec/SOUL.md` | the model's persona in every session |
| `~/.config/barec/AGENTS.md` | your own instructions for every session |
| `~/.config/barec/memory/` | the model's memory; `MEMORY.md`, its index, is in every first message |
| `~/.config/barec/skills/` | your skills |
| `~/.local/state/barec/sessions/` | one directory per session: config, transcript, state, outputs ([sessions.md](sessions.md)) |
| `~/.local/state/barec/builtin-skills/` | the built-in skills, written from the binary for the model to read |

`XDG_CONFIG_HOME` and `XDG_STATE_HOME` move the two folders; `BAREC_HOME` puts all of it in one folder;
`BAREC_MEMORY_DIR` (an absolute path) moves the memory folder alone; `BAREC_AGENTS_FILE` moves the global instructions
file alone; `BAREC_SKILLS_DIR` moves the global skills folder alone. See
[config.md](config.md). `barec sessions rm` deletes a session for good.

## Left out

barec talks to one kind of model service, an OpenAI-compatible Chat Completions server, and has no sign-in, no
browser or desktop interface, no way for you to attach an image, no export and no prices: it counts tokens, not money. An image part the model puts in its own transcript is sent as it is, counted in the note about the
edit, and removed if the server refuses it. Compaction, file checkpoints, an MCP client, hooks, custom slash commands, a `!` shell, request traces
and progress updates are left out on purpose: see [philosophy.md](philosophy.md).
