# Philosophy

barec is an agent for OpenAI-compatible models: one C program, a small set of dependencies, and a harness
that leaves the decisions to the model. Two ideas meet in it. From
[Freehand](https://arxiv.org/abs/2612.02442) it takes the agent loop: give the model a shell, its own memory and a meter, and let it decide everything else. From
[hax](https://github.com/OleksandrChekhovskyi/hax) it takes the way the program itself grows: through files,
subprocesses and scripts, never through a framework inside the binary.

At its core barec is as minimal as it can be, and it stays that way: everything the model sees and everything the
harness does is the least that today's models need, and each new generation of models is a reason to take more away
([Strip the harness at every model leap](#strip-the-harness-at-every-model-leap)).

This document records that approach and the features barec leaves out on purpose, each with the pattern that covers the
need. The aim is that "why doesn't barec have X?" has a written answer.

## The model decides

Before the task the model sees about 200 words and one `bash` tool. After every turn it sees one status line: the
turn, the context size, the tokens so far and the time. Past 60% of the window one more line says that finished turns
can be folded. Its transcript is a JSON file it may edit; if the file changes, its version is what is sent next. The
model sets each command's timeout and can detach long jobs.

That text is fixed. It is the design the Freehand paper measured, with two changes: the line at 60% is barec's own, and
the prompt's first sentence says "an agent with a shell" where the paper's says "a coding agent", because barec is pointed at whole machines, not only code.
barec does not change it as part of other work.

## Strip the harness at every model leap

Anthropic's advice for agent harnesses is that each part of one encodes an assumption about what the model cannot do
on its own, and that those assumptions go stale as models improve
([Harnessing Claude's intelligence](https://claude.com/blog/harnessing-claudes-intelligence)). barec follows it. When
a new generation of the models it is pointed at arrives, the question is not what to add for it but what to take away:
each sentence of `prompt.md`, the tool description, the status line, each harness note and each limit is tried without
it, and what the new model no longer needs goes.

This is barec's core rule, not an occasional cleanup, and it always holds: the harness is never larger than the models
it runs need it to be.

A removal is measured, not assumed. Run the same tasks headless before and after ([benchmarks.md](benchmarks.md)) and
compare how many are done, the tokens and the time; a part stays only where taking it out costs something. The removal
is a change of its own, never part of other work, and updates `tests/golden/` with it.

## The program grows from outside

Extending barec does not mean writing C. What can already be shaped without it:

- **Project instructions:** `AGENTS.md` files, read into the first message.
- **Persona:** `SOUL.md` in the config folder, the voice the model keeps in every session.
- **Memory:** Markdown files the model keeps with its shell; their index is read into the first message.
- **Skills:** `SKILL.md` directories that tell the model when to reach for a tool.
- **Reusable prompts:** files you `@`-mention at the prompt; the model reads the file it is pointed at.
- **Settings:** one JSON config file, with request fields passed through as they are.

barec composes as a Unix tool. `barec -p` prints the final answer on stdout, `barec --json` streams the same records the
session keeps, and the exit status says how the run ended. Orchestration is a script around it:

```sh
barec -p "fix the failing tests"
until make test; do
    barec -c -p "the tests still fail; keep going" || [ $? -eq 2 ] || exit 1
done
```

## Left out on purpose

### Automatic compaction

The model edits its own transcript; that is the context management. A harness that summarizes at a threshold decides,
before the model has seen the task, what is worth remembering. When the context is full the run stops and says so
(exit status 2), and the next run can start fresh or continue. A model that wants a
running summary keeps one there itself; the built-in `context` skill shows how.

One line helps a model that does not watch the meter: when the context grows past 60% of the window (`fold_hint_percent`), the harness says
so once and points at the skill. Nothing is summarized or removed for it; the model may ignore the line. It is there
because some models, small ones above all, fill their window without ever touching the transcript. Like every harness
note it is to be measured, and goes when the models no longer need it.

### File checkpoints, `/undo` and `/diff`

Version control already exists. Work in a git repository, and put "commit before large changes" in `AGENTS.md` if you
want the model to do it. `git diff` and `git restore` do the rest, with nothing hidden in a second repository.

### A run history, request traces and replay

A session keeps what the next request needs: the transcript, a small state file and each command's output. It does
not keep a log of what happened or a copy of every request, and a run cannot be replayed exactly; once the
transcript is edited or folded, what was sent before is gone. Two records of the same run drift apart, and a second
writer is a second way to fail. Who wants the history has it: `barec -p --json` prints every event, and a redirect
keeps them.

### Progress updates and reminders

The model is not asked to report progress or reminded when it has been quiet (the one reminder is about its
[context](#automatic-compaction)). It says what it wants to, when it
wants to, and the terminal shows each command as it runs. A model that should talk more is told so in `AGENTS.md`.

### Commands inside a session for model, effort or a shell

`--model` and `--effort` apply when a session is started or resumed (`barec -c --model NAME --effort high`), and
`config.json` holds the defaults. A command of your own runs in your own shell; paste what the model should see.

### MCP

A capability the model needs is a command-line program with a skill that says when to use it. The model already knows
how to run programs, read their help and recover from their errors, and the program stays usable by you and your
scripts too. A service that offers only an MCP server is reached through a small separate CLI, not through a client
inside barec.

### Hooks

A hook either watches a run or steers it. Watching is `barec --json`. Steering is a script around `barec -p`, which can
be read, versioned and tested like any other program. Formatting after an edit is an `AGENTS.md` line: a formatter that
rewrites files behind the model's back leaves it out of step with the tree it thinks it edited.

What a script cannot do is intercept a tool call inside a turn. barec leaves that out instead of offering a substitute.

### Custom slash commands

A reusable prompt is a file. Keep it in the repository and `@`-mention it; Tab completes the path.
Project conventions belong in `AGENTS.md`, where they apply without being invoked.

### Permission prompts

A prompt before each command interrupts routine work, trains reflexive approval, and is not a security boundary: it
runs inside the process it guards. The boundary is the operating system. Run barec in a container or VM when the input
is untrusted or a mistake would be costly.

### Editor protocols

barec does not speak ACP or any other editor protocol. An editor plugin drives `barec -p --json -c` like any other
script.

### Hosted agent platforms

barec talks to one kind of model server: an OpenAI-compatible Chat Completions endpoint, local or hosted (for example
llama.cpp's `llama-server`, Ollama, LM Studio, or a hosted provider). It does not integrate with hosted agent platforms.
It asks the server for its model once per session and, when the context window is not configured, asks llama.cpp for it.

### A rich terminal display

The interactive session is a readline prompt that scrolls; your terminal keeps its scrollback. Where another program
does a job well, barec uses it: `$EDITOR` for the transcript, your own shell for your own commands (there is no
`!command`: run it in a terminal and paste what the model should see).

## Dependencies

libc, libcurl, readline and the vendored cJSON and md4c. md4c, a CommonMark parser in one C file, is the one
exception made since: drawing a reply's Markdown well needs a whole parser, and a vendored file adds no system
package. Each dependency is a lasting cost to every build, port and audit, so
the default answer to a new library is no. Code builds with `-std=c11 -Wall -Wextra -Werror` on Linux and macOS,
which CI tests, and is written to build on the BSDs, which it does not.

## The bar for a new feature

When something seems missing, ask in this order:

1. Can the model decide it itself, given a shell and its transcript?
2. Can an `AGENTS.md` line or a skill cover it?
3. Can a script around `barec -p` cover it?
4. Would it be used routinely, not configured once and forgotten?

Only a feature that passes all four goes into the binary, built directly as a feature, never as a framework for
features.

The global display palette is an approved, narrow exception to the fourth question. A color preference can indeed be
configured once and forgotten, but automatic background adaptation recurs whenever the person changes terminal
themes. The exception is limited to the person's display: it has no session-setting, model-context or harness-decision
path, and it does not add a richer terminal UI.
