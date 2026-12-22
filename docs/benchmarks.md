# Benchmark runs

The Python version of Freehand kept its agent loop in standard-library Python that was copied into task containers,
and shipped a Harbor adapter. Neither exists any more. This version is one C program, `barec`, and has no
benchmark adapter of its own; a benchmark harness runs it as a command, headless.

## Getting the binary into a task container

`barec` built from source links dynamically against libcurl and readline (and the C library), so it runs
in another container only when the container has compatible versions of those libraries. Three ways that work:

- **Use a released binary** ([README](../README.md#install)): it is static and runs in any Linux container.
- **Build it in the container**, with a C compiler, make and the libcurl and readline headers (on Debian and Ubuntu:
  `build-essential libcurl4-openssl-dev libreadline-dev`; on Alpine: `build-base curl-dev readline-dev`), from a
  checkout:
  `make && make install PREFIX=/usr/local`.
- **Build it on an image of the same distribution and release** as the task container, and copy `build/barec` in.
  The container then needs the runtime libraries (on Debian and Ubuntu: `libcurl4` and `libreadline8`; on
  Alpine: `libcurl` and `readline`).

The task container also needs `bash`, and, if the model is to use it, `git`.

## Running a task

```bash
export BAREC_HOME=/tmp/barec-home          # keep sessions out of the task's files
cd /app
barec --api-base http://<server>/v1 --model <model> -p "$(cat task.txt)" --json > events.jsonl
```

- `--api-base` includes `/v1`. `--api-key-env NAME` names the variable that holds a key, if the server wants one.
- The run prints the model's final reply on stdout (or, with `--json`, its events, one per line, with a final `result`
  event that has the status, the reply and the token counts; see [Headless runs](usage.md#headless-runs)). The
  events are not stored: the redirect is the record of the run.
- The exit status is 0 when the task is done, 1 on an error, 2 when it stopped at a limit (`max_turns`,
  a full context), 64 on a usage error, 75 when the session is busy in another barec and 130 when
  interrupted.
- A headless run is capped at 1000 model calls (`max_turns`) and does not ask about trust: the folder's
  `AGENTS.md` is left out unless the folder was trusted under the same `BAREC_HOME`.
- The session's directory (in `$BAREC_HOME/sessions/`) has the final transcript, its `state.json` (counters and how
  the run ended) and every command's full output. The requests themselves are not kept, so a run cannot be replayed
  exactly; keep the `--json` events and the session folder ([sessions.md](sessions.md)).

Settings that make runs comparable go in `$BAREC_HOME/config.json` (see [config.md](config.md)): for example
`request_extra` for sampling parameters and `max_retries` for how
many times a failed request is tried again before the run ends. Without a
known context window (`context_window`) the status line shows the context
size without `/ <window>`.
