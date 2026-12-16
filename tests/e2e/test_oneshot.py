#!/usr/bin/env python3
"""One-shot mode (-p): stdout and stderr, the exit status, and resuming an interrupted run."""

from __future__ import annotations

import json
import os
import re
import select
import signal
import subprocess
import time
from pathlib import Path
from typing import Any, NamedTuple

import harness

# The mock provider defaults to an unrecorded session; a session id and resuming need the file.
RECORD = {"HAX_NO_SESSION": "0"}

# A listed model that supports only these efforts, narrowing what hax resolves at startup.
NARROWING_MODEL = {
    "id": "m",
    "type": "model",
    "capabilities": {"effort": {"low": {"supported": True}, "high": {"supported": True}}},
}


def test_text_and_banner() -> None:
    """The scripted assistant text reaches stdout and the start banner, on stderr, names the model
    and session."""
    result = harness.run_oneshot(
        "hi",
        """
        text Hello from mock
        end-turn
        """,
        extra_env=RECORD,
    )
    harness.expect(result.returncode == 0, "exit status is 0", result)
    harness.expect("Hello from mock" in result.stdout, "scripted text reaches stdout", result)

    banner, session_line, separator = result.stderr.splitlines()[:3]
    harness.expect("mock-model" in banner, "start banner names the model on stderr", result)
    # Announced before the run, so a run killed outright is still resumable. The id has a line of
    # its own, keeping the first one short enough for common terminal widths.
    harness.expect(
        re.fullmatch(r"session [0-9a-f-]{36}", session_line) is not None,
        "the session id follows on its own line",
        result,
    )
    harness.expect(separator == "", "a blank line ends the banner", result)


def run_on_dumb_terminal(args: list[str], mock_script: str) -> tuple[int, str]:
    """Run hax with stdout on a pseudo-terminal whose TERM is dumb, returning its exit status and
    what it printed there. tmux sets its own TERM in a pane, so this cannot use harness.Terminal."""
    home, workdir = harness.make_home()
    controller, terminal = os.openpty()
    proc = subprocess.Popen(
        [str(harness.hax_binary()), *args],
        cwd=workdir,
        env=harness.mock_env(home, mock_script, {"TERM": "dumb"}),
        stdin=subprocess.DEVNULL,
        stdout=terminal,
        stderr=subprocess.DEVNULL,
    )
    os.close(terminal)
    output = bytearray()
    deadline = time.monotonic() + 20
    try:
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0 or not select.select([controller], [], [], remaining)[0]:
                proc.kill()
                proc.wait()
                harness.expect(False, "hax closes the terminal within the deadline")
            try:
                chunk = os.read(controller, 4096)
            except OSError:  # Linux reports EIO, rather than EOF, once the last writer closes
                break
            if not chunk:
                break
            output += chunk
    finally:
        os.close(controller)
    status = proc.wait(timeout=20)
    # The terminal's output processing turns each newline into CRLF.
    return status, output.decode().replace("\r\n", "\n")


def test_markdown_renders_only_on_a_terminal() -> None:
    """On a terminal the answer shows as rendered Markdown, wrapped to the display width without
    losing text where the terminal draws an emoji wider than expected or the model's text carries
    its own escape sequences, which are dropped. A pipe gets the model's text unformatted, for
    scripts to consume, and so does a dumb terminal."""
    family = "\U0001f468\u200d\U0001f469\u200d\U0001f467\u200d\U0001f466"
    answer = (
        "## Summary\n\nThe **cap** keeps `whole` paragraphs that run past a single line.\n\n"
        f"1234567890 1234567890 12345678 {family} ok\n\n"
        "1234567890 1234567890 \x1b[31m12345\x1b[0m 1234567\n\n"
        "- item\n\n```\nraw *text*\n```\n"
    )
    script = "text " + answer.replace("\n", "\\n") + "\nend-turn\n"
    term = harness.Terminal(script, args=["-p", "go"], size=(40, 24))
    harness.expect(term.wait_exit() == 0, "the terminal run exits 0")
    term.expect_screen(
        """
        hax: mock · mock-model

        Summary

        The cap keeps whole paragraphs that run
        past a single line.

        1234567890 1234567890 12345678
        {*} ok

        1234567890 1234567890 12345 1234567

        • item

        raw *text*
        """
    )

    result = harness.run_oneshot("go", script)
    harness.expect(result.stdout == answer, "piped stdout is the answer as written", result)

    status, printed = run_on_dumb_terminal(["-p", "go"], script)
    harness.expect(status == 0, "the dumb-terminal run exits 0")
    harness.expect(printed == answer, f"a dumb terminal gets the answer as written: {printed!r}")


