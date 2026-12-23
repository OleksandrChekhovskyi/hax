# Usage

Run hax from the directory you want it to work in. Sessions, project instructions, file completion,
and the environment shown to the model are all based on the current directory.

## Workflow

1. Start `hax` in the repository and choose a provider/model with `/provider` if needed.
2. State the goal, constraints, and how the result should be verified. Mention relevant files with
   `@path` rather than pasting large files into the prompt.
3. Let hax inspect the project before prescribing an implementation. Put durable build, test,
   formatting, and safety rules in `AGENTS.md`.
4. Press Esc once when you want to pause after the current step and steer. Use Esc twice only when
   the current model request or command must stop immediately.
5. Review the diff and validation results before accepting the work. hax has no per-command approval
   prompts and is not a security boundary; use OS-level isolation for untrusted work.

## Options

With no arguments, hax starts the interactive REPL:

```sh
hax                              # interactive
hax -p "fix the failing test"    # one-shot
printf "explain x" | hax -p      # one-shot prompt from stdin
git diff | hax -p "review"       # one-shot prompt with piped context
hax -c                           # continue the latest session here
hax --resume                     # pick a session for this directory
hax --resume=ID -p "continue"    # resume non-interactively
hax --usage                      # account usage across providers
```

| Option | Purpose |
| --- | --- |
| `-p`, `--print` | Run to completion and print the final assistant message to stdout. |
| `--json` | One-shot (implies `-p`) with stdout as JSON-line conversation records, closed by a `result` record. |
| `-c`, `--continue` | Resume the newest session for the current directory. |
| `--resume[=ID]` | Pick a session, or resume an id/unique prefix. The id form works with `-p`; without a prompt it continues the run. |
| `--no-session` | Do not record this run or add its prompts to persistent recall. |
| `--raw` | Send only the prompt: no system/context sections and no tools. |
| `--bare` | Keep the base prompt, environment, and tools, but omit project/delegation context. |
| `--provider=NAME` | Select a provider for this run. |
| `--model=ID` | Select a model for this run. |
| `--effort=LEVEL` | Select reasoning effort for this run. |
| `--preset=NAME` | Apply a named preset; explicit provider/model/effort flags still win. `hax NAME` is a shortcut for it. |
| `--usage` | Print account usage, as `/usage` does, and exit. Reports on the provider `--provider` or `--preset` selects, or else on every provider that reports usage and has credentials. |
| `--md[=WHEN] [FILE]` | Print a Markdown file, or piped stdin, and exit: formatted on a terminal as in the REPL, with long documents paged; unchanged when piped or redirected. `--md=always` formats it wherever it goes, as for `less -R`. |
| `-h`, `--help` | Show current CLI help. |
| `-v`, `--version` | Show the version. |

A picker needs a terminal, so use `--resume=ID` rather than bare `--resume` with `-p`. `--raw` and
`--bare` still record the conversation; combine either with `--no-session` for a disposable run.

### One-shot mode

In one-shot mode, positional arguments are joined with spaces. Input piped or redirected into hax is
added after them as context; with no arguments, that input is the prompt itself. hax reads that
input until it ends, so redirect from `/dev/null` when hax should not read stdin, such as inside a
`while read` loop or when started by a program that leaves stdin open.

```sh
gh pr diff 123 | hax -p "any issues with these changes?"
hax -p "summarize the failures" <build.log
```

The final answer goes to stdout; the provider banner, usage stats, errors, and resume hint go to
stderr. This makes `hax -p` safe to pipe without losing diagnostics:

```sh
answer=$(hax -p "summarize the public API")
hax -p "produce JSON only" >result.json 2>run.log
```

On a terminal, the answer is shown as formatted Markdown, as in the REPL. Piped or redirected, it
is the model's text without formatting.

For orchestrators and scripts that want to observe a run as it happens — turns, tool calls,
cost — `--json` (which implies `-p`) turns stdout into a JSONL event stream: the run's session
records live as they are appended, closed by a `result` record with the outcome, final text,
usage, and the session id for a follow-up `--resume=ID -p`. The stderr banner and stats are
omitted; errors and warnings still go there. The records are described in
[sessions.md](./sessions.md).

