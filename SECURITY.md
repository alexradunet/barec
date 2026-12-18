## Security

**Please do not report security vulnerabilities through public GitHub issues.** Report them privately through this
repository's GitHub security advisories (Security → Report a vulnerability).

## What counts as a vulnerability in barec

barec has no sandbox: the model's commands run with the permissions of the person who started it, and nothing
asks before one runs (see the [security model](docs/security.md)). The following are by design and out of
scope:

- anything a command the model runs does, including reading, changing or sending any file the account can reach;
- the model being steered by hostile content (prompt injection) into running such a command.

In scope, for example:

- barec itself running code from a folder before the model runs a command there, such as a command named in a
  repository's `.git/config`, or a setting taken from a repository;
- `AGENTS.md`, `CLAUDE.md` or project skills from a folder the person has not trusted reaching the model;
- credentials or tokens written to a log, transcript, trace or export by barec itself;
- a memory-safety bug in barec itself that input from a model server can trigger.