def test_banner_precedes_model_metadata() -> None:
    """The start banner reaches stderr while the model's metadata is still being fetched, with the
    effort known at startup. Metadata that narrows it is announced before the request, and --json
    holds its session record until then, so the record names the effort actually sent."""
    home, workdir = harness.make_home()
    with harness.ModelListing(NARROWING_MODEL) as listing:
        env = {**listing.env, "HAX_EFFORT": "xhigh"}
        proc = harness.spawn_hax(["-p", "go"], "", home, workdir, extra_env=env)
        assert proc.stderr is not None
        banner = proc.stderr.readline()
        session_line = proc.stderr.readline()
        listings_before_banner = listing.listings_served
        sessions_before_metadata = list(home.rglob("*.jsonl"))
        listing.release.set()
        out, err = proc.communicate(timeout=20)
        result = harness.spawned_result(proc, out, banner + session_line + err, workdir)
        harness.expect(listings_before_banner == 0, "the banner precedes the model listing", result)
        harness.expect(
            session_line.startswith("session "),
            "the session id precedes the model listing",
            result,
        )
        harness.expect(
            not sessions_before_metadata, "the session file waits for the first request", result
        )
        harness.expect(banner.endswith(" · m · xhigh\n"), "the banner names startup effort", result)
        harness.expect(
            "hax: effort xhigh → high\n" in err, "the narrowed effort is announced", result
        )
        harness.expect(listing.messages_requests == 1, "the request follows the metadata", result)

        proc = harness.spawn_hax(["-p", "--json", "go"], "", home, workdir, extra_env=env)
        out, err = proc.communicate(timeout=20)
    result = harness.spawned_result(proc, out, err, workdir)
    session = json.loads(out.splitlines()[0])
    harness.expect(
        session.get("effort") == "high", "the session record names the sent effort", result
    )


class _SignalledRun(NamedTuple):
    result: harness.Result
    home: Path
    messages_requests: int
    exit_s: float  # from the signal to the run's exit


def _signal_after_banner(
    signum: int,
    model: dict[str, Any],
    extra_env: dict[str, str] | None = None,
    hold_until_exit: bool = False,
) -> _SignalledRun:
    """Run `hax -p go` against a held listing of `model` and send `signum` once the banner
    appears, while the run waits for the model's metadata. The listing is released right after
    the signal, or only once the run exits with `hold_until_exit`."""
    home, workdir = harness.make_home()
    with harness.ModelListing(model) as listing:
        env = {**listing.env, **(extra_env or {})}
        proc = harness.spawn_hax(["-p", "go"], "", home, workdir, extra_env=env)
        assert proc.stderr is not None
        banner = proc.stderr.readline()
        signalled = time.monotonic()
        proc.send_signal(signum)
        if not hold_until_exit:
            listing.release.set()
        out, err = proc.communicate(timeout=10)
        exit_s = time.monotonic() - signalled
        result = harness.spawned_result(proc, out, banner + err, workdir)
        return _SignalledRun(result, home, listing.messages_requests, exit_s)


def test_startup_pause_records_prompt() -> None:
    """SIGUSR1 during the model metadata wait lets the metadata settle, then stops the run before
    its first request, with the prompt and the settled effort recorded so a promptless --resume
    sends the prompt as the uninterrupted run would have."""
    run = _signal_after_banner(signal.SIGUSR1, NARROWING_MODEL, {"HAX_EFFORT": "xhigh"})
    result, messages_requests, home = run.result, run.messages_requests, run.home
    harness.expect(result.returncode == 1, "a pause exits 1", result)
    harness.expect("hax: paused" in result.stderr, "the pause is reported", result)
    harness.expect(messages_requests == 0, "no request reaches the provider", result)
    harness.expect("resume with: hax --resume=" in result.stderr, "the run is resumable", result)
    sessions = list(home.rglob("*.jsonl"))
    session = sessions[0].read_text() if len(sessions) == 1 else ""
    harness.expect('"text":"go"' in session, "the session records the prompt", result)
    harness.expect('"effort":"high"' in session, "the session records the settled effort", result)
    harness.expect('"xhigh"' not in session, "the startup effort is not recorded", result)