```sh
hax --json "fix the failing test" |
    jq 'select(.kind == "tool_call" or .type == "result")'
```

A one-shot run is unlimited by default; set `max_turns` to abort after that many provider
round-trips.

A one-shot run responds to signals the way the REPL responds to Esc: SIGUSR1 pauses cleanly after
the current step, or at once if the model has not started answering (outcome `paused`), and SIGINT
(Ctrl-C) or SIGTERM interrupts at once, saving completed work (outcome `interrupted`, exit status
130); a second signal kills the process. The session stays resumable: `hax --resume=ID -p`
without a prompt continues where the run stopped, and a new prompt steers it instead.

## REPL commands

Type `/help` for the authoritative live list.

| Command | Purpose |
| --- | --- |
| `/new [preset]` | Start a fresh conversation, optionally with a preset. `/clear` is an alias. |
| `/resume` | Pick a past session for this directory. |
| `/fork [n]` | Create a new session before an earlier prompt; `/fork 0` clones the current tip. |
| `/undo [n]` | Roll the conversation back to before an earlier prompt. |
| `/provider [id]` | Switch provider. |
| `/model [id]` | Switch the current provider's model. |
| `/effort [level]` | Set reasoning effort, when the model supports it. |
| `/preset [name]` | Apply a config-defined preset. |
| `/preset-save <name> [tint]` | Save the current provider/model/effort as a preset. |
| `/config [key [value]]` | Inspect settings or change one for this process. |
| `/compact [focus]` | Summarize older context, optionally emphasizing a focus. |
| `/copy` | Copy the latest assistant response. |
| `/tasks [kill <id>... \| kill all]` | List or stop background tasks. |
| `/session` | Show the session's selection and usage totals. |
| `/usage` | Query provider account/subscription usage when supported. |
| `/login [provider]` | Log in to a provider account with a hax-managed token (ChatGPT/codex). |
| `/logout [provider]` | Revoke and remove a hax-managed login. |
| `/help` | List commands and keyboard shortcuts. |

Without an argument, `/provider`, `/model`, and `/effort` open pickers, and the provider and model
pickers continue to the settings that depend on them. With an argument they switch directly:
`/provider <id>` starts on the provider's default model, or none until `/model` picks one, and
`/model <id>` keeps the current effort where the new model allows it. Model ids complete from the
provider's model list, fetched in the background; where that isn't available, open the `/model`
picker once.

Prefer `/fork` when trying an alternative: the original session stays intact. `/undo` has no redo;
the removed user turns still count toward the session's usage totals.

## Keyboard shortcuts

The editor supports common readline-style movement and history keys. Notable hax bindings:

| Key | Action |
| --- | --- |
| Enter | Submit; at a paused empty prompt, continue without adding a message. |
| Shift-Enter | Insert a newline in supported terminal setups. Otherwise, use Ctrl-J or Alt-Enter, or configure your terminal to send LF. |
| Up / Down | Recall previous/next prompts. |
| Ctrl-R | Search prompt history. |
| Esc | Pause after the current step so you can steer. |
| Esc Esc | Interrupt the model or running tool immediately. |
| Ctrl-C | Clear the current prompt; twice on an empty prompt quits. |
| Ctrl-D | Quit on an empty prompt. |
| Ctrl-L | Clear the screen and redraw the prompt. |
| Ctrl-G | Edit the prompt in `$VISUAL` or `$EDITOR`. |
| Ctrl-O | Open the rendered conversation in `$PAGER`. |
| Ctrl-T | Open the model-facing transcript in `$PAGER`. |
| Ctrl-V | Paste an image, or clipboard text when no image is available. |
| Tab | Complete a `/` command name or argument. |
| `@` + Tab | Choose a project file with `fzf`. |

Ctrl-O is the best view for reviewing what happened. Ctrl-T includes the system prompt, tool schemas,
model-visible tool calls/results, and post-compaction context; use it when diagnosing why the model
behaved a certain way. Both default to `less -R` when `$PAGER` is unset.

## Project instructions and context

