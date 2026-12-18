# CI

[CI](../.github/workflows/ci.yml) runs for every pull request and every push to `main`. It has two jobs.

| Job | What it checks |
| --- | --- |
| Build and test (Linux, macOS) | `make` builds without warnings, `--version` runs, `make test` passes |
| Lint and sanitizers (Linux) | no line is over 120 columns, `make san` passes |

The tests are C (`tests/test_*.c`, their API in `tests/t.h`). They run the built binary against a fake Chat Completions
server (`tests/fake_chat.c`), or call barec's own functions; none needs a model or network access beyond localhost. What
the model is sent is compared byte for byte with recordings in `tests/golden/`.

## Running the same checks locally

```bash
make && make test
make san
awk 'length > 120 {print FILENAME ":" FNR}' src/*.c src/*.h tests/*.c tests/*.h Makefile install.sh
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
