# Changelog

Notable user-facing changes, newest first. The format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/); versions follow
[Semantic Versioning](https://semver.org/). Each release's section becomes its GitHub release
notes (see [docs/releasing.md](docs/releasing.md)).

## [Unreleased]

### Added

- Terminals that show program status (OSC 7501) now see whether hax is working, waiting for you,
  done, or failed, and can mark the tab that needs you. The new `program_status` setting turns this
  off.
- `hax --usage` prints account usage without starting the REPL: for every provider with credentials
  that reports usage, or for the one `--provider` or `--preset` names. It exits nonzero when a
  report fails.
- `hax -p` accepts piped input alongside a prompt and adds it as context, as in
  `gh pr diff 123 | hax -p "any issues?"`.
- The stats line now shows tokens per second, measured from the first token to the end of the
  stream, excluding prefill. It appears alongside the existing stats: time elapsed, context
  usage, and cost.
- `hax --md [FILE]` prints Markdown formatted on a terminal, as the REPL does, and unchanged when
  piped, so tools can pass their Markdown output through it. Long documents open in your pager.
  `--md=always` formats piped output too, as for `less -R`.
- With llama.cpp, `/effort` offers the reasoning levels the model supports, such as Qwen4's `low`,
  `high`, and `xhigh`, and `none` to turn thinking off.
- `reasoning_format: chat-template` supports OpenAI-compatible servers, such as SGLang, that switch
  thinking through the model's chat template.

### Changed

- llama.cpp shows a split model by its name, without the `-00001-of-00002` shard suffix of its
  file name.
- An effort the model doesn't offer becomes the nearest level in the direction it leans (`xhigh`
  prefers `max` to `high`) and no longer falls to `none`, which turned reasoning off.
- The shorter default system prompt emphasizes focused, readable changes and reviews that lead
  with findings. It leaves the choice of checks to the task and your project's guidance.
- The `edit` tool can also make several replacements to one file in a call, applied in order and
  all or none. Models that made one edit per turn, GPT models especially, now change a file in
  fewer turns, and models that edited through Python scripts edit natively, so you see diffs.
- Prompt guidance favors separate tool calls over unrelated shell commands chained into one, so
  each step shows on its own in the conversation and is easier to follow and steer.
- The bell rings only when hax finishes or stops after the terminal window lost focus; in tmux,
  that needs `set -g focus-events on`. `notify: bel` rings every time, as before. The bell also
  replaces the desktop notification some terminals got before; `notify: osc9` brings that back, now
  with a preview of the answer.
- `hax -c` and `--resume` show the conversation right away instead of pausing while the model's
  details are fetched. The stats line under the resumed conversation shows the context limit it
  was recorded with. Where none was recorded, as in conversations from earlier versions, it shows
  the limit known at that moment, which can differ from the one shown originally.
- `hax -p` prints its banner as soon as it starts instead of after the model's details are
  fetched, so a program running hax in the background sees the session id right away. SIGUSR1
  and SIGINT work from then on.
- `/session`, and a message sent right after resuming or switching models, show a spinner while
  they wait for the model's details. Esc cancels the wait, as in `/model`, and an unsent message
  returns to the editor.
- The `bash` and `read` tools keep up to 4 KiB of each output line instead of 500 bytes, so the
  model sees whole paragraphs of Markdown written one paragraph per line, including answers from
  `hax -p` run as a subagent. Minified files and other very long lines are still cut short.
- `hax -p` shows its answer as formatted Markdown when stdout is a terminal, as the REPL does.
  Piped or redirected output stays unformatted, and the `markdown` setting turns formatting off.
- `hax -p` prints the session id on its own line below the banner, so the banner no longer wraps
  on common terminal widths with long model names.
- Markdown dividers (`---`) show as a short dim rule, which is easier to spot than the dots before.
- Long Markdown headings wrap at word boundaries like the rest of the text, and a heading always
  has a blank line above it.
- Markdown links dim their brackets, `<url>` shows just the URL, and a link whose text names a
  file shows as a `path:line` reference. URLs are terminal hyperlinks, so one the terminal wraps
  still opens in full.
- Markdown quotes dim their `>` markers, and a long quoted line wraps under its text rather than
  back to the line start.

### Fixed

- Shift-Enter inserts a newline in more terminals, such as foot and Rex, where it used to do
  nothing.
- Markdown rendering handles backslash escapes and a few emphasis quirks that garbled text.
- Long Markdown links can wrap between the label and URL, including in tables. Long URLs and
  code spans can use extra terminal space, but start a new line if little room remains before
  `display_width`.