Unless `--raw` is used, hax gives the model:

1. the built-in base prompt, plus configured prompt additions;
2. an Environment section with the working directory, platform, shell, model, Git root, and useful
   command-line tools;
3. discovered `AGENTS.md` instructions and skill descriptions; and
4. tools for reading, editing, writing, and running commands.

`AGENTS.md` is intended for stable instructions, not task-specific prompts. Useful contents include:

- build, test, lint, and formatting commands;
- where important modules live;
- project naming and structure conventions;
- commands or files that must not be changed;
- the expected validation before work is considered complete.

hax loads a global `~/.config/hax/AGENTS.md` first. In a Git worktree, it
then loads files from the repository root down to the current directory, allowing narrower rules to
follow broader ones. Outside Git, it considers only `./AGENTS.md`.

Skills are discovered at `<dir>/.agents/skills/<name>/SKILL.md`, searched in this order:

1. the current directory, then each parent up to the repository root (outside Git, only the current
   directory);
2. `~/.config/hax/skills/`, for skills meant only for hax;
3. `~/.agents/skills/`, the cross-agent location other tools install into and read from.

The directory name is the skill's name, and the first match for a name wins, so a nearer directory
shadows a wider one. hax only reads `~/.agents/skills` and never writes to it. The model sees each
skill's name and the `description` from the YAML front matter that opens its `SKILL.md`, and reads
the whole file when a task matches, so the description should say when to use the skill. A skill
should explain when and how to use a CLI or repeatable workflow; project policy usually belongs in
`AGENTS.md` instead.

Use `--bare` for a task that needs tools but should not receive project instructions, skills, or
subagent guidance. Use `--raw` only when you want a plain model chat with no tools. Individual
context sections can also be turned off with the `no_*` settings in
[configuration.md](./configuration.md).

## Files and images

Mention a file as ordinary prompt text, for example `@src/main.c`. With `fzf` installed, type an
`@`-prefixed fragment and press Tab to search project files. In a Git repository the picker includes
tracked and untracked-but-not-ignored files. `@../`, `@~/`, and absolute prefixes search from the
named directory. Selecting a file inserts its path; the model reads it only if needed.

Ctrl-V copies a clipboard image to a temporary file and inserts its path. If no image is available,
hax tries to paste text instead.

On Linux and the BSDs, hax uses `wl-paste` (Wayland) or `xclip` (X11). On WSL, hax can also read an
image from the Windows clipboard with `powershell.exe`. It does so unless `wl-paste` reports a
clipboard without images, or either utility offers a PNG, JPEG, GIF, or WebP image. This fallback
requires WSL interop and works for images only. macOS needs no extra utility.

Image understanding depends on the selected model/provider. hax detects support when metadata is
available, and `image_input` can override detection.

## Sessions and prompt history

Non-empty conversations are recorded as JSONL session files under:

```text
~/.local/state/hax/sessions/<encoded-cwd>/
```

Sessions are scoped to the current directory. `-c`, `--resume`, and `/resume` therefore list the
sessions for where hax is running, not every repository. Sessions inactive for 30 days are removed
by default; set `session_retention_days` to another value or `0` to keep them indefinitely. The
file format is documented in [sessions.md](./sessions.md) and is safe to read from scripts.

Prompt history (Up, Ctrl-R) is scoped the same way: each directory keeps its own `history` file
beside its session files, so recall stays within the project.

Resuming restores the provider, model, effort, and preset last used by that conversation. A CLI
selection flag deliberately overrides the restored choice:

```sh
hax --resume=ID --model=other-model
hax --resume=ID --preset=review
```

The new selection is recorded in the resumed session. If its old provider or preset is unavailable,
hax reports the problem rather than silently choosing another backend.

`--no-session` (or `no_session`) prevents new session and prompt-history writes. It does not hide
existing sessions or disable prompt recall.

## Pausing and steering

The first Esc requests a clean pause. Work already in flight normally finishes, including tool calls
and compaction, and hax returns to a prompt before the next model request. If the compaction ran
for a message you just sent, the message returns to the prompt unsent. At that prompt:

