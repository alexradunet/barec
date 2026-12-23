# Changelog

All notable changes to barec are recorded here. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow
[Semantic Versioning](https://semver.org/spec/v2.0.0.html).

barec began as the C port of Freehand; the history of that program is in git.

## [Unreleased]

## [0.3.0] - 2026-12-23

### Removed
- `$BAREC_MEMORY_DIR`, `$BAREC_AGENTS_FILE` and `$BAREC_SKILLS_DIR`, which are now ignored: set `vault` instead.

### Added
- `vault` in `config.json`: one folder for `SOUL.md`, `AGENTS.md`, `memory/` and `skills/`. barec stops when it is set
  and not there. Commands find its path in `$BAREC_VAULT`.

## [0.2.0] - 2026-12-22

The first tagged release.

### Removed
- The ACP agent, the MCP client, lifecycle hooks, file checkpoints with `/undo` and `/diff`, and user slash commands.
- Compatibility with the Python Freehand: no reading of `~/.freehand`, no Python-style error texts.
- Hosted-provider paths: only OpenAI-compatible Chat Completions servers are supported.
- The default server address, `http://localhost:8080/v1`, and everything made for one kind of server.
- The Nix flake and the NixOS module.

### Added
- Reasoning effort: `--effort` and the `reasoning_effort` setting, sent as `reasoning_effort` when set.
- Exit statuses for `-p` that say how the run ended.
- `@path` mentions, completed with Tab and sent as typed.
- `/edit` opens the transcript in `$VISUAL` or `$EDITOR`.
- Config and state live in the XDG folders (`$XDG_CONFIG_HOME/barec`, `$XDG_STATE_HOME/barec`).
- Built-in skills: `context`, for folding finished turns with `barec fold`, and `memory`, for what later sessions need.
- Past half of a known context window the model is told once that it can fold; `fold_hint_percent` moves that.
- `$BAREC_MEMORY_DIR`, `$BAREC_AGENTS_FILE` and `$BAREC_SKILLS_DIR` move those out of the config folder.
- Terminal colors and the light or dark theme are settings (`display`).
- Static Linux binaries for x86_64 and arm64, and instructions for installing on Alpine and other distributions.

### Changed
- The program is called `barec`.
- `api_base` has to be set: without it no session starts. `context_window` is known only when it is set.
- `--json` prints the run's events (schema 3); they are not stored.
- A session folder holds `lock`, `config.json`, `state.json`, `transcript.json` and `log/`; there is no journal.
- Settings, slash commands and subcommands are generated from one table each.

### Fixed
- HTTPS works when the system keeps its certificates elsewhere than where libcurl was built to look.
- An answer larger than 32 MiB is stopped, and a malformed streamed tool call no longer crashes barec.
- Escape sequences from the model or a server stay out of listings and of answers shown on a terminal.
- New messages are kept when the server rejects an edited transcript.
- Whitespace around the API key is left out, and a key with a line break in it is refused.
