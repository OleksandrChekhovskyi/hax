#!/usr/bin/env python3
"""Resuming a recorded conversation in the REPL: the replayed screen reads as the original run
showed it, without waiting for model metadata."""

from __future__ import annotations

import harness


def test_shows_recorded_limit() -> None:
    """The resumed stats line reads the context limit from the record, not the live setting."""
    script = """
        text Hello back.
        usage in=4000 out=1000
    """
    home, workdir = harness.make_home()
    record = {"HAX_NO_SESSION": "0"}
    proc = harness.spawn_hax(
        ["-p", "hi"], script, home, workdir, {**record, "HAX_CONTEXT_LIMIT": "50000"}
    )
    stdout, stderr = proc.communicate(timeout=30)
    harness.expect(
        proc.returncode == 0,
        "the recorded run exits 0",
        harness.spawned_result(proc, stdout, stderr, workdir),
    )

    resumed = harness.Terminal(
        script,
        ["--continue"],
        home=home,
        workdir=workdir,
        extra_env={**record, "HAX_CONTEXT_LIMIT": "90000"},
    )
    resumed.expect_screen(
        """
        ▌ hax › mock · mock-model
        ▌ ctrl-d quit · try /help

        ── resumed · ctrl-o for full history ──

        ▌ hi

        Hello back.

        {*} · 5k / 50k (10%)

        ❯
        """
    )


harness.main(globals())
