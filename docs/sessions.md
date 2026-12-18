# Sessions on disk

Each session is a directory under `$BAREC_HOME/sessions/` (`~/.local/state/barec/sessions/` by default), named
`YYYYMMDD-HHMMSS-xxxxxx`. It holds:

```
config.json         the settings this session runs with; the model's tool description mentions it
transcript.json     the conversation the model is sent; the model and you may edit it
state.json          where the session was left: identity, title, counters, status, the transcript's hash
lock                held by the one barec that has the session open
log/outputs/        the full output of every command, one file per call (t001_c1.txt: turn 1, call 1)
log/transcript.last_good.json   the transcript as the server last accepted it
```

`transcript.json`, `config.json` and `log/outputs/` keep their place because the model is told where they are: the
prompt names the transcript's path, the tool description names `config.json`, and a shortened output says where its
full text is. `log/transcript.last_good.json` is what is put back when the server refuses an edit of the transcript.

Nothing else is written there. The system prompt is the binary's, rebuilt each time a session opens. A new session,
or a fork, is put together in a folder whose name starts with a dot and renamed into place once it is complete, so a
listing never shows half a session; folders whose names start with a dot are not sessions.

## What is kept, and what is not

barec keeps what the next request needs, not a history of the run. The terminal shows what happened as it happens,
and `barec -p --json` prints it as events; neither is stored. What is on disk afterwards is the transcript the model
will be sent, the state, and the full output of each command. Earlier versions kept an append-only journal and a
trace of every request; a session such a version wrote has `journal.jsonl` and no `state.json`, and this version
names it and leaves it alone rather than opening it.

So a run cannot be replayed exactly: what the model was sent at a given call is not kept once the transcript has been
edited or folded. Save the `--json` output when you need a record (`barec -p TASK --json > run.jsonl`).

## state.json

One JSON object, replaced whole (written to a temporary file and renamed):

- identity: `session_id`, `cwd` (the folder it was started in), `created`, `interactive`, `project`;
- `title` and `asked` (when you last wrote; `barec sessions` lists by it, newest first);
- the counters behind the status line: `turn`, `model_calls`, `tool_calls`, `input_tokens`, `cached_tokens`,
  `output_tokens`, `reasoning_tokens`, `last_context_tokens`, ...;
- how the last turn ended: `status` (`done`, `error`, `interrupted`, `stopped_max_turns`, `context_full`, or
  `running` while a turn is under way) and `finish_summary`;
- `transcript_sha` and `transcript_items`: the hash and length of the transcript as barec last saved it. A
  transcript with another hash was edited, by the model or by you, and the edit is taken up (a `transcript_edit`
  event, and a note to the model) the next time the session needs it, even if it was made while the session was
  closed.

Two more fields appear only for a moment:

- `tail`: during a turn, the items added since the transcript was last saved. The model's reply with its tool calls
  is saved here before any of the commands runs, and each result after its command finishes, so that a turn cut
  short keeps what was done. `transcript.json` itself is replaced at the end of each step.
- `pending`: written just before `transcript.json` is replaced, with the old and the new hash, and removed just
  after. It says, after a crash between the two, which of the two files is current.

## Locking

A barec that opens a session takes an exclusive lock on its `lock` file and holds it until it leaves the session,
including while it waits at the prompt. A second barec (an interactive one, `barec -p -c`, or `barec sessions rm`) is
told the session is open elsewhere and exits with status 75; it changes nothing. A lock file that cannot be opened at
all is an error (status 1) with the path and the cause, not a busy session. Listing sessions takes no lock.

`/resume` and `/fork` in an interactive session open the other session first and only then leave the current one, so
a switch that fails leaves you where you were. A fork of the open session copies it while its lock is held.

The lock is advisory (`flock`): it keeps barec processes apart, not you. You can read or edit any file of an open session.

## Recovery

When a session is opened:

- a crash in the middle of a turn: the items in `tail` are put back after the transcript. A tool call without a
  result gets one saying the process stopped before it returned, and the model is told so. **The command is not run
  again:** barec cannot know whether it ran, and the model decides what to do.
- a crash in the middle of a save: the transcript's hash says whether the new file was written. If it matches
  neither the old nor the new hash, barec stops with a message naming the files and opens nothing; check
  `transcript.json` against `log/transcript.last_good.json`, then remove `pending` from `state.json`.
- a transcript that no longer parses (not JSON, items that are not messages, text after the list): barec says why and
  does not open the session. It never starts it over with an empty conversation. Fix the file, or copy
  `log/transcript.last_good.json` over it.
- a save that fails during a turn (a full disk, a folder made read-only): the turn stops at once with the path and
  the cause. Nothing more is sent to the model and no further command of the batch runs; when the command that had
  just run could not have its result saved, barec says so, and does not run it again.

`log/transcript.last_good.json` is replaced only after the server has accepted a request built from the transcript,
so an edit the server refuses can be undone. When that copy cannot be read either, the turn ends with an error
saying so; the model is not told that anything was restored.

## Editing and folding

The transcript is a plain JSON file, `{"items": [...]}` (a bare list is read too), of Chat Completions messages.
`/edit` opens it in your editor; the model edits it with bash. Either way the next request uses the edited file.

`barec fold TRANSCRIPT N SUMMARY_FILE` replaces turns 1 to N with one summary message, cut just after turn N's status
line. It is an ordinary edit of the file: it takes no lock, changes no counter, and is picked up by the session like
any other edit. It reads the transcript with the same strict reader as the session and refuses one it cannot parse.
Folding again replaces the earlier summary along with the turns.

## Cleaning up

`barec sessions rm ID` deletes one session (not while it is open). barec deletes nothing on its own; the folders are
plain files, so `find` does the rest. Sessions whose folder has not changed for 30 days:

```sh
state="${BAREC_HOME:-${XDG_STATE_HOME:-$HOME/.local/state}/barec}"
find "$state/sessions" -mindepth 1 -maxdepth 1 -type d -mtime +30 -exec rm -rf {} +
```

Only the full command outputs, which take the most room, keeping the conversations:

```sh
find "$state/sessions" -path '*/log/outputs' -type d -mtime +30 -exec rm -rf {} +
```
