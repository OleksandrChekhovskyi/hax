# AGENTS.md

Guidance for AI agents working in this repository. Keep this file high-level: commands,
architecture seams, and durable conventions belong here; module-level details belong in code or
headers.

Before preparing an upstream contribution, read [CONTRIBUTING.md](CONTRIBUTING.md). Do not open
upstream issues or pull requests, or post comments or reviews, on a contributor's behalf. Prepare
code, tests, and attributed notes locally; leave the GitHub conversation to the contributor.

## Build, test, lint

```sh
make                                      # build (quiet; sets up build/ on first run)
make tests                                # build + all tests (unit + e2e)
make lint                                 # clang-format + style script + clang-tidy + ruff + ty
scripts/check.py test <name>...           # build + selected tests (one or more names)
```

`Makefile` delegates to `scripts/check.py`, which relays diagnostics and one-line results but
drops routine progress — prefer these over raw meson invocations to keep output small. `V=1`
relays every runner's full output instead. Runs sharing a `BUILD_DIR` take turns, so name
several tests in one `scripts/check.py test` call rather than starting checks in parallel.

`make lint` is the single "is the code clean" gate. Failures say what to fix; the conventions
behind them live in `.clang-format`, `.clang-tidy`, `ruff.toml`, `ty.toml`, and
`scripts/lint_style.py`'s docstring. Run `clang-format -i` or `ruff format` on files you touch.

`BUILD_DIR` selects the build directory; these presets are set up on first use. Any other
name needs `meson setup <dir> <options>` first.

| `BUILD_DIR` | Meson options | For |
| --- | --- | --- |
| `build` (default) | `-Ddefault_library=shared`; `debugoptimized` from `meson.build` | everyday build, test, lint |
| `build-asan` | `-Ddefault_library=shared -Db_sanitize=address,undefined -Db_lundef=false` | memory errors, undefined behavior |
| `build-tsan` | `-Ddefault_library=shared -Db_sanitize=thread -Db_lundef=false` | data races |
| `build-release` | `--buildtype=release` | extra inlining warnings; run before a release |

```sh
BUILD_DIR=build-asan make tests
BUILD_DIR=build-tsan scripts/check.py test <name>
BUILD_DIR=build-release make
```

## Manual checks and debugging

[`docs/debugging.md`](docs/debugging.md) covers the knobs in full. The ones an agent reaches for
most:

- `HAX_PROVIDER=mock` runs the scripted/mock provider. Pair with `HAX_MOCK_SCRIPT=path` or
  `scripts/stream_demo.py` for visual checks without a live LLM. Mock runs record no session by
  default: add `HAX_NO_SESSION=0` to check resume, `/session`, or anything else that reads a
  session file, and point `XDG_STATE_HOME` at a scratch directory to keep those files out of the
  user's own session list.
- `HAX_TRACE=path` logs HTTP/SSE traffic with auth redacted.
- `HAX_TRANSCRIPT=path` logs the model-facing transcript, including tools and results.

The REPL prompt and the pickers need a real tty, so they can't be checked by piping stdin.
Use tmux rather than hand-rolled pty scripts — send keys, capture the pane, read the result:

```sh
tmux new-session -d -s haxtest -x 110 -y 32 'HAX_PROVIDER=mock ./build/hax'
tmux send-keys -t haxtest '/model' Enter   # keys; Enter/C-u/Escape as named keys
tmux capture-pane -t haxtest -p            # pane text, escapes already resolved
tmux kill-session -t haxtest
```

Scope cleanup to exactly what you started. The user may be working inside tmux, and this agent
may itself be running inside hax, so anything that matches by name takes their session down
along with the one under test: no `kill-server`, and no `pkill hax` / `killall hax` /
`pkill -f hax`. Kill the session you named, or the PID you captured at launch.

## Architecture

hax is a single-binary REPL:

`input → build context → provider streams events → assemble turn → dispatch tools → loop`

The stable extension seams are `src/provider.h` and `src/tool.h`.

Terminology:

- A **turn** is one provider `stream()` round-trip producing one assistant response and optional
  tool calls.
- A **user turn** is one user prompt plus every spawned turn until the model stops requesting
  tools.
- `ITEM_TURN_BOUNDARY` separates consecutive turns inside one user turn.

Core boundaries:

- Keep shared primitives in small focused modules; there is no catch-all `util`. Extend the
  module whose contract a new helper fits, or give it a focused module of its own.