- A Markdown table too wide for the terminal no longer shows a bare colon for an empty header cell
  or a line for an empty value.
- A single Esc cancels a wait such as fetching models, usage, or model details, or a Codex
  login step. It took two presses, and the first showed nothing.
- Esc takes effect immediately on a response that has not started streaming, instead of after up
  to a second, and hax no longer takes up to a second to exit while model details or the model
  catalog are still being fetched.
- On `codex`, `openai`, and the OpenCode providers, recent GPT models cache the system prompt
  instead of reading it in full every turn, so turns cost less and use less of a subscription's
  limits. A custom Responses provider in front of OpenAI can opt in with `system_message`.
- Cost estimates for OpenAI models include the higher price of prompt-cache writes.
- An error Codex reports in the middle of a reply, such as an overloaded server, shows the server's
  message instead of a bare "provider error".
- `/usage` on `opencode-go` says when the API key has no Go subscription, instead of a generic
  fetch failure.
- Compaction recovers when a reply fills the context window, as on a local server with a small
  context, instead of failing with "response incomplete: length".

## [0.7.0] - 2026-11-12

### Added

- Man pages for offline reference: `man hax` for usage, plus `hax-config(5)`, `hax-sessions(5)`,
  and `hax-providers(7)`. Packages and source builds install them; the prebuilt binaries do not.

### Changed

- A persistent, live-updating area below the conversation keeps the spinner, elapsed time, and
  status visible while hax works, even as answers stream and tools run. Pause requests show up
  immediately, and activity labels change without flickering.
- Compaction can now recover conversations that already exceed the context limit. Both `/compact`
  and automatic compaction can summarize a shortened copy, sacrificing older detail first when
  the full conversation will not fit. With automatic compaction enabled, hax tries to recover from
  context-overflow errors and continue, even when the server's context size is unknown.
- Automatic compaction accounts for new tool output and your next message, and leaves room for
  the summary on small context windows. It runs only when the conversation continues, avoiding
  unnecessary summaries after a finished reply. Repeated failures suspend automatic compaction
  instead of retrying indefinitely; one-shot runs now report failures on stderr.
- Esc lets a compaction whose summary has started finish before pausing; a second Esc cancels it.
  If compaction ran for a message you just sent, pausing returns that message to the prompt unsent.
  In one-shot mode, SIGUSR1 likewise lets compaction finish, or pauses immediately if the model
  has not started answering.
- Prompt polish: slash-command hints wait until you pause typing, pasted or edited prompts no
  longer leave empty rows from surrounding whitespace, and quitting removes the empty prompt.
  Prompt indentation is preserved; whitespace-only input is treated as empty.
- `/provider` and its completion offer `openai-compatible` and `anthropic-compatible` only once
  their base URL is configured.
- Subagent guidance now always explains `--preset <name>`, so the model need not discover how to
  use a preset you request by name, even when none of your presets has a description.
- The llama.cpp provider now defaults to port 9931, matching `llama-server` since v0.7.0.
  For an older server, set `HAX_LLAMACPP_PORT=8080` or `providers.llamacpp.port`.

## [0.6.1] - 2026-10-15

### Added

- Releases now include a prebuilt macOS binary for Apple Silicon. It needs only libraries that
  ship with macOS, so it runs without Homebrew.

### Changed

- The prebuilt Linux binaries are a quarter of their former size, about 2 MB, by bundling a
  libcurl built with only what hax needs.

### Fixed

- OpenAI and Codex models no longer have to fill in every optional tool parameter. GPT-6 models
  could hang or run unrequested commands, and had to set a bash timeout on every call, often far
  above the two-minute default after which long commands move to the background.
- The prebuilt Linux binaries connect over HTTPS on openSUSE and other distributions that keep
  their CA bundle somewhere other than `/etc/ssl/certs/ca-certificates.crt`, instead of failing
  every request with "Problem with the SSL CA cert".

## [0.6.0] - 2026-10-09

### Added

