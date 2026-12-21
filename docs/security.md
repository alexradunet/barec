# Security model

barec is a local tool that acts with your permissions. It has no sandbox and no approval prompt: you draw the
boundary around barec, and inside it every decision is the model's.

- **Commands run as you.** Every command the model runs can read and write any file your account can, use the
  network, and use your credentials (SSH keys, git, cloud CLIs). Nothing asks first, in the terminal, in a headless
  run.
- **Draw the boundary with the operating system.** [isolation.md](isolation.md) compares the layers: your own
  account, a separate user (the simplest one that keeps the model out of your home directory), a container and a
  VM. For code you do not trust, use a container ([container.md](container.md)) or a VM.
- **Repository content is untrusted input.** The first time you start barec interactively in a folder it asks
  whether you trust it. `AGENTS.md` (or `CLAUDE.md`) and project skills are used **only** in
  a folder you have trusted; headless sessions never ask and treat an unanswered folder as not trusted. The
  model still reads whatever files and command output it asks for, and a hostile file or web page can try to steer
  it (prompt injection); without a sandbox, a steered model can do anything a command can.
- **Memory outlasts the session.** What the model writes to `MEMORY.md` in its memory folder (by default
  `~/.config/barec/memory`, moved by `BAREC_MEMORY_DIR`) is in the first message of every later session, in every
  folder. A model steered by a hostile file can write instructions there that come back later. The `memory` skill
  tells it to keep only what you said or what it found out, and never secrets; read the folder now and then, and
  delete what you did not expect.
- **A repository cannot configure barec.** Settings come only from your own
  `~/.config/barec/config.json`, never from a file in the project.
- **Opening a folder runs nothing from it.** The git command barec runs itself (finding the repository root)
  turns off `core.fsmonitor`, so the project's own `.git/config` is not used for it. barec never writes to the
  project's repository, index or branches.
- **Your environment is passed on, except the key.** Commands inherit your environment variables, all but the one
  `api_key_env` names. Any other secret in your environment is readable by the model's commands: start barec with
  `env -u NAME barec` (or a clean `env -i`) to leave it out.
- **The key goes to one address.** A key is read from the variable `api_key_env` names and sent only to `api_base`
  (requests, `/models` and `/props`). Without `api_key_env` no key is sent anywhere. barec stores no credentials:
  there is no sign-in and no `auth.json`.
- **Local files.** barec's state folder (`~/.local/state/barec`) is private to you (mode 0700). Sessions in `sessions/`
  there are plain text and contain everything the model is sent, including any secret a command printed; commands run
  as you, so they can read them too. `--json` output you redirect is yours to keep safe. `barec sessions rm` deletes a
  session.
- **No telemetry, no other requests.** barec sends nothing but the requests to the model server you configure.
  There is no update check, no model catalog download and no browser interface.

To report a vulnerability, see [SECURITY.md](../SECURITY.md).
