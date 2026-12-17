#!/usr/bin/env python3
"""--md: formatted Markdown on a terminal, the input unchanged on a pipe, and the exit status
and stderr when there is nothing to read."""

from __future__ import annotations

import contextlib
import json
import os
import re
import resource
import select
import subprocess
import time
from pathlib import Path

import harness

DOCUMENT = "## Notes\n\nSome **bold** text with `code` that wraps past the edge.\n\n- item\n"


def run_md(
    *args: str, stdin: str | None = None, extra_env: dict[str, str] | None = None
) -> harness.Result:
    """Run `hax [args]` with stdout and stderr captured, feeding `stdin` when given; `args`
    defaults to plain --md."""
    home, workdir = harness.make_home()
    proc = subprocess.run(
        [str(harness.hax_binary()), *(args or ["--md"])],
        cwd=workdir,
        env=harness.mock_env(home, "", extra_env),
        input=stdin,
        stdin=None if stdin is not None else subprocess.DEVNULL,
        capture_output=True,
        encoding="utf-8",
        timeout=30,
        check=False,
    )
    return harness.Result(proc, workdir)


def test_terminal_shows_formatted_file() -> None:
    """A file printed to a terminal is formatted and wrapped to the display width, in the tint
    setting's colors: an active preset's own tint marks a model's output, and this is not one."""
    home, workdir = harness.make_home()
    (workdir / "notes.md").write_text(DOCUMENT)
    config_dir = home / ".config" / "hax"
    config_dir.mkdir(parents=True)
    (config_dir / "config.json").write_text(
        json.dumps({"presets": {"scout": {"provider": "mock", "tint": "rose"}}})
    )
    term = harness.Terminal(
        "",
        args=["--md", "notes.md"],
        home=home,
        workdir=workdir,
        extra_env={"HAX_PRESET": "scout", "HAX_TINT": "violet"},
        size=(40, 12),
    )
    harness.expect(term.wait_exit() == 0, "the run exits 0")
    term.expect_screen(
        """
        Notes

        Some bold text with code that wraps
        past the edge.

        • item
        """
    )
    heading = next(line for line in term.screen(styles=True).splitlines() if "Notes" in line)
    harness.expect("38;5;140" in heading, f"the heading wears the violet tint: {heading!r}")


def test_terminal_sets_document_apart() -> None:
    """On a terminal, a blank line on each side separates the document from the prompt and other
    output; an empty document prints nothing."""
    home, workdir = harness.make_home()
    (workdir / "notes.md").write_text("\n\n# Title\n\ntext\n\n\n")
    (workdir / "empty.md").write_text("\n \n")
    status, printed = harness.run_on_pty(["--md", "notes.md"], "", "xterm-256color", home, workdir)
    harness.expect(status == 0, "the run exits 0")
    plain = re.sub(r"\x1b\[[0-9;]*m", "", printed)
    harness.expect(plain == "\nTitle\n\ntext\n\n", f"one blank line on each side: {plain!r}")
    status, printed = harness.run_on_pty(["--md", "empty.md"], "", "xterm-256color", home, workdir)
    harness.expect(status == 0 and printed == "", f"an empty document prints nothing: {printed!r}")


def install_pager(workdir: Path) -> Path:
    """A pager that records the LESS it was given and the text it reads, in the work directory."""
    pager = workdir / "pager"
    pager.write_text('#!/bin/sh\necho "${LESS-unset}" >pager-env\ncat >paged\n')
    pager.chmod(0o755)
    return pager


def items(count: int) -> str:
    return "".join(f"- item {number}\n" for number in range(1, count + 1))


def test_tall_document_opens_in_pager() -> None:
    """On a terminal, a document taller than the window goes to $PAGER, still wrapped to the
    terminal's width rather than a pipe's, and with git's LESS=FRX unless LESS is set."""
    home, workdir = harness.make_home()
    pager = install_pager(workdir)
    (workdir / "tall.md").write_text(DOCUMENT + "\n" + items(20))
    for less, recorded in ((None, "FRX"), ("-S", "-S")):
        for record in ("paged", "pager-env"):
            (workdir / record).unlink(missing_ok=True)
        extra_env = {"PAGER": str(pager), **({"LESS": less} if less else {})}
        term = harness.Terminal(
            "",
            args=["--md", "tall.md"],
            home=home,
            workdir=workdir,
            extra_env=extra_env,
            size=(40, 12),
        )
        harness.expect(term.wait_exit() == 0, "the run exits 0")
        harness.expect("item" not in term.screen(), "the document is not printed directly")
        paged = re.sub(r"\x1b\[[0-9;]*m", "", (workdir / "paged").read_text())
        harness.expect(
            "Some bold text with code that wraps\npast the edge." in paged
            and "\u2022 item 20" in paged,
            f"the pager gets the document as formatted for the terminal: {paged!r}",
        )
        harness.expect(
            (workdir / "pager-env").read_text() == recorded + "\n",
            f"the pager runs with LESS={recorded}",
        )


