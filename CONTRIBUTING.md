# Contributing

If hax works for you, the most helpful thing you can do is tell someone who might find it useful.
Next is reporting a problem you've actually encountered. Straightforward bug fixes and small,
focused improvements are welcome too. If you run into a provider quirk, please report what went
wrong. Testing against the real service is especially helpful.

## Report a problem or propose a change

Search open and closed issues and PRs first. For a bug, describe what you ran, what happened, and
what you expected. Include the hax version and, if relevant, the provider and model. A short repro
helps; if the problem is intermittent, mention when you've seen it. You don't need a diagnosis or
a patch for a report to be useful.

**Send a PR directly** for a straightforward fix or small improvement when the intended behavior is
clear and there's no design decision to settle.

**Ask first** for features, behavior changes, non-trivial fixes, or new providers. Describe the use
case in an issue and say if you'd like to implement it. Wait for a maintainer to agree that a PR
for that scope is welcome **before writing the patch**. An open issue or a confirmed bug is not
that agreement. Check the [project philosophy](docs/philosophy.md) for deliberate omissions. For a
new provider, explain what the [existing configuration](docs/providers.md) can't do or why shipping
support would benefit users more broadly.

Please keep ecosystem-specific packaging and development environments, such as Nix flakes,
downstream. A portability bug you find while packaging hax is still welcome here.

## Keep GitHub discussion human

Use coding agents if you like. Write and post issues, PR descriptions, comments, and review replies
yourself, in your own words. Translation, dictation, and proofreading are fine. Don't send an agent
to speak for you. Unattended or bulk submissions aren't accepted.

A model's research, design suggestion, or review finding can be useful as supporting material.
Lead with your own observation or question, name the model, and distinguish what you've verified
from what it suggests. Quote a short excerpt or attach a longer note; the thread should make sense
without it. For example: “I can reproduce the hang with the command above. Model X suggested the
parser is waiting for another event; I haven't checked that part.”

## Send a change you can follow through on

Use [AGENTS.md](AGENTS.md) for build, test, and style conventions; the [README](README.md#from-source)
covers build dependencies. Before requesting review:

- Inspect the whole change yourself. Keep it focused and cover the behavior with a test, or explain
  why none applies. Run `make tests` and `make lint`.
- For allocation or lifetime changes, also run `BUILD_DIR=build-asan make tests`; for threading
  changes, run `BUILD_DIR=build-tsan make tests`. Manually check user-visible behavior where it
  applies. For provider changes, say which live service and model you tested, or what remains untested.
- In the PR, link the agreed scope (or explain the straightforward fix) and say how a reviewer can
  verify it. If models helped implement or independently review the patch, name them and their roles;
  if the tool doesn't expose the model, say so.

Open the PR when you consider it ready to merge. Please stay available to answer questions, make
revisions, and test them. If you can't continue, a short note is enough. We may close out-of-scope
or unverified changes without detailed review, or close a PR if requested revisions go unanswered.
You're welcome to return when you can follow up.

## Licensing

By submitting a change you affirm that you have the right to contribute it under the project's
[MIT license](LICENSE). You're responsible for the code you submit, regardless of who or what wrote it.
