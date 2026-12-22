# barec

**B**ash **A**gent, **R**educed to **E**ssentials, in **C**.

**An agent for any OpenAI-compatible model: one small C program that gives the model a shell and gets out of the way.**

barec runs one loop against an OpenAI-compatible Chat Completions server. The model
gets one `bash` tool, a transcript it can edit, and a status line. Everything else is left to the model, or to you and
your shell. barec is meant to be small, readable and composable: a Unix tool, not a platform.

> Alpha. **barec has no sandbox:** the model's commands run with your permissions and nothing asks first. Put a
> boundary around it when a mistake would cost you ([a separate user, a container or a VM](docs/isolation.md)), and
> read the [security model](docs/security.md).

## Inspiration and credits

barec is inspired by two projects:

- [Freehand](https://github.com/microsoft/FreeHand) and its paper,
  [The Bitter Lesson Comes to Agent Harnesses](https://arxiv.org/abs/2612.02442), for the agent loop. Give the model a
  shell, its own memory and a meter, and let it decide everything else.
- [hax](https://github.com/OleksandrChekhovskyi/hax), for the way the program grows. Extend it with files,
  subprocesses and scripts, never with a framework inside the binary.

barec started from a C rewrite of Freehand and has gone its own way since then. It keeps Freehand's system prompt and
tool description word for word, because that is the design the paper measured. Freehand's MIT notice is in
[LICENSE](LICENSE).

## The idea

| Decision | Typical harness | barec |
|---|---|---|
| How to approach the task | rules and workflows in a long system prompt | [about 200 words](prompt.md), no rules |
| What tools to use | dozens of purpose-built tools | one `bash` tool |
| How long a command runs | fixed timeouts | the model sets each timeout and can detach jobs |
| What stays in context | automatic compaction | the model edits its own transcript |

What is left out, and the Unix pattern that covers each need, is in [docs/philosophy.md](docs/philosophy.md). There
are no plugins, MCP, hooks, plan mode, permission prompts or TUI. Dependencies are libc, libcurl, readline and the
vendored cJSON and md4c.

## Install

On any Linux, x86_64 or arm64, download the static binary of the latest release. It needs only `bash` and the CA
certificates most systems have (`ca-certificates`):

```sh
wget -qO- https://github.com/alexradunet/barec/releases/latest/download/barec-linux-$(uname -m).tar.gz | tar -xz
install -Dm755 barec-linux-$(uname -m)/barec ~/.local/bin/barec
```

If the shell then says `barec: not found`, `~/.local/bin` is not on your `PATH` (on Alpine it is not). Add it, and log in
again:

```sh
echo 'export PATH="$HOME/.local/bin:$PATH"' >> ~/.profile
```

Alpine also needs `bash` for the model's commands: `apk add bash`, as root.

GNU readline is linked into that binary, so it is distributed under the GPL, version 3; barec's own code stays MIT.

### From source

It takes a few seconds. You need a C compiler, GNU make (`gmake` on the BSDs), the
libcurl and readline headers, and `bash`, which runs the model's commands:

```sh
sudo apt-get install build-essential libcurl4-openssl-dev libreadline-dev git   # Debian, Ubuntu
sudo dnf install gcc make libcurl-devel readline-devel git                       # Fedora
sudo pacman -S --needed base-devel curl readline git                             # Arch
sudo zypper install gcc make libcurl-devel readline-devel git                    # openSUSE
apk add build-base curl-dev readline-dev bash git                                # Alpine, as root
xcode-select --install && brew install readline                                  # macOS
```

On any other Linux, install the same things under the names your distribution gives them. Then:

```sh
git clone https://github.com/alexradunet/barec && cd barec
make && make install PREFIX=~/.local       # ~/.local/bin/barec; as root, PREFIX=/usr/local is the default
```

Or let `install.sh` do both. It installs into `~/.local/bin` (set `PREFIX` to choose another place), says which package
is missing, and upgrades when it is run again:

```sh
curl -LsSf https://raw.githubusercontent.com/alexradunet/barec/main/install.sh | sh
wget -qO- https://raw.githubusercontent.com/alexradunet/barec/main/install.sh | sh     # Alpine has no curl at first
```

A binary built this way is linked against the system's libcurl, readline and C library, so build it on the distribution that will
run it: one built on Debian does not run on Alpine, which has musl instead of glibc. On Alpine, `apk add libcurl
readline bash` is all it needs to run, so the build packages can go afterwards.

Every change is tested on Ubuntu and macOS. barec is written to build on the BSDs too, but nothing tests it there.

## Use

Point `barec` at an OpenAI-compatible Chat Completions server with tool calling and streaming, and a context window of
at least 128k tokens. There is no default server: name yours in `~/.config/barec/config.json`, or with `--api-base`,
`--api-key-env` and `--model`.

```json
{
  "api_base": "https://api.example.com/v1",
  "api_key_env": "EXAMPLE_API_KEY",
  "model": "MODEL",
  "context_window": 131072
}
```

`api_base` includes the `/v1`. `api_key_env` is the name of the environment variable that holds the key, not the key;
leave it out when the server wants none. Set `context_window` to the model's own: the API does not report it, and
without it the model is not told how full its context is.

```sh
barec                              # interactive session in this directory
barec -c                           # continue the last session here
barec -p "fix the failing test"    # headless: activity on stderr, the final answer on stdout
barec --json -p "..." > run.jsonl  # headless, its events as JSON lines (kept only where you redirect them)
barec -c --model NAME --effort high   # go on in the last session with another model and effort
barec models                       # the models the server lists
```

To see that the server works, run one small task in an empty folder:
`cd "$(mktemp -d)" && barec -p "run pwd with bash, then say what it printed" --json`.

The exit status says how a headless run ended (0 done, 1 error, 2 stopped at a limit such as a full context), so orchestration is a shell script:

```sh
barec -p "fix the failing tests"
until make test; do
    barec -c -p "the tests still fail; keep going" || [ $? -eq 2 ] || exit 1
done
```

Your files live in `${XDG_CONFIG_HOME:-~/.config}/barec`: `config.json` (your default model, effort and server),
`SOUL.md` (the model's persona), `AGENTS.md`, `skills/` and `memory/` (what the model keeps between sessions;
`$BAREC_MEMORY_DIR`, an absolute path, moves that folder alone elsewhere; `$BAREC_AGENTS_FILE` likewise moves the
global `AGENTS.md`).
Sessions live in `${XDG_STATE_HOME:-~/.local/state}/barec`; a session is open in one barec
at a time, and keeps what the next request needs rather than a history of the run
([docs/sessions.md](docs/sessions.md)). Every command, flag and setting is in [docs/usage.md](docs/usage.md) and
[docs/config.md](docs/config.md). Terminal colors and automatic dark/light adaptation are global display settings,
available in `config.json`
([display settings](docs/config.md#global-display-settings)).

## Models

The Freehand paper measured the loop with hosted frontier models. With them it beat the first-party harnesses. With
weaker models, the first-party harnesses did better. barec leaves every decision to the model, so it pays off only when
the model decides well. Use a model with a long context and reliable tool calling. barec itself has not been
benchmarked.

Small models are the weak case. In [another study](https://arxiv.org/abs/2609.20804), of another harness, a 30B
model solved 15 points fewer SWE-Bench Verified tasks with bash alone than with a full set of tools, while a 550B model
solved 3.6 points more. A small model may also never shorten its transcript, and barec stops when the context is full
(exit status 2) instead of summarizing.

## Security

- Commands run as you, with your files, network, credentials and environment.
- Repository content is untrusted. `AGENTS.md` and project skills load only in folders you have trusted.
- No telemetry. barec talks only to the model server you configure.

See [docs/security.md](docs/security.md). To report a vulnerability, see [SECURITY.md](SECURITY.md).

## Development

```sh
make          # build/barec, no warnings allowed
make test     # the C tests drive the binary against a fake model server
make san      # the same tests against an ASan/UBSan build
```

The rules for a change are in [AGENTS.md](AGENTS.md) and [CONTRIBUTING.md](CONTRIBUTING.md).

## Citation

The agent loop is the work of the Freehand authors:

```bibtex
@article{zeng2026freehand,
  title  = {Freehand: The Bitter Lesson Comes to Agent Harnesses},
  author = {Zeng, Zezi and Zhao, Yuke and Tian, Muzhao and Yang, Yifan and Dai, Qi and Liu, Bei and Qiu, Kai
            and Luo, Zhaoxin and Li, Ji and Fu, Rao and Castro, Carlos and Fu, Shengyu and Zhuang, Bohan
            and Zhu, Jihua and Luo, Chong},
  journal = {arXiv preprint arXiv:2612.02442},
  year   = {2026}
}
```

## License

MIT. See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). Microsoft, Codex, Claude Code and
the other names here are trademarks of their owners. They are used only to give credit and for comparison.
