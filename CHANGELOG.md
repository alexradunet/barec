# Changelog

All notable changes to barec are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

barec began as the C port of Freehand; the history of that program is in git.

## [Unreleased]

### Removed
- The ACP agent, the MCP client, lifecycle hooks, file checkpoints with `/undo` and `/diff`, and user slash commands.
- Compatibility with the Python Freehand: no reading of `~/.freehand`, no Python-style error texts.
- Hosted-provider paths: only OpenAI-compatible Chat Completions servers are supported.

### Added
- Reasoning effort: `--effort` and `/effort`, sent as `reasoning_effort` when set.
- Exit statuses for `-p` that say how the run ended.
- `@path` mentions, completed with Tab and picked with `fzf` on Ctrl-X Ctrl-F.
- A terminal bell or OSC 9 notice when a long interactive turn ends (`notify`).
- `/context` shows the transcript read-only in `$PAGER`; `/edit` opens it in `$EDITOR`.
- The context window is read from llama.cpp's `/props` when it is not set.
- Config and state live in the XDG folders (`$XDG_CONFIG_HOME/barec`, `$XDG_STATE_HOME/barec`).

### Changed
- The program is called `barec`.
- `--json` streams the session journal's records (schema 2).
- A session folder holds `config.json`, `transcript.json`, `journal.jsonl` and `outputs/`.
- Settings, slash commands and subcommands are generated from one table each.
