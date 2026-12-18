# Recorded behaviour

These files hold what this program sends the model and writes to disk. They were first recorded from the original
Python implementation, and this C program is now their reference: change one only on purpose, and when what the model
sees is meant to change.

- `headless/`: the request bodies and transcript of a scripted run.
- `context/`: first-message context blocks.
- `text.json`: model-visible strings.
- `export_c_session.md`: the Markdown export of a scripted session.

`@@TMP@@`, `@@OS@@` and `@@DATE@@` are filled in by `t_golden()` in `tests/t.c`.

## Re-recording

- `headless/*.json`: run `BAREC_RECORD=1 make test T="record reply_without_streaming"`. Each test rewrites its own
  fixture from barec's output; review `git diff tests/golden` before committing, since every changed byte is something
  the model now sees differently.
- The others are written by hand or copied from a run: `context/` from the first request's first user message of a
  session in the folder the file names (with the temporary folder replaced by `@@TMP@@`), `export_c_session.md` from
  `barec export`, and the text files from the strings in `src/`. Then run `make test`.