def test_document_that_fits_prints_directly() -> None:
    """A document that leaves the bottom row free for the shell prompt prints directly; one row
    more and it opens in the pager. The blank lines around it count."""
    home, workdir = harness.make_home()
    pager = install_pager(workdir)
    (workdir / "fits.md").write_text(items(5))
    (workdir / "tall.md").write_text(items(6))
    for name, paged in (("fits.md", False), ("tall.md", True)):
        term = harness.Terminal(
            "",
            args=["--md", name],
            home=home,
            workdir=workdir,
            extra_env={"PAGER": str(pager)},
            size=(40, 8),
        )
        harness.expect(term.wait_exit() == 0, f"{name} exits 0")
        harness.expect((workdir / "paged").exists() == paged, f"{name} paged: {paged}")
        harness.expect(("item 5" in term.screen()) != paged, f"{name} printed: {not paged}")


def test_unusable_pager_prints_directly() -> None:
    """A $PAGER that is missing or fails to start is reported, and the document is printed
    directly instead, with the report after it, where it stays in view."""
    home, workdir = harness.make_home()
    (workdir / "tall.md").write_text(items(20))
    # A wrapper for a pager that is not installed resolves, then fails to run it.
    broken = workdir / "broken-pager"
    broken.write_text('#!/bin/sh\nexec /nonexistent/pager "$@"\n')
    broken.chmod(0o755)
    for pager, report in (
        ("/nonexistent/pager", "$PAGER (/nonexistent/pager) not found"),
        (str(broken), "the pager failed to start"),
    ):
        term = harness.Terminal(
            "",
            args=["--md", "tall.md"],
            home=home,
            workdir=workdir,
            extra_env={"PAGER": pager},
            size=(60, 12),
        )
        harness.expect(term.wait_exit() == 0, f"the run with PAGER={pager} exits 0")
        term.wait_for("item 20")
        term.wait_for(report)


def test_no_controlling_terminal_prints_directly() -> None:
    """Without a controlling terminal a pager cannot read keys, so a tall document prints directly
    even with stdout on a terminal: less would show one screen and quit, dropping the rest."""
    home, workdir = harness.make_home()
    pager = install_pager(workdir)
    # Taller than the 24 rows assumed for a terminal that reports no size.
    (workdir / "tall.md").write_text(items(30))
    status, printed = harness.run_on_pty(
        ["--md", "tall.md"],
        "",
        "xterm-256color",
        home,
        workdir,
        extra_env={"PAGER": str(pager)},
        new_session=True,
    )
    harness.expect(status == 0, "the run exits 0")
    harness.expect("item 30" in printed, f"the whole document is printed: {printed!r}")
    harness.expect(not (workdir / "paged").exists(), "the pager is not started")


def test_pipe_gets_input_unchanged() -> None:
    """Piped stdin reaches a piped stdout byte for byte, escapes and a missing final newline
    included, so scripts can always pass Markdown through hax --md."""
    document = "# Title\n\n\x1b[31mred\x1b[0m and **bold**"
    result = run_md(stdin=document)
    harness.expect(result.returncode == 0, "the run exits 0", result)
    harness.expect(result.stdout == document, "stdout is the input as given", result)
    harness.expect(result.stderr == "", "nothing goes to stderr", result)

    # Only formatting needs the whole document in memory, so its size limit does not apply here.
    large = "x" * (16 * 1024 * 1024 + 1)
    result = run_md(stdin=large)
    harness.expect(result.returncode == 0, "input over the formatting limit exits 0")
    harness.expect(result.stdout == large, "input over the formatting limit passes through")


def test_always_formats_piped_output() -> None:
    """--md=always formats output bound for a pipe too, as for less -R, wrapped at the width
    setting since a pipe has none of its own."""
    result = run_md(
        "--md=always", stdin=DOCUMENT, extra_env={"NO_COLOR": "1", "HAX_DISPLAY_WIDTH": "40"}
    )
    harness.expect(result.returncode == 0, "the run exits 0", result)
    harness.expect("\x1b[1m" in result.stdout, "the output carries formatting", result)
    harness.expect(
        re.sub(r"\x1b\[[0-9;]*m", "", result.stdout)
        == "Notes\n\nSome bold text with code that wraps past\nthe edge.\n\n\u2022 item\n",
        "the text is formatted and wrapped at 40 columns",
        result,
    )

    wide = "word " * 24 + "end\n"  # 123 columns, past the width a pipe falls back to
    result = run_md("--md=always", stdin=wide, extra_env={"HAX_DISPLAY_WIDTH": "140"})
    harness.expect(result.stdout == wide, "a width beyond the fallback is honored", result)


