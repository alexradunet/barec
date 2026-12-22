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
- Reasoning effort: `--effort` and the `reasoning_effort` setting, sent as `reasoning_effort` when set.
- Exit statuses for `-p` that say how the run ended.
- `@path` mentions, completed with Tab and sent as typed.
- `/edit` opens the transcript in `$VISUAL` or `$EDITOR`.
- The context window is read from llama.cpp's `/props` when it is not set.
- Config and state live in the XDG folders (`$XDG_CONFIG_HOME/barec`, `$XDG_STATE_HOME/barec`).

### Changed
- The program is called `barec`.
- `--json` prints the run's events (schema 3); they are not stored.
- A session folder holds `lock`, `config.json`, `state.json`, `transcript.json` and `log/`; there is no journal.
- Settings, slash commands and subcommands are generated from one table each.
