# CI

[CI](../.github/workflows/ci.yml) runs for every pull request and every push to `main`. It has four jobs.

| Job | What it checks |
| --- | --- |
| Build and test (Linux, macOS on Apple silicon and on Intel) | `make` builds without warnings, `--version` runs, `make test` passes |
| Lint and sanitizers (Linux) | `make check` finds nothing (banned calls, functions over 110 lines, lines over 120 characters), `make san` passes |
| Fuzz the parsers (Linux) | `make fuzz` runs each target in `fuzz/fuzz.c` for two minutes; inputs that crashed are kept as an artifact |
| clang-tidy (Linux) | `make tidy`, advisory: it reports and never blocks a merge |

The tests are C (`tests/test_*.c`, their API in `tests/t.h`). They run the built binary against a fake Chat Completions
server (`tests/fake_chat.c`), or call barec's own functions; none needs a model or network access beyond localhost. What
the model is sent is compared byte for byte with recordings in `tests/golden/`.

[Release](../.github/workflows/release.yml) builds the static binaries ([releasing.md](releasing.md)). It runs the whole
suite against each, then tries it on Debian, Fedora and openSUSE.

## Running the same checks locally

```bash
make && make test
make san
make check
make fuzz                 # needs clang; FUZZ_SECONDS=120 as in CI, 60 when not set
make tidy                 # needs clang-tidy
```

`make test` builds `build/barec` and the test runner `build/run-tests`, which links the same objects, and runs each test
in a forked child of its own, several at a time (`-j N` to choose how many). `make test T=name` runs the tests whose
name contains name. `make san` builds both into `build/san-test` with `-fsanitize=address,undefined` and leak detection
and runs the whole suite there. Any sanitizer report fails the test that triggered it, whatever the exit status.
`BAREC_TEST_KEEP=1` keeps the tests' folders for a look afterwards.

To test a binary built elsewhere, point the runner at it:

```bash
BAREC_BIN=/path/to/barec build/run-tests
```

## When a test fails

- A failure that names a file under `tests/golden/` means what the model is sent, or what is written to disk, no
  longer matches what barec recorded. That is a change to what the model sees: see the rules in
  [AGENTS.md](../AGENTS.md).
- Interactive-session tests drive the binary in a pseudo-terminal; their failure message shows the screen text the test
  was waiting on.
- On macOS, the build uses Homebrew's GNU readline (`brew install readline`); the system's libedit is not tested.