def test_dumb_terminal_gets_plain_text_without_controls() -> None:
    """A terminal that cannot show formatting gets the Markdown as written, minus the control
    sequences that untrusted input could use to drive the terminal: a raw 8-bit one is not valid
    UTF-8 and shows as a replacement character."""
    home, workdir = harness.make_home()
    (workdir / "notes.md").write_bytes(
        b"# Title\n\n\x1b]0;title\x07\x1b[31mred\x1b[0m \x9b31m**bold**\n"
    )
    status, printed = harness.run_on_pty(["--md", "notes.md"], "", "dumb", home, workdir)
    harness.expect(status == 0, "the run exits 0")
    harness.expect(
        printed == "# Title\n\nred \ufffd31m**bold**\n", f"plain text, no controls: {printed!r}"
    )


def test_stdin_streams_through() -> None:
    """Piped input reaches stdout as it arrives, as a live pipeline expects, and a pause in stdin
    that a launcher left nonblocking is not its end."""
    home, workdir = harness.make_home()
    reader, writer = os.pipe()
    os.set_blocking(reader, False)
    proc = subprocess.Popen(
        [str(harness.hax_binary()), "--md"],
        cwd=workdir,
        env=harness.mock_env(home, ""),
        stdin=reader,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        encoding="utf-8",
    )
    os.close(reader)
    assert proc.stdout is not None
    os.write(writer, b"first\n")
    arrived = select.select([proc.stdout], [], [], 10)[0]
    first = proc.stdout.readline() if arrived else ""
    # hax must reach the empty pipe before the rest arrives.
    time.sleep(0.2)
    # An early exit closes the pipe; the checks below then say what went wrong.
    with contextlib.suppress(BrokenPipeError):
        os.write(writer, b"second\n")
    os.close(writer)
    out, err = proc.communicate(timeout=20)
    result = harness.spawned_result(proc, first + out, err, workdir)
    harness.expect(first == "first\n", "a line arrives before the input ends", result)
    harness.expect(proc.returncode == 0, "the run exits 0", result)
    harness.expect(out == "second\n", "the input after the pause arrives too", result)


def test_refuses_to_write_input_to_itself() -> None:
    """Copying a file onto itself would never reach its end, as cat refuses to, and formatting it
    there would overwrite it, so both are refused."""
    home, workdir = harness.make_home()
    notes = workdir / "notes.md"
    for flag in ("--md", "--md=always"):
        notes.write_text("# Notes\n")
        with notes.open("ab") as output:
            proc = subprocess.run(
                [str(harness.hax_binary()), flag, "notes.md"],
                cwd=workdir,
                env=harness.mock_env(home, ""),
                stdin=subprocess.DEVNULL,
                stdout=output,
                stderr=subprocess.PIPE,
                encoding="utf-8",
                timeout=30,
                check=False,
                # Should the guard fail, the file stops growing at 1 MiB, not at a full disk.
                preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_FSIZE, (1 << 20, 1 << 20)),
            )
        # stdout went to the file, so the failure report shows none.
        result = harness.Result(
            subprocess.CompletedProcess(proc.args, proc.returncode, "", proc.stderr), workdir
        )
        harness.expect(proc.returncode == 1, f"{flag} exits 1", result)
        harness.expect("notes.md is also the output" in proc.stderr, f"{flag} says why", result)
        harness.expect(
            notes.read_text() == "# Notes\n", f"{flag} leaves the file as it was", result
        )


def test_missing_input_fails() -> None:
    """A file that cannot be read, or stdin left on the terminal, exits 1 with the reason."""
    result = run_md("--md", "missing.md")
    harness.expect(result.returncode == 1, "a missing file exits 1", result)
    harness.expect(
        "cannot read missing.md: No such file or directory" in result.stderr,
        "stderr names the file and the reason",
        result,
    )

    # Waiting for typed input would look like a hang.
    term = harness.Terminal("", args=["--md"], size=(60, 6))
    harness.expect(term.wait_exit() == 1, "stdin on a terminal exits 1")
    term.wait_for("--md requires a file or piped stdin")


harness.main(globals())