def test_startup_interrupt_discards_prompt() -> None:
    """SIGINT during the model metadata wait ends the wait and the run gracefully, keeping
    nothing of the unsent prompt."""
    run = _signal_after_banner(signal.SIGINT, {"id": "m", "type": "model"}, hold_until_exit=True)
    result = run.result
    harness.expect(result.returncode == 130, "an interrupt exits 130", result)
    harness.expect("hax: interrupted" in result.stderr, "the interrupt is reported", result)
    # Inside the probe's own 5-second timeout, which would end an uninterruptible wait.
    harness.expect(run.exit_s < 3.5, "the interrupt ends the metadata wait", result)
    harness.expect(run.messages_requests == 0, "no request reaches the provider", result)
    harness.expect(not list(run.home.rglob("*.jsonl")), "no session file is left", result)


def test_tool_runs_in_workdir() -> None:
    """A scripted bash tool call executes in the scratch working directory."""
    result = harness.run_oneshot(
        "go",
        """
        text Running a command
        tool bash {"command":"echo marker42 > out.txt"}
        end-turn

        text Tool finished.
        end-turn
        """,
    )
    harness.expect(result.returncode == 0, "exit status is 0", result)

    out_file = result.workdir / "out.txt"
    harness.expect(out_file.exists(), "bash tool call created out.txt", result)
    harness.expect(out_file.read_text() == "marker42\n", "out.txt has the scripted content", result)
    harness.expect("Tool finished." in result.stdout, "final assistant text reaches stdout", result)


def test_failed_compaction_is_reported() -> None:
    """An automatic compaction that fails is reported on stderr, and the run goes on with the
    full context."""
    result = harness.run_oneshot(
        "go",
        """
        tool bash {"command":"true"}
        usage in=900 out=50
        end-turn

        end-turn

        text Finished anyway.
        end-turn
        """,
        extra_env={"HAX_CONTEXT_LIMIT": "1000"},
    )
    harness.expect(result.returncode == 0, "exit status is 0", result)
    harness.expect(
        "hax: compaction produced no summary" in result.stderr,
        "the failed compaction is reported on stderr",
        result,
    )
    harness.expect("Finished anyway." in result.stdout, "the run continues to its answer", result)


def test_rejected_request_is_compacted_and_retried() -> None:
    """A request rejected as too large is compacted and sent again, and the answer reaches stdout
    without an error."""
    result = harness.run_oneshot(
        "count",
        """
        tool bash {"command":"seq 1 4000"}
        end-turn

        # Requests over the limit, such as the one carrying the tool output, fail and replay this
        # turn; the summary request, its output clipped, fits and gets the summary.
        overflow limit=3000
        text ## Goal\\n- count
        end-turn

        # The retry over the seed.
        text Counted.
        end-turn
        """,
    )
    harness.expect(result.returncode == 0, "exit status is 0", result)
    harness.expect("[compacted context]" in result.stderr, "the compaction is noted", result)
    harness.expect("error" not in result.stderr, "the rejection is not reported", result)
    harness.expect(result.stdout == "Counted.\n", "the retried request answers", result)