- The canonical conversation state is the flat, provider-independent `struct item` log
  (`src/item.h`) owned by `struct agent_session`. Compaction appends a summary seed without
  deleting prior history; build model-visible windows with `agent_session_context()` rather than
  slicing the raw log.
- Provider adapters own native API protocols and wire JSON; shared transport owns HTTP/SSE
  mechanics. Adapters serialize `struct context` and emit provider-independent
  `struct stream_event`; agent behavior must not depend on native response shapes.
- `src/turn.{c,h}` is a pure state machine from borrowed stream events to owned conversation items.
  Keep I/O and presentation out of it.
- Behavior shared by the interactive and one-shot frontends belongs below `src/agent.c` and
  `src/oneshot.c`, primarily in `agent_core` and `agent_loop`. Frontends supply presentation and
  cancellation through hooks rather than duplicating the continuation loop.
- Declare user-facing settings in the config registry and consume them by canonical key. Direct
  environment reads are for startup/bootstrap decisions, conventional process environment, or
  deliberately environment-only secrets.
- Process-wide config and live provider state are foreground-thread state. Resolve config and
  prepare owned worker inputs before spawning background work. Use `system/bg_job` for ordinary
  cooperative jobs, and join every worker before destroying state it may access or tearing down
  global libcurl state.
- `model_meta` is the resolved view for live provider/model capability decisions; `catalog` is its
  lower-level metadata and pricing source. Cost estimation belongs in `agent_usage` (one response)
  and `agent_stats` (a whole conversation, derived from its items), not provider adapters.
- `transcript` renders the model-facing conversation, `history` reconstructs the user-facing
  display, and `session` is structured resumable persistence. Do not substitute one representation
  for another.
- Interactive conversation rendering flows through `render_ctx` and `disp`; live indicators are
  explicit direct-terminal owners. Use `terminal/ansi.h` for fixed controls and semantic `theme`
  roles for colors. Settle cursor-addressed output with `vt_resolve` before writing it to a pager,
  file, or other non-terminal sink.

Extension workflows:

- Every provider is one `struct provider_def` (`providers/registry.h`): shipped defs live in
  `registry.c`'s `DEFS[]` table at their autoselect priority, and config.json `providers.*`
  blocks overlay shipped defs or add data-only ones. Prefer pure data; add capability hooks
  (`parse_model`, `probe_model`, `query_usage`, ...) only for genuinely provider-specific
  behavior, and a `construct` override only when construction itself needs code. Hook sources go
  in `meson.build`; a user-visible endpoint variant should be config, not C.
- A compiled-in tool needs its source in `meson.build`, an exported `const struct tool` declaration
  in `tool.h`, and an entry in `agent_core.c`'s `TOOLS[]`.
- A slash command is an entry in `slash.c`'s `COMMANDS[]`. Code that serves only that command lives
  in `src/commands/<name>.c`, exporting `<name>_command` and, when its arguments complete,
  `<name>_choices`. A name another module in `src/` already uses takes a `_cmd` suffix
  (`session_cmd.c`), since a same-named header there would shadow the other one. Logic other
  callers share stays in its own module, as selection does in `select.c`.
- Keep protocol translation and terminal-independent state machines pure and separately testable;
  do not require HTTP or a TTY to test parsing and state transitions.

## Tests

Unit tests are plain C binaries using `tests/harness.h` (`EXPECT`, `EXPECT_STR_EQ`, `T_SKIP`,
`T_REPORT`). Create scratch directories with the harness's `t_tempdir()`, which removes them at
process exit; raw `mkdtemp` in tests fails `make lint`. The harness also isolates each test from the
user's environment before `main`, so a test sets what it depends on and need not clear the rest. To
add a test, append its source to `test_sources` in `tests/meson.build`, grouped to mirror the
production `sources` list. Test names are path-derived: `tools/test_read.c` becomes `tools/read`,
and `test_buf.c` becomes `buf`.

End-to-end scenarios follow the same conventions in Python: standalone scripts under
`tests/e2e/`, registered in `e2e_scenarios` in `tests/meson.build`. They run the built binary
hermetically against inline mock-provider scripts via `tests/e2e/harness.py`; its docstrings are
the how-to, and `scripts/mock/` holds the fixtures for manual checks instead. REPL scenarios drive
the binary through tmux with its `Terminal`; a change to REPL layout or terminal handling comes
with one.

Where a test goes:

- A test file mirrors the production module it exercises, and behavior is tested in the module
  that owns it. When a change extends a shared module and adds a consumer of the extension, test
  the extension in the shared module's file with the smallest input that exercises it, and test
  only the consumer's own code in the consumer's file. Shipped data tables and their ordering are
  tested where the table lives.
