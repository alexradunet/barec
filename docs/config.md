# Configuration

barec follows the XDG layout. What you write lives in the config folder, `${XDG_CONFIG_HOME:-~/.config}/barec/`; what
barec writes lives in the state folder, `${XDG_STATE_HOME:-~/.local/state}/barec/`. The folders barec creates are
readable by your account only (mode 0700). Nothing is read from `~/.freehand`.

| Path | Contents |
|---|---|
| config `config.json` | your settings: the defaults of new sessions, trusted folders |
| config `SOUL.md` | the model's persona: voice and stance, given to it at the start of every session |
| config `AGENTS.md` | your own instructions, given to the model at the start of every session (moved by `BAREC_AGENTS_FILE`) |
| config `memory/` | the model's memory; index `MEMORY.md` in every first message (moved by `BAREC_MEMORY_DIR`) |
| config `skills/` | your skills; moved by `BAREC_SKILLS_DIR` ([Skills](usage.md#skills)) |
| state `sessions/` | one directory per session |
| state `builtin-skills/` | the skills built into the binary, rewritten when they differ from its copy |

`BAREC_SKILLS_DIR`, when set to a nonempty absolute path, moves the global skills folder alone to exactly that path; a
relative or empty value counts as unset. It wins over `BAREC_HOME` for global skills only: `config.json`, `SOUL.md`,
`AGENTS.md`, memory and sessions stay where they are. Project skills are unchanged and still require a trusted folder.

If `BAREC_HOME` is set, all of the above lives directly in that one folder instead (`$BAREC_HOME/config.json`,
`$BAREC_HOME/sessions/`, ...) and the XDG variables are ignored. The tests, containers and benchmark runs use it.

`BAREC_MEMORY_DIR`, when set to a nonempty absolute path, moves the memory folder alone to exactly that path; a
relative or empty value counts as unset. It wins over `BAREC_HOME` for the memory folder only: `config.json`,
`SOUL.md`, `AGENTS.md`, `skills/` and the sessions stay where they are.

`BAREC_AGENTS_FILE`, when set to a nonempty absolute path, replaces the global `AGENTS.md` with exactly that file. A
relative or empty value counts as unset. It changes no other file: project instructions still load only in trusted
folders, and memory, skills and sessions stay where they are.

## `config.json`

One JSON object. Every key is optional; a key barec does not know is ignored. barec writes one key itself:
`projects`, your answers to the question about trusting a folder. Everything else is yours to write: to change your
default model or effort, edit `model` or `reasoning_effort` here.

A file that is not valid JSON (or not an object) stops barec at startup, with the line and column of a syntax
error. It is never replaced by defaults and never written over.

### Global display settings

The optional `display` object configures terminal colors for every run. It is read afresh at startup, is not copied
into a session's `config.json`, and is never added to the model's context. A `display` key in a session's own file is
ignored; edit the global file instead. For example, in `${XDG_CONFIG_HOME:-~/.config}/barec/config.json`:

```json
{
  "display": {
    "theme": "auto",
    "colors": {
      "reply": "35",
      "user": "1;95",
      "tool": "38;5;185"
    }
  }
}
```

`theme` is `auto`, `dark` or `light` (default `auto`). On an interactive color terminal when `TERM` says `256color`
or `COLORTERM` is set, `auto` asks the terminal its background once with OSC 11, then falls back to `COLORFGBG`, then
to the existing default. A short timeout, a malformed or unsupported answer, or input already being typed leaves the
fallback in place; ordinary input is left queued or replayed to readline. Late and fragmented replies are filtered at
the input boundary rather than becoming prompt text. `dark` and `light` skip the query. `NO_COLOR`, `TERM=dumb`, pipes
and headless runs never query the terminal.

`colors` optionally overrides any of these roles after the built-in dark/light palette is selected:

| Role | What it colors |
|---|---|
| `user` | the prompt and user mark |
| `chrome` | Markdown accents, headings, code spans and diff hunk headers |
| `rail` | Markdown rails and the non-interactive thinking mark |
| `add`, `del` | added and removed diff lines |
| `reply` | the model's reply text and mark |
| `tool` | command labels and command-output rails |

Values are SGR parameter strings, not color names: one to eight decimal parameters from 0 to 255, separated by `;`.
Examples are `34`, `1;35`, `38;5;75` and `38;2;10;20;30`. ANSI colors still follow the terminal's palette; explicit
256-color and RGB values are fixed. Invalid values, unknown display keys and unknown roles stop startup rather than
emitting arbitrary terminal bytes.

On NixOS, the same settings are available declaratively:

```nix
programs.barec = {
  enable = true;
  display = {
    theme = "auto";
    colors = {
      reply = "35";
      tool = "38;5;185";
    };
  };
};
```

The module generates display defaults and wraps the package with `BAREC_DISPLAY_DEFAULTS` pointing to them. The
layering is **built-in palette < NixOS `programs.barec.display` < user `config.json` `display`**. An omitted value
keeps the lower layer; `null` clears an inherited override (`theme: null` restores `auto`, and `colors: null` clears
all inherited color overrides). Other user settings, instructions, skills and memory are unaffected. A nonempty
`BAREC_DISPLAY_DEFAULTS` must be an absolute path; an empty value is unset.

### The defaults of new sessions

These keys are copied into a new session's own `config.json` when it is created (see below), with their defaults for
the ones you leave out; changing them later does not change sessions that exist. `--model`, `--api-base` and `--api-key-env` override the first three for one
session. A value of the wrong type for one of them (a string where a number is expected, say) stops barec at startup with
the file, the key and the type it wants; `null` leaves a setting at its default.

- `model` (default: the first model the server lists, else `local`): the `model` field of every request.
- `api_base` (default `http://localhost:8080/v1`): the OpenAI-compatible server, with `/v1`; requests go to
  `<api_base>/chat/completions`.
- `api_key_env` (default `null`): the name of the environment variable whose value is sent as
  `Authorization: Bearer`; `null` sends no key. Whitespace around the key is left out, and a key with a line break in it
  is refused.
- `context_window` (default: what llama.cpp's `/props` reports, else `null`): the model's window in tokens. It is
  shown in the status lines and in the message of a turn that no longer fits, and `fold_hint_percent` is a
  share of it; apart from that and the default of
  `tool_output_max_chars` (below), nothing else depends on it. barec is meant for a window of at least 128k
  (131,072) tokens: start the server with one (llama.cpp `-c 131072`; Ollama `OLLAMA_CONTEXT_LENGTH=131072` or `num_ctx`, as its
  default is small); a new interactive session says so when the known window is smaller.
- `reasoning_effort` (default `null`, nothing is sent): sent as the top-level `reasoning_effort` field of every
  request. Values: `none`, `low`, `medium`, `high`, or whatever else the server knows (`xhigh`, `max`); barec does not
  check them, and an HTTP 400 that mentions effort ends the turn with the server's message. `--effort LEVEL` sets it
  for a new session (saved in its config.json), or, not saved, for one run of a resumed one: a `-c` or `--resume`
  run, and in an interactive session also the sessions `/resume` and `/fork` switch to. To change it for a session
  you are in, leave and resume it with `--effort`, or edit the session's config.json. `request_extra` overrides it,
  and is where a `chat_template_kwargs` for a template that
  wants `enable_thinking` belongs. What upstream says, checked 2026-12-18: Ollama
  (https://docs.ollama.com/api/openai-compatibility) takes `reasoning_effort` on `/v1/chat/completions`, with the
  model's own levels (`/api/show`) and `none` meaning no thinking (gpt-oss cannot turn it off); `think` is documented
  only for `/v1/responses`. llama.cpp (tools/server/README.md, https://github.com/ggml-org/llama.cpp) takes
  `reasoning_effort` per request: `none` disables thinking, other values go to the chat template. Both take the same field. Not verified: the llama.cpp release that added it; older builds ignore it.
- `max_output_tokens` (default `null`, none sent): sent as `max_tokens`.
- `request_extra` (default none): an object of extra fields for every request body, such as
  `{"temperature": 0.6}`; they win over barec's own.
- `send_reasoning` (`auto`, `true` or `false`; default `auto`): send the model's earlier reasoning
  (`reasoning_content`) back with its tool calls. `auto` does it for model names that expect it (the DeepSeek,
  Kimi K2, GLM, MiniMax M2, Qwen 3 and QwQ families).
- `show_thinking` (default `true`): show the model's reasoning as it streams. `false` hides the reasoning text — the
  interactive session shows its compact `thinking…` working row instead, a headless run shows nothing — and `/thinking`
  switches it for the run you are in. It changes only what you see, never what the model is sent.
- `bash_timeout_s` (default `120`): seconds a command runs when the model does not give `timeout_s`.
- `tool_output_max_chars` (default `40000`): how much of a command's output the model gets, cut in the middle. When
  you do not set it and the context window is known and smaller than 40,000 tokens, a new session gets the window's
  size in characters instead (about a quarter of the window), so that one command cannot fill a small window; the
  value is stored in the session's `config.json` and stays when it is resumed. With a window of 40,000 tokens or more,
  including the recommended 128k, nothing changes. A value you set always wins.
- `fold_hint_percent` (default `60`): when the context grows past this share of `context_window`, the model is told
  once that it can fold finished turns into a summary, and again only if the context was brought below it in between.
  `0` turns it off. Without a known window nothing is said.
- `max_retries` (0–100, default `5`): how many times a failed request is tried again (below).
- `stream_idle_timeout_ms` (default `300000`): how long a response may send nothing before it counts as broken off.

The model is asked of the server (`GET <api_base>/models`, the first `data[].id`) and the window of llama.cpp
(`GET <root>/props`, `default_generation_settings.n_ctx`) once, when a session is created, each with a two-second
limit, and only when the setting is not there.

### Other keys

- `projects` (`{"<path>": "trusted" | "untrusted"}`): your answers to "Do you trust the files in this folder?",
  that is whether its `AGENTS.md`, and project skills are used.

### Retries and recovery

A request that got no answer, a reply that broke off or could not be read, HTTP 429 and HTTP 5xx are tried again up
to `max_retries` times, waiting 0.5 s, then twice as long each time (±10% jitter); a server's `Retry-After` in
seconds is used as the wait instead. No wait is longer than 60 seconds. Every other answer ends the turn at once,
and so do authentication, model-not-found and context-length errors whatever their status. A server on this machine
(`localhost`, `127.*`, `::1`) that refuses the connection is not tried again: the turn ends with a message saying to
start it, since waiting does not start a server.

A response that ends without text or tool calls is asked for again, up to three times in a row. A response the
server cut off at its output limit gets another call. When the server rejects earlier reasoning items, barec
removes them from the transcript and tries again.

### Commands and trust

barec has no sandbox: commands run with your account's permissions. See the [security model](security.md) and
[Trust and permissions](usage.md#trust-and-permissions).

A command gets barec's environment without the variable `api_key_env` names. To keep other variables from the
model's commands, start barec without them (`env -u NAME barec`); that is the shell's job, not a setting.

## A session's own `config.json`

Each session directory has a `config.json` with the settings it runs with, written when it is created from the
defaults above, your config.json and the command line. It is read when the session is opened (started, resumed); edit it between runs to change one session only. Besides the
keys above it takes the following; they are not read from your config.json, so change them in the session's file.

| Key | Default | Meaning |
|---|---|---|
| `workdir` | the folder the session started in | where commands run |
| `max_turns` | `1000` headless, else `null` | model calls per run or per message, not per session; `null`: no cap |
| `status_line` | `true` | append the status line (turn, context, tokens, time) to the transcript each step, and the suggestion to fold (`fold_hint_percent`) |
| `stream` | `true` | `false` asks for one JSON response per request instead of a stream |
| `project_instructions` | the folder's trust at the start | whether the project's `AGENTS.md` and skills count |

## Environment variables

| Variable | Meaning |
|---|---|
| `XDG_CONFIG_HOME`, `XDG_STATE_HOME` | where the config and state folders are, when they are absolute paths |
| `BAREC_HOME` | one folder for config and state together, instead of the two XDG folders |
| `BAREC_MEMORY_DIR` | the memory folder, when an absolute path (relative or empty: unset); default config `memory/` |
| `BAREC_DISPLAY_DEFAULTS` | absolute path to a JSON display object, layered below user `display`; set by the NixOS module |
| `BAREC_AGENTS_FILE` | the global instructions file, when an absolute path (relative or empty: unset); default config `AGENTS.md` |
| `BAREC_SKILLS_DIR` | global skills folder; absolute path only, else config `skills/` |
| the variable named by `api_key_env` | the server's API key |
| `VISUAL`, `EDITOR` | the editor `/edit` opens (`vi` without either) |
| `HTTPS_PROXY`, `HTTP_PROXY`, `ALL_PROXY`, `NO_PROXY` | read by libcurl |
| `NO_COLOR` | no colours in the terminal output |

For `install.sh`: `PREFIX` (default `~/.local`), `BAREC_REPO` and `BAREC_REF` (what to download when it is
not run from a checkout) and `MAKE`.

## There is no project configuration

A repository cannot change barec's settings: a file in it could point requests (and your key) at another
server. What a repository can give the model is instructions (`AGENTS.md`), skills,
and only in a folder you trust.