def test_json_stream() -> None:
    """--json turns stdout into a JSONL stream: a session record, conversation records in
    session-file schema, and a terminal result record."""
    result = harness.run_oneshot(
        "go",
        """
        text Running a command
        tool bash {"command":"echo marker42 > out.txt"}
        end-turn

        text Tool finished.
        end-turn
        """,
        extra_args=["--json"],
    )
    harness.expect(result.returncode == 0, "exit status is 0", result)

    lines = result.stdout.splitlines()
    harness.expect(len(lines) >= 3, "stream has session, item, and result records", result)
    records = []
    for line in lines:
        try:
            records.append(json.loads(line))
        except json.JSONDecodeError:
            harness.expect(False, f"stdout line is not JSON: {line!r}", result)

    session = records[0]
    harness.expect(session.get("type") == "session", "stream opens with a session record", result)
    harness.expect(session.get("model") == "mock-model", "session record names the model", result)

    kinds = [record.get("kind") for record in records]
    harness.expect("user" in kinds, "the prompt appears as a user record", result)
    tool_calls = [r for r in records if r.get("kind") == "tool_call"]
    harness.expect(
        any(r.get("tool_name") == "bash" for r in tool_calls),
        "the scripted bash call appears as a tool_call record",
        result,
    )
    harness.expect("tool_result" in kinds, "the tool result is streamed", result)
    harness.expect("turn_usage" in kinds, "per-turn usage records are streamed", result)

    final = records[-1]
    harness.expect(final.get("type") == "result", "stream closes with a result record", result)
    harness.expect(final.get("outcome") == "complete", "result reports completion", result)
    harness.expect(final.get("text") == "Tool finished.", "result carries the final text", result)
    harness.expect(final.get("turns") == 2, "result counts both model round-trips", result)

    out_file = result.workdir / "out.txt"
    harness.expect(out_file.exists(), "the tool call still executed", result)
    harness.expect(result.stderr == "", "no banner or stats duplicate the stream on stderr", result)


def test_sigint_then_resume() -> None:
    """SIGINT interrupts a run gracefully: the in-flight stream is cancelled, partial output is kept
    and marked in the recorded session, the --json stream still closes with a result record, and
    the exit status is 130. A promptless --resume then speaks for the user and completes."""
    script = """
        text Partial answer before the interrupt.
        delay 30000
        text Never delivered
        end-turn
    """
    home, workdir = harness.make_home()
    proc = harness.spawn_hax(["--json", "go"], script, home, workdir, extra_env=RECORD)

    assert proc.stdout is not None
    lines = []
    for line in proc.stdout:
        lines.append(line)
        if json.loads(line).get("kind") == "user":
            break
    # The user record precedes the provider call; the script streams its first sentence immediately
    # and then stalls for seconds, so this lands mid-stream.
    time.sleep(0.5)
    proc.send_signal(signal.SIGINT)
    out, err = proc.communicate(timeout=20)
    result = harness.spawned_result(proc, "".join(lines) + out, err, workdir)

    harness.expect(result.returncode == 130, "a graceful interrupt exits 130", result)
    records = [json.loads(line) for line in result.stdout.splitlines()]
    # Announced before the run, so a killed one is resumable without reaching a result record.
    harness.expect(bool(records[0].get("id")), "the opening session record carries the id", result)
    final = records[-1]
    harness.expect(final.get("type") == "result", "the stream still closes with a result", result)
    harness.expect(
        final.get("outcome") == "interrupted", "the result reports the interrupt", result
    )
    harness.expect(
        any(
            record.get("kind") == "assistant"
            and record.get("origin") == "interrupted"
            and "Partial answer" in record.get("text", "")
            for record in records
        ),
        "partial text is kept and marked interrupted",
        result,
    )
    session_id = final.get("session_id")
    harness.expect(bool(session_id), "the interrupted run is resumable", result)

    resume = harness.spawn_hax(
        ["--json", f"--resume={session_id}"],
        """
        text Resumed answer.
        end-turn
        """,
        home,
        workdir,
        extra_env=RECORD,
    )
    out, err = resume.communicate(timeout=30)
    result = harness.spawned_result(resume, out, err, workdir)

    harness.expect(result.returncode == 0, "the promptless resume completes", result)
    records = [json.loads(line) for line in result.stdout.splitlines()]
    harness.expect(
        any(
            record.get("kind") == "user" and record.get("origin") == "continuation"
            for record in records
        ),
        "the marked tail gets a continuation record",
        result,
    )
    harness.expect(records[-1].get("outcome") == "complete", "the resumed result completes", result)


harness.main(globals())