- Use the lowest level that can observe the behavior: a pure function over an assembled object,
  an object against a fake peer (loopback socket, scratch directory, scripted stream) over the
  built binary. Reserve `tests/e2e/` for behavior only visible from the binary: CLI flags and
  exit codes, stdout and stderr shape, signal handling, terminal interaction. Drive scenarios
  with the in-process mock provider by default; stand up a fake endpoint (for example
  `scripts/mock_openai_server.py`) only when the behavior under test depends on the network
  path, such as a picker over a live listing or a retry indicator, not to inspect the request
  the binary sent.
- Do not assert the same behavior at two levels. Once a unit test pins it, an e2e scenario that
  repeats the check adds run time without adding signal.
- Keep tests fast: every change runs the whole suite. Wait for the specific state or output a step
  needs instead of sleeping, add scripted delays only where the behavior under test needs them,
  and leave headroom for CI runners slower than your machine. `build/meson-logs/testlog.json`
  records per-test durations; a new test should not land among the slowest.
- Before writing a fixture (loopback server, fake command on `PATH`, scripted stream, scratch
  tree), look for one in sibling test files or the `test_support` library and reuse or extract it
  rather than copying it. Shared fixtures are a header plus a `.c` beside it (`tests/harness.h`,
  `tests/loopback.h`, `tests/tools/bash_fixtures.h`), built into `test_support` in
  `tests/meson.build`.

## Code style and conventions

- C11, warning level 3, with the project feature defines from `meson.build`.
- Linux-kernel-inspired userspace style: snake_case, no typedef'd structs, function braces on
  their own line, control-flow braces on the same line.
- Every source file starts with `/* SPDX-License-Identifier: MIT */`.
- Use plain `malloc`/`calloc`/`free`; `xmalloc`/`xstrdup`/`xasprintf` in `src/xalloc.h` abort on
  OOM. No arenas. Build strings with `xasprintf`, or `snprintf` bounded by the space actually left.
- Use kernel-style goto cleanup for multi-resource functions, with labels in reverse
  acquisition order.
- Always release owned resources on success and all early exits: `json_decref` jansson roots,
  `curl_easy_cleanup` handles, `free` buffers, etc.
- Avoid non-portable kernel idioms: no `likely()`/`unlikely()`, `BUG_ON`, `ERR_PTR`, or
  `kmalloc`. Use `<stdint.h>` types and plain negative-int returns plus `errno`.
- Markdown is hard-wrapped around 100 columns, same as code.
- The user docs listed in `scripts/md2man.py`'s `PAGES` also ship as man pages, so write them for a
  reader without the repository: no repo-relative paths, links only to other rendered docs. The
  build fails on Markdown outside the subset that script renders.
- Write user docs about what the user sees and does, in the user's terms rather than the code's;
  mechanics belong in code comments. Where order or effect matters to the user, state it exactly.
- Before changing code in any language, read [`docs/code-style.md`](docs/code-style.md) and apply
  its general naming, structure, and comment principles using that language's conventions.

## Changelog

Record notable user-facing changes in `CHANGELOG.md` under `[Unreleased]` as part of the change
itself, following the file's Keep a Changelog format. Entries are release notes: a line or two on
what changed for the user and why it matters, without implementation detail.

## Git conventions

Do not create commits or perform any other git history manipulation unless the user explicitly
prompts for it. This includes commands such as `git commit`, `git commit --amend`, `git rebase`,
`git reset`, `git cherry-pick`, and `git merge`.

Do not switch or create branches and do not push anything to remote, unless explicitly prompted.

Commit messages follow these patterns:
- For the subject line, use sentence case with a present-tense verb (e.g., "Add", "Fix").
  Subject line does not end with a period.
- Prefer adding a brief explanatory body after the subject line. Describe why the change was made
  and summarize what changed, while keeping it concise. Explanatory body is free-form.
- For non-trivial commits, write the commit message to a temporary file first to check formatting
  before committing. Aim for approximately 80-90 columns in commit message prose.

## Dependencies

Dependencies are declared in `meson.build`. Keep the footprint small; before adding one, read
[`docs/philosophy.md`](docs/philosophy.md#small-dependency-footprint). Every new dependency must be
in Debian main and either ship with macOS or be available via a single `brew install`. Do not add
GPL libraries. Tools that only `make lint` runs may come from Debian testing rather than stable,
provided `make lint` skips them with a warning where they are missing.
