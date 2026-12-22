# Putting a boundary around barec

barec has no sandbox and no approval prompt (see the [security model](security.md)). Any boundary goes around barec,
and the operating system draws it. barec needs nothing from you to run in any of the setups below: they are the
same binary, started a different way.

Pick the layer that matches what a mistake would cost:

| Layer | What the model's commands cannot touch | What they still can | When |
|---|---|---|---|
| 0. Your account | Only the variables you leave out | Everything you can: your files, keys, network | Your own code, work you watch |
| 1. A separate user | Your home: SSH keys, credentials, other repositories | The network, your machine's `localhost` services, world-readable files | **The simplest real boundary** |
| 2. A container | Everything outside the folder you mount | The network, and the mounted folder | Code you do not trust, unattended runs |
| 3. A virtual machine | Your machine | What the VM can reach | Input you expect to be hostile |

The habits of layer 0 still help in every other layer.

## 0. Your own account

This is the default: commands do whatever you can do. A few habits narrow it without any setup:

- **Start on a clean tree.** Commit or stash first, so `git status` and `git diff` show everything the model did
  and `git restore` or `git stash` takes it back. This covers the project, not files outside it.
- **Leave secrets out of the environment.** Commands inherit barec's environment, all but the variable
  `api_key_env` names. Start barec without the others:

  ```bash
  env -u GITHUB_TOKEN -u AWS_SECRET_ACCESS_KEY barec
  env -u SSH_AUTH_SOCK barec        # no SSH agent: the model cannot push or log in with your keys
  ```

- **Trust a folder only when you trust its instructions.** The trust question at the first start decides whether
  the folder's `AGENTS.md` and skills reach the model ([Trust and permissions](usage.md#trust-and-permissions)).
  It is not a boundary: it does not limit what commands can do.

## 1. A separate user (recommended)

A second account on the same machine is the simplest boundary that holds: no image, no runtime, no new program. The
kernel keeps the model out of your home directory, so your SSH keys, cloud credentials, browser profiles and other
repositories are out of reach, and it reaches the model server as you do.

Create the account once (Linux; on the BSDs use `adduser`, on macOS add a Standard user in System Settings), and let
your own account read its home so you can collect the work:

```bash
sudo useradd -m barec              # never add it to wheel, sudo or admin
sudo chmod 750 /home/barec
sudo usermod -aG barec "$USER"     # takes effect at your next login
```

Work as that user. `sudo -iu barec` starts a login shell with a fresh environment, so your variables, SSH agent and
display do not follow you in. It has its own `~/.config/barec`
(give it a `config.json` that names your model server) and its own sessions:

```bash
sudo -iu barec
git clone https://example.com/you/project.git && cd project      # or from a bundle, below
barec
```

Move the work through git, as you would a pull request from someone else. Nothing is shared but a clone you read
before you take it, and `.git/hooks` and `.git/config` do not travel with a fetch:

```bash
git fetch /home/barec/project HEAD     # in your own clone, as you
git diff HEAD...FETCH_HEAD             # read it, then merge or cherry-pick
```

A repository that has no remote the account can clone goes over as a bundle: `git bundle create /tmp/project.bundle
--all` as you, then `git clone /tmp/project.bundle project` as `barec`. If git refuses the fetch with "dubious
ownership", add `-c safe.directory=/home/barec/project` to it.

What it does not stop: commands still reach the network, so anything in the account's clone can be sent out; they
reach every service listening on your machine's `localhost`; they read files every user can read; and the account is
only as separate as the kernel and the machine's setuid programs keep it. It guards against a model's mistakes, not
against an attacker. For that, use the next layers.

## 2. A container

A container sees only the folder you mount and a home of its own. [container.md](container.md) has a Dockerfile,
the ways to reach the model server, and what not to mount.

## 3. A virtual machine

A VM puts a whole operating system between the model and yours: the right boundary for a repository or input you
expect to be hostile. Install barec in it as on any machine, give it a copy of the project rather than a shared
folder, and limit what its network can reach.
