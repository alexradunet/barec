---
name: context
description: Keep transcript.json small by folding finished turns into one running summary that you rewrite as you
  go. Use when the status line shows the context past about half the window, after finishing a part of the task, or
  before reading something large.
---
# A running summary in transcript.json

Your context is `transcript.json` (its path is in the system prompt). Its `items` are Chat Completions messages:
the task first, then for each turn your `assistant` message, one `tool` message per call, and a `user` status line
`[harness] turn N | context … tokens …`. A status line ends each turn, so it is where you can cut.

Keep the transcript as: the task, one summary, then only the recent turns.

```
items[0]   the task (and the <context> block): keep it
items[1]   {"role": "user", "content": "[summary of turns 1-N] ..."}   rewritten each time you fold
items[2:]  the turns after N, word for word
```

## When

- The context passes about half the window (the status line shows `context X / WINDOW tokens`; without a window,
  `context_window` in the session's `config.json`, or what you know of the model).
- You finished a part of the task and its exploration is no longer needed.
- Not every turn: each edit makes the server read the transcript again from the first changed item. Fold in batches,
  keep the last two or three turns as they are.

## What the summary keeps

Write it for yourself, as if you had to continue from it alone:

- the goal and what "done" means, if the task message does not already say it;
- decisions made and why, and what was tried and failed (so you do not try it again);
- files changed or created, with the state they are in;
- facts you will need: paths, function names, commands that build and test, error messages still open;
- what is left to do, in order.

Leave out command output you can get again: name the command or the file in `log/outputs/` instead. The old summary is
inside the turns you fold: carry over what still matters from it.

## How

Fold through turn N, with the new summary on stdin:

```sh
barec fold TRANSCRIPT N - <<'EOF'
goal: ...
done: ...
left: ...
EOF
```

It keeps the task, puts the summary in its place and keeps everything after turn N's status line. It writes the file
in one step, refuses a turn that has no status line, and prints the item counts. The harness then says it loaded your
edited transcript; the turn you are in is kept after it.

Without `barec fold`, edit `transcript.json` yourself, and cut only right after a status line: a `tool` message must
keep the `assistant` message whose `tool_calls` it answers.