- press Enter on an empty line to continue;
- type a message to add new direction before the next model request; or
- use commands such as `/model`, `/compact`, or `/session` before continuing.

Esc again requests an immediate interrupt. Answer text already shown and completed tool activity
remain visible, but unfinished reasoning is discarded so it cannot confuse the next request. If the
model had not yet produced answer text or a tool call, the conversation is left unchanged; press
Enter on an empty line to retry. `max_turns` provides the same kind of periodic check-in after a
configured number of model round-trips. In one-shot mode, SIGUSR1 and SIGINT request the same
pause and interrupt from outside; see [One-shot mode](#one-shot-mode).

Resuming an interrupted conversation (`--resume`, `-c`, `/resume`) offers the same empty-Enter
continue at the first prompt.

A spinner that only waits, such as fetching models, usage, or model details, has nothing to pause:
the first Esc ends it and returns to the prompt. A message you just sent that was waiting on model
details comes back to the prompt unsent.

## Terminal notifications

hax tells the terminal whether it is working, waiting for you, done, or failed (OSC 7501), so
terminals that show program status can mark the tab that needs you. These reports never include
your prompts or the model's answers. Set `program_status` to `off` to stop them.

When hax finishes or stops after the terminal window lost focus, it also rings the bell. Until the
terminal reports a focus change, hax assumes you are watching, so a terminal that does not report
focus never rings; tmux reports it only with `set -g focus-events on`. Set `notify` to `bel` to ring
every time, to `osc9` for a desktop notification that previews the answer instead, or to `off` for
neither.

## Background tasks and delegation

Long-running commands may detach into managed background tasks instead of being killed at the bash
timeout. `/tasks` shows them. The model can wait for a task, collect its output, or stop it; completed
tasks are reported without polling. Tasks belong to the conversation and are stopped when you leave
it. In one-shot mode, tasks not awaited before the final answer are stopped.

Set `no_tasks` to disable this behavior and make command timeouts kill the command. Related timeout
and concurrency settings are listed under Tools and transport in
[configuration.md](./configuration.md#tools-and-transport).

When explicitly asked to use subagents, hax can run additional `hax -p` processes as background
tasks. They inherit the current provider/model/effort by default. Presets with a `description` are
advertised to the model as named roles; favorite-only presets remain private picker shortcuts. Keep
delegation for independent work that benefits from parallel context — ordinary small tasks are
faster and cheaper in one conversation.

## Context, compaction, and usage

When hax finishes working on a prompt, it shows how long that took, the current context use, and
the conversation's spend so far, as far as the provider or model metadata can supply them. A `~`
marks estimated cost. One-shot runs print the same line on stderr when they finish.

`/session` shows the conversation's totals, including undone user turns and retried requests, with
a token row per model when models were switched; a resumed session shows the same totals. `/usage`
asks the provider for account-level usage, such as subscription limits or remaining credit, when
supported; `hax --usage` does the same without starting a conversation.

Automatic compaction summarizes the older part of the conversation as it nears a known context
window: at 85%, or earlier on a small window to leave room for the summary. It runs only when the
conversation goes on, so a conversation you leave is never summarized for nothing. Use `/compact`
earlier when the conversation has accumulated obsolete exploration, optionally naming what the
summary must preserve. Manual compaction works even when the model's context limit is unknown.

If the conversation outgrows the context window, even one whose size hax does not know, hax
compacts it and carries on; with automatic compaction off, `/compact` recovers it. A conversation
too large to summarize whole is shortened first, oldest detail first, so restate anything from
early on that still matters. If hax does not recognize a server's context-overflow error, add its
wording to the provider's `overflow_phrases` setting (see [providers.md](./providers.md)).

After three automatic compactions fail with none succeeding in between, hax stops trying and says
so. A successful `/compact`, a change of provider, model, effort, or any `/config` setting, `/undo`,
`/fork`, or a new conversation lets it try again.

For local servers, configure a context window large enough for the system prompt, project context,
conversation, and response. A small server-side context often appears as truncated answers rather
than a hax error; see the provider-specific notes in [providers.md](./providers.md).
