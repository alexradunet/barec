# Running barec in a container

barec has no sandbox: the model's commands run with your permissions (see the
[security model](security.md)). When you work on a repository you do not trust, or want a task to
run unattended, put the boundary around barec itself. A container that sees only your project and a home of its
own does that ([isolation.md](isolation.md) compares it with a separate user and a VM).

What this gives you: commands can change the project folder you mount and nothing else on your machine. They cannot
read your home directory, SSH keys, cloud credentials or other repositories. What it does not: the container still
reaches the network (it has to, to reach the model server), so anything in the mounted folder can be sent out, and
whatever the model writes into the folder is there when you open it on your machine (review it, including
`.git/hooks` and `.git/config`, before running it outside).

## The image

Save this as `Dockerfile` in an empty folder:

```dockerfile
FROM debian:bookworm-slim

# A C compiler, make and the libcurl and readline headers build barec; git is for the model.
RUN apt-get update \
 && apt-get install -y --no-install-recommends build-essential libcurl4-openssl-dev libreadline-dev \
      git curl ca-certificates \
 && rm -rf /var/lib/apt/lists/*

# Built from the source on GitHub; --build-arg BAREC_REF=<branch or tag> picks another version
ARG BAREC_REPO=https://github.com/alexradunet/barec
ARG BAREC_REF=main
RUN git clone --depth 1 --branch "$BAREC_REF" "$BAREC_REPO" /tmp/barec \
 && make -C /tmp/barec \
 && make -C /tmp/barec install PREFIX=/usr/local \
 && rm -rf /tmp/barec

# barec's own home (settings and sessions) lives in a volume, not in your home directory.
ENV BAREC_HOME=/barec-home
RUN mkdir -p /barec-home /work && chmod 777 /barec-home /work
WORKDIR /work
ENTRYPOINT ["barec"]
```

The compiler stays in the image, which is useful to the model; add what your projects need to build and test
(`nodejs`, `python3`, ...) to the `apt-get install` line, so the model does not have to install it on every run.

```bash
docker build -t barec .
```

The build steps are the ones `make` and `make install` run anywhere; this Dockerfile itself has not been built as
part of barec's tests.

## Reaching the model server

The container reaches a server on the network as your machine does. Name it in `/barec-home/config.json`, or with
`--api-base` and `--model` on every run. Inside a container `localhost` is the container: for a server that listens on
your machine's own `localhost`, add `--network host` (Linux), which also lets commands in the container reach every other
service listening there, a hole in the boundary above.

When the server wants a key, pass the variable and name it: `-e MY_KEY ... barec --api-key-env MY_KEY`.

## Using it

Everything after the image name goes to `barec`:

```bash
in_box() { docker run --rm -e EXAMPLE_API_KEY -v "$PWD":/work -v barec-home:/barec-home "$@"; }
server="--api-base https://api.example.com/v1 --api-key-env EXAMPLE_API_KEY --model MODEL"
in_box -it barec $server                            # a session
in_box -it barec -c                                 # continue it, with the server it started with
in_box barec $server -p "fix the failing test"
```

The sessions, the folder's trust answer stay in the `barec-home` volume between runs. A
headless run (`-p`) needs no terminal; the interactive session needs `-it`.

- **File ownership (Linux).** The container runs as root, so files it creates in the project belong to root. Add
  `--user "$(id -u):$(id -g)" -e HOME=/tmp` to run as you, and use it on every run with that volume: a volume first
  used as root keeps its sessions root's, and a later run as you cannot write there (`docker volume rm
  barec-home` starts it again).
- **The project looks empty inside (macOS).** Colima and some other runtimes share only your home directory with
  their VM by default, so a project elsewhere (under `/tmp`, another disk) is mounted as an empty folder. Keep the
  project under your home directory, or add the path to the runtime's mounts.
- **Committing and pushing.** The container has no SSH keys or git credentials, so the model can commit but not
  push. Push from your machine after reading what it did.
- **Do not mount** your home directory, `~/.ssh`, `/var/run/docker.sock` or an SSH agent socket into the container:
  each of them hands back what the container takes away. Keep the `barec-home` volume for the container only:
  the container can write to its settings.