- DeepSeek provider (`deepseek`): set `DEEPSEEK_API_KEY`; `/usage` shows the account balance. See
  [docs/providers.md](docs/providers.md#deepseek) for pricing and privacy caveats.
- Shell-like Tab completion for `/` commands and their arguments, including model ids and config
  keys and values. Press Tab again to list matches; a dim hint shows the next argument.
- `/provider <id>`, `/model <id>`, and `/effort <level>` switch directly without a picker.
  `/model <id>` also works when the provider cannot list models; `/provider <id>` uses its default
  model, or leaves it unset until you choose one.
- Preset shorthand: `hax review` means `hax --preset review`; it also works with `-p`.
- Built-in pickers support Ctrl-J/Ctrl-K to move the selection and Ctrl-W or Alt-Backspace to
  delete a query word, matching fzf.
- `reasoning_required` provider setting for Chat Completions proxies that require a reasoning
  field even when empty; `auto` follows the model catalog.

### Changed

- One-shot runs are now unlimited by default, rather than stopping after 100 model round-trips.
  `max_turns` defaults to `0` in both modes; `auto` is no longer accepted. Set a positive number
  to keep a limit.
- Custom providers must now set `catalog_id` explicitly (for example `"catalog_id": "groq"`)
  to retain models.dev pricing and context metadata. Local servers and proxies without one never
  trigger a catalog download. See [docs/providers.md](docs/providers.md#custom-providers).
- `HAX_REASONING_ROUNDTRIP` is renamed `HAX_OPENAI_REASONING_ROUNDTRIP` for consistency with the
  other `openai-compatible` environment variables; the old name is no longer read.
- `/session` totals survive resume and include undone user turns and retried requests. The report
  shows tokens per model, undone turns, and inherited fork context separately from the fork's own
  usage. Resume also restores the last user turn's stats line.
- Session files are append-only: `/undo` records the cut instead of truncating the file. Scripts
  reading sessions should handle the new records described in [docs/sessions.md](docs/sessions.md).
- Prompt history (Up, Ctrl-R) is now scoped to the working directory, beside its session files.
  The old global `~/.local/state/hax/history` is no longer read; prompts from other projects no
  longer appear in recall.
- Chat Completions providers replay reasoning by default in the field the server streamed,
  preserving thinking models' earlier reasoning on custom and local servers, including Ollama.
  `reasoning_roundtrip` accepts `auto`, `off`, or a field name; `on` now means `auto`, not always
  `reasoning_content`.
- `/model` and `/effort` briefly wait for catalog refreshes to show pricing and context metadata
  on a cold cache. Model listings and catalog downloads now use compression.
- The "enter to continue" hint appears inside the prompt after a pause or interruption;
  continuing no longer leaves an empty prompt row.
- Tool headers wrap long arguments instead of dropping them. Collapsed rows preserve suffixes
  such as line ranges and identify `task_wait` targets on resume.
- Collapsed bash previews cover read-only git commands (`log`, `show`, `diff`, `status`, `blame`)
  and tolerate separators such as `echo ---` between searches.
- Model guidance favors native tools for ordinary file operations and reserves backgrounding for
  useful concurrent work rather than an immediate wait.

### Fixed

- DeepSeek models on OpenCode Go and Zen no longer fail mid-task with missing `reasoning_content`.
  Models whose catalog entry names a reasoning field now receive it even when empty.
- Multi-line YAML skill descriptions, including `>` and `|` block scalars, are read in full
  instead of being dropped or cut off.
- Background task completion notes distinguish "output pending" from "nothing to collect";
  `task_wait` on a collected task returns its final status instead of `no such task`.
- Quitting or switching conversations no longer adds a shutdown delay for each running background
  task. Fast turns no longer wait half a second for the keep-awake helper, and bash commands
  cancelled just after launch respond to SIGTERM without waiting for SIGKILL.
- Credential updates preserve `auth.json` symlinks and no longer lose concurrent changes made
  through different links to the same file.
- Theme colors are more legible, especially quiet text in `light` and the `rose` tint in `dark`.

## [0.5.0] - 2026-09-04

### Added

- `hax --json` (implies `-p`) streams new conversation records as JSONL, followed by a `result`
  record with the outcome, final text, cost, and session id. Plain `-p` output is unchanged, and
  the session-file schema is now a supported read surface. See [docs/sessions.md](docs/sessions.md).
- A resumed one-shot run no longer requires a prompt: `hax --resume=ID -p` (or `--json`)
  continues from where the conversation stopped.
- Codex `/login` now offers a local-browser OAuth flow for organizations that block device login;
  the device flow remains available for ssh sessions. See [docs/providers.md](docs/providers.md#codex).
- Provider blocks accept `metadata_api` to select the `/models` protocol independently of the
  request protocol. All user-facing providers now also honor per-provider `sort_models` and
  `catalog_id` settings. See [docs/providers.md](docs/providers.md#custom-providers).
- `extra_headers` can override or remove provider defaults and interpolate the stable
  `{session_id}` for gateways that route or cache by conversation. See
  [docs/providers.md](docs/providers.md#request-passthrough).

### Changed

- Anthropic-protocol models on OpenCode Zen/Go and `anthropic-compatible` endpoints now use prompt
  caching and choose adaptive or budget thinking from model metadata, as first-party Anthropic now
  does. `thinking_mode` adds `auto` (the default) and `prefer-adaptive`.
- One-shot runs stop cleanly on signals: SIGINT or SIGTERM interrupts the run with status 130,
  while SIGUSR1 pauses at the next turn boundary. Completed work remains resumable, `--json`
  emits a final result when possible, and a second signal still kills immediately. See
  [docs/usage.md](docs/usage.md#cli-modes).
- `max_turns` now bounds one-shot runs as well as interactive turns. Its default is `auto`:
  unlimited interactively and 100 in one-shot mode.
- Token counts and their `k`/`m` config suffixes now use decimal units; byte sizes remain
  1024-based. For example, `context_limit: "272k"` means 272000 tokens.
- `catalog.models` overrides now take precedence over live provider metadata and may be scoped by
  runtime provider id. This allows codex context overrides without changing OpenAI metadata; the
  model picker shows both the served window and its reported ceiling. See
  [docs/providers.md](docs/providers.md#codex).
- Skill discovery now searches `.agents/skills` from the current directory to the repository root,
  then `~/.config/hax/skills` and `~/.agents/skills`; the nearest same-named skill wins. See
  [docs/usage.md](docs/usage.md#project-instructions-and-context).
- Provider routing and prompt-cache keys now remain stable for a conversation across restarts.
  OpenRouter sends this id as `x-session-id`, and `/new` starts with a fresh id.
- The first-party `openai`, `anthropic`, and `openrouter` providers pin their protocol along
  with their endpoint: `providers.<id>.api` now warns instead of switching the wire. Use
  `model_apis` for per-model protocols, or a custom provider.
- The `providers.openrouter.title` and `providers.openrouter.referer` settings and their
  `HAX_OPENROUTER_*` aliases are gone; override or remove the attribution headers through
  `providers.openrouter.extra_headers`. See [docs/providers.md](docs/providers.md#openrouter).

### Fixed

- OpenCode Zen and Go now send the required `x-opencode-session` header; requests without it may
  fail starting 2026-09-06.
- Chat Completions streams now retry upstream failures signaled through `error` or `network_error`
  finish reasons and report an error after retries, instead of returning an empty success.
- Interactively resumed interrupted conversations now show the resume hint and accept empty Enter
  to continue.
- OpenCode Go usage-window limits now surface immediately instead of triggering futile retries.
- The retry indicator shows the active attempt after backoff instead of remaining at
  "retrying in 1s" while the request is in flight.

## [0.4.0] - 2026-08-22

### Added

- OpenCode Zen and Go providers (`opencode-zen`, `opencode-go`): set `OPENCODE_API_KEY`, choose a
  model, and hax selects the API it needs. `/usage` shows OpenCode Go's subscription limits. See
  [docs/providers.md](docs/providers.md#opencode-zen-and-go).
- `/login` signs in to ChatGPT for the codex provider and keeps the token refreshed, so the codex
  CLI is no longer required. Existing codex CLI credentials remain a read-only fallback. See
  [docs/providers.md](docs/providers.md#codex).
- llama.cpp multi-model router support: `/model` shows the server catalog and load state, selecting
  an idle model warms it in the background, and hax never loads a model you did not select.
- Custom gateways can route different models through their required APIs. Provider blocks also
  accept `extra_body` and `extra_headers` for documented gateway features such as routing rules,
  service tiers, and additional credentials. See
  [docs/providers.md](docs/providers.md#custom-providers).
- The transcript records the provider, model, and reasoning effort used for each turn, plus a
  different model or OpenRouter endpoint reported by the response.
- FreeBSD and OpenBSD can now build from source, and Arch Linux users can install the `hax` AUR
  package. Stable releases update both the AUR package and Homebrew tap automatically.

### Changed

- **Breaking:** provider settings now belong to `providers.<id>` blocks and no longer leak between
  endpoints. Several keys and environment variables changed scope; users with advanced provider
  configuration should revisit [docs/providers.md](docs/providers.md) and
  [docs/configuration.md](docs/configuration.md#provider-settings). llama.cpp settings now live under
  the dot-free `providers.llamacpp` config block; the user-facing `llama.cpp` selection remains
  accepted. Auto-selection tries the built-in providers before compatible and custom providers.
- `/model` now uses a version-aware order by default: model families stay together and newer
  versions appear first. Set `sort_models` to `off` to preserve server order.
- Only presets with a `description` are offered to the model as subagent roles. Favorite-only
  presets remain user shortcuts instead of inviting unrequested delegation based on a name alone.
- `/provider` shows human-readable display names while keeping the selectable id visible. Unknown
  or inapplicable provider settings now warn instead of being silently ignored, and `/config` keeps
  provider settings out of its general picker.
- Reasoning effort now applies to Anthropic-compatible models on custom gateways unless an explicit
  `thinking_mode` overrides it.
- Config updates made by hax preserve JSON numbers and booleans instead of rewriting them as
  strings.

### Fixed

- Interrupted and failed responses no longer carry unfinished reasoning into the next request. An
  interrupt before any answer text or tool call leaves the conversation unchanged, while a stream
  that ends unexpectedly is retried automatically from a clean attempt.
- Reasoning now continues correctly across turns for affected Kimi, GLM, DeepSeek, and MiniMax
  models on OpenCode, and OpenAI, Gemini, Kimi, and MiniMax models on OpenRouter.
- Completed tool calls whose arguments arrive all at once, including Grok on OpenCode Go, no longer
  run with empty arguments.
- Markdown headings, multi-part reasoning summaries, wrapped styling, and consecutive reasoning
  blocks render consistently in both the live and history views.
- Transcript, history, editor, and file-picker views preserve non-ASCII text and no longer expose
  terminal escape sequences when used with a plain pager or without a configured locale.
- HTTP traces redact credentials found in request and error bodies, including values loaded from
  environment variables for provider headers.
- Keyless custom providers with a configured URL are selectable even when they do not expose a
  model-list endpoint.
- Custom prompt caching defaults to the same 1h TTL as built-in providers; invalid `cache_ttl`
  values now warn and fall back safely.
- Release-tarball builds no longer pick up the version of an unrelated enclosing Git repository.

## [0.3.0] - 2026-08-12

### Added

- Installable via the `oleksandrchekhovskyi/hax` Homebrew tap. Each stable release points the
  formula at the published source tarball automatically.
- `make install` and `make symlink` complete the from-source flow. `scripts/install_deps.sh`
  now defaults to the full desktop set (build deps plus `fzf`), takes `ci` for the bare set, and
  supports Fedora/RHEL and openSUSE.
- `/session` shows the resolved context window before any request has reported usage
  (`? / 256k`), so the limit is visible up front.

### Changed

- The `task_kill` tool is merged into `task_wait`: a `kill` argument stops the background task
  and returns its final output in the same call — immediately, or after `timeout_seconds` to
  give the task a last window to finish on its own. Stopping a task and collecting its output
  no longer takes two model round trips.
- Compiled-in default model names are gone. Defaults now come only from live state (llama.cpp
  server discovery, or the model Codex mirrors from `~/.codex/config.toml`), so shipped
  binaries no longer park first-time users on a stale or expensive tier. Without a default,
  pick one with `/model` or `--model`.
- An unset `$VISUAL`/`$EDITOR` falls back to the first of `editor`/`nano`/`vim`/`vi` on
  `PATH`, and an unset `$PAGER` to `less -R` or `more`, instead of assuming `vi` and `less`.
  A configured value that does not resolve is reported as an error rather than failing at
  spawn.
- `--help` wraps at the terminal width the same way `/help` does, so it no longer overflows
  narrow terminals.

### Fixed

- `/new` and `/resume` now stop running background tasks and record each task's final state in
  the conversation being left, as quitting always did. Completed work no longer announces
  itself into a conversation that never started it, and task ids restart at `t1` with each
  fresh conversation.
- The parked "working..." spinner no longer blinks off and on around every silent tool call
  (reads, quiet bash). Erase, cluster text, and repark now land as one frame.

## [0.2.0] - 2026-08-08

### Added

- Releases now include fully static Linux binaries for x86_64 and aarch64 with a `SHA256SUMS`
  file. Each tarball contains the binary as `hax`, ready to extract into `PATH`; it runs on any
  distribution with no dependencies.
- The system TLS certificate store is located automatically (override with the standard
  `CURL_CA_BUNDLE`, `SSL_CERT_FILE`, or `SSL_CERT_DIR` environment variable), so HTTPS works
  even when the binary was built for a different distribution. Certificate errors on systems
  with no CA store now say how to fix them.

### Changed

- Unified diffs for write/edit results are computed by an in-tree diff implementation instead
  of shelling out to `diff`, so `diffutils` is no longer a runtime dependency and the write and
  edit tools work on minimal systems where `diff` is absent.

## [0.1.0] - 2026-08-07

Initial public release.
