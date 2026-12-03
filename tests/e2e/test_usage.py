#!/usr/bin/env python3
"""--usage: which providers the report covers, and the exit status and stderr when it cannot
print one."""

from __future__ import annotations

import subprocess

import harness


def run_usage(*args: str, extra_env: dict[str, str] | None = None) -> harness.Result:
    """Run `hax --usage [args]` with HAX_PROVIDER=mock in the environment."""
    home, workdir = harness.make_home()
    proc = subprocess.run(
        [str(harness.hax_binary()), "--usage", *args],
        cwd=workdir,
        env=harness.mock_env(home, "", extra_env),
        stdin=subprocess.DEVNULL,
        capture_output=True,
        encoding="utf-8",
        timeout=30,
        check=False,
    )
    return harness.Result(proc, workdir)


def test_unnamed_provider_reports_every_provider() -> None:
    """Without --provider or --preset the report covers every provider, even with HAX_PROVIDER
    set; with no credentials for any of them, it fails naming the ones that report usage."""
    result = run_usage()
    harness.expect(result.returncode == 1, "exit status is 1", result)
    harness.expect(result.stdout == "", "nothing reaches stdout", result)
    harness.expect(
        "has credentials: codex, openrouter, opencode-go, deepseek" in result.stderr,
        "stderr names the providers that report usage",
        result,
    )


def test_named_provider_without_report() -> None:
    """--provider selects the one provider to report on, and one without a report fails."""
    result = run_usage("--provider=mock")
    harness.expect(result.returncode == 1, "exit status is 1", result)
    harness.expect(
        "--usage is not supported by the mock provider" in result.stderr,
        "stderr says the provider has no usage report",
        result,
    )


def test_subagent_at_depth_cap_reports() -> None:
    """A subagent at the recursion cap can still ask for a report, since it spawns nothing."""
    result = run_usage(extra_env={"HAX_SUBAGENT_DEPTH": "99"})
    harness.expect("depth limit" not in result.stderr, "the depth cap does not apply", result)
    harness.expect("has credentials: codex" in result.stderr, "the report runs as usual", result)


harness.main(globals())
