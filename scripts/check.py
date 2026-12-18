#!/usr/bin/env python3
"""Build, test, and lint driver behind the Makefile.

Usage: [BUILD_DIR=dir] [PREFIX=dir] [V=1] scripts/check.py build|lint
       [BUILD_DIR=dir] [PREFIX=dir] [V=1] scripts/check.py test [name...]

Configuration stays with meson. The preset build directories set themselves up on first use,
and PREFIX sets the install prefix, at setup or by reconfiguring when it differs; the directory
keeps it, as meson does. Any other directory or option is `meson setup` or `meson configure`,
which later runs respect.

Output takes one of three modes:

- compact, when stderr is not a terminal or TERM is dumb (agents, editors): runner progress and
  meson's configure banner are dropped, diagnostics are kept even when a phase succeeds, and each
  phase ends with a one-line result.
- live, on a terminal: compact output plus a status line redrawn in place.
- verbose, with V=1 (CI): every runner's full output, each command echoed first.

Output streams as it arrives, so a killed run keeps it, with compiler paths rebased onto the
repository root. Runner output and failed results go to stderr, successful results to stdout. A
test run ends with a summary read from meson's test log.
"""

from __future__ import annotations

import enum
import fcntl
import json
import os
import platform
import re
import secrets
import shlex
import shutil
import signal
import subprocess
import sys
from collections.abc import Callable
from pathlib import Path
from typing import Final, NamedTuple, TextIO

ROOT: Final = Path(__file__).resolve().parent.parent
DEFAULT_BUILD_DIR: Final = "build"
USAGE: Final = "usage: scripts/check.py build|test|lint [test name...]"

# Setup options for the build directories that set themselves up on first use. Development builds
# use a shared library so the tests don't each carry a copy of it.
SHARED: Final = "-Ddefault_library=shared"
PRESETS: Final = {
    "build": [SHARED],
    # Clang links sanitizer runtimes only into executables, so b_lundef would reject any shared
    # object calling into them; meson warns about the combination at setup.
    "build-asan": [SHARED, "-Db_sanitize=address,undefined", "-Db_lundef=false"],
    "build-release": ["--buildtype=release"],
    "build-tsan": [SHARED, "-Db_sanitize=thread", "-Db_lundef=false"],
}

# Meson writes this once setup succeeds, and treats its presence as a configured build directory.
CONFIGURED_MARKER: Final = Path("meson-private", "coredata.dat")

# Verbose output shows a longer command's arguments only up to here, as with clang-format's list of
# every source file.
ECHO_LIMIT: Final = 160

ANSI: Final = r"\x1b\[[0-9;]*[mK]"
ANSI_RE: Final = re.compile(ANSI)

# Marks ninja's progress lines, which become status updates; samurai supports these placeholders.
NINJA_STATUS: Final = "HAX_NINJA_STATUS [%f/%t] "
NINJA_STATUS_RE: Final = re.compile(r"^HAX_NINJA_STATUS \[(\d+)/(\d+)\] (.*)$")
# Ninja and samurai word their start and nothing-to-do lines differently.
NINJA_NOISE_RE: Final = re.compile(r"^ninja: ([Ee]ntering directory |no work to do|nothing to do)")
# The description of the step that reruns meson once a meson.build changed.
RECONFIGURE_RE: Final = re.compile(r"Regenerating build files\.?")
MESON_DIAGNOSTIC_RE: Final = re.compile(r"^(?:.+?:\d+(?::\d+)?: )?(?:WARNING|DEPRECATION|ERROR):")

MESON_RESULT_RE: Final = re.compile(r"^\s*(\d+)/(\d+) (\S+)\s+([A-Z]+)\s+[0-9.]+s\b")
MESON_PASSING: Final = frozenset({"OK", "SKIP", "EXPECTEDFAIL"})
# Meson's TestResult.is_bad(); its test log records the flag only from 1.10 on.
MESON_FAILING: Final = frozenset({"FAIL", "TIMEOUT", "INTERRUPT", "UNEXPECTEDPASS", "ERROR"})
# The trailer repeats the failures already relayed and counts results the summary reports anyway.
MESON_TRAILER_START_RE: Final = re.compile(r"^(Summary of Failures:|Ok:\s+\d+)\s*$")
# The trailer's own lines, besides blanks and the failing results it repeats.
MESON_TRAILER_LINE_RE: Final = re.compile(
    r"^(?:Summary of Failures:|Full log written to .*"
    r"|(?:Ok|Expected Fail|Fail|Unexpected Pass|Skipped|Timeout):\s+\d+)\s*$"
)
# A failing test's log sits between two rules of equal width; meson falls back to ASCII when the
# output's encoding cannot represent its scissors and box-drawing characters.
MESON_LOG_START_RE: Final = re.compile(r"^[―-]+\s*(?:✀|8<)\s*[―-]+$")
MESON_LOG_END_RE: Final = re.compile(r"^[―-]+$")
# The C harness reports skipped cases as `file:line: skip: why`; an e2e scenario that skips
# entirely prints `SKIP: why` and exits 77.
SKIP_RE: Final = re.compile(r"^(?:(.+?:\d+): skip: |SKIP: )(.*)$", re.MULTILINE)
RESULT_LABELS: Final = {"EXPECTEDFAIL": "xfail", "UNEXPECTEDPASS": "xpass"}

TIDY_HEADING_RE: Final = re.compile(r"^Running clang-tidy (for|in) ")
TIDY_PROGRESS_RE: Final = re.compile(r"^\[\s*(\d+)/(\d+)\]\[[0-9.]+s\] $")
TIDY_SUMMARY_RE: Final = re.compile(
    r"^[0-9]+ (warnings?|errors?)( and [0-9]+ (warnings?|errors?))? generated\.$"
)
# ty's closing tally; its --quiet would drop the diagnostics along with it.
TY_SUMMARY_RE: Final = re.compile(r"^(All checks passed!|Found [0-9]+ diagnostics?)$")


class Mode(enum.Enum):
    COMPACT = enum.auto()
    LIVE = enum.auto()
    VERBOSE = enum.auto()


class Failed(Exception):
    """A phase failed after relaying its diagnostics; the message is its one-line result."""


class Console:
    """Destination for runner output and check results.

    In live mode a status line stays at the bottom of the terminal, on stderr: every write to
    either stream clears it first and redraws it after, so output scrolls above it.
    """

    def __init__(
        self, mode: Mode, rebase_prefix: str, out: TextIO = sys.stdout, err: TextIO = sys.stderr
    ) -> None:
        self.mode = mode
        self.out = out
        self.err = err
        self.keep_color = mode is not Mode.COMPACT and "NO_COLOR" not in os.environ
        self.rebase_re = (
            re.compile(f"^((?:{ANSI})*){re.escape(rebase_prefix)}") if rebase_prefix else None
        )
        self.status_text = ""

    def status(self, text: str) -> None:
        if self.mode is Mode.LIVE:
            self.status_text = text
            self._write(self.err, "")

    def relay(self, line: str) -> None:
        """Write one line of runner output, keeping the status line below it."""
        line = self.rebase(line)
        if not self.keep_color:
            line = ANSI_RE.sub("", line)
        self._write(self.err, line + "\n")

    def result(self, text: str, failed: bool = False) -> None:
        """Write one line of this script's own output, ending the status line."""
        self.status_text = ""
        self._write(self.err if failed else self.out, text + "\n")

    def warn(self, text: str) -> None:
        self.result(f"warning: {text}", failed=True)

    def rebase(self, text: str) -> str:
        """Rebase a leading path from the build directory onto the repository root."""
        return self.rebase_re.sub(r"\1", text, count=1) if self.rebase_re else text

    def clear(self) -> None:
        if self.status_text:
            self.status_text = ""
            self._write(self.err, "")

    def _write(self, stream: TextIO, text: str) -> None:
        if self.mode is not Mode.LIVE:
            stream.write(text)
            stream.flush()
            return
        # The terminal may render between any two writes, so each frame goes out as one, and a
        # status update draws over the old status before erasing what is left of it. Stopping short
        # of the last column keeps the status from wrapping, which would strand it above \r.
        status = self.status_text[: self._width() - 1]
        if not text:
            frame = f"\r{status}\x1b[K"
        elif stream is self.err:
            frame = f"\r\x1b[K{text}{status}"
        else:
            self.err.write("\r\x1b[K")
            self.err.flush()
            stream.write(text)
            stream.flush()
            frame = status
        if frame:
            self.err.write(frame)
            self.err.flush()

    def _width(self) -> int:
        try:
            return os.get_terminal_size(self.err.fileno()).columns
        except (OSError, ValueError):
            return shutil.get_terminal_size().columns


class Sink:
    """Receives a runner's output line by line, then whether the runner succeeded."""

    def feed(self, line: str) -> None:
        raise NotImplementedError

    def finish(self, succeeded: bool) -> None:
        pass


class Relay(Sink):
    def __init__(self, console: Console) -> None:
        self.console = console

    def feed(self, line: str) -> None:
        self.console.relay(line)


class Buffer(Sink):
    """Holds a routine meson step's output until the step ends.

    A failed step relays all of it; a successful one relays only meson's diagnostics.
    """

    def __init__(self, console: Console) -> None:
        self.console = console
        self.lines: list[str] = []

    def feed(self, line: str) -> None:
        self.lines.append(line)

    def finish(self, succeeded: bool) -> None:
        relayed = self.lines if not succeeded else meson_diagnostics(self.lines)
        for line in relayed:
            self.console.relay(line)


def meson_diagnostics(lines: list[str]) -> list[str]:
    """Meson's warnings and errors among its configure output, with their indented continuations."""
    kept = []
    continuing = False
    for line in lines:
        if MESON_DIAGNOSTIC_RE.match(line):
            continuing = True
        elif not (continuing and line.startswith((" ", "\t"))):
            continuing = False
            continue
        kept.append(line)
    return kept


class NinjaFilter(Sink):
    """Turns progress into status updates and drops ninja's own chatter.

    A reconfigure's output is held until the reconfigure ends. If it succeeds, only meson's
    diagnostics are relayed, followed by a one-line result; if it fails, all of the output is.
    """

    def __init__(self, console: Console, label: str, suffix: str) -> None:
        self.console = console
        self.label = label
        self.suffix = suffix
        self.reconfigure_output: list[str] | None = None  # None outside a reconfigure

    def feed(self, line: str) -> None:
        if (match := NINJA_STATUS_RE.match(line)) is not None:
            self._end_reconfigure()
            done, total, description = match.groups()
            if RECONFIGURE_RE.fullmatch(description):
                self.reconfigure_output = []
            self.console.status(f"{self.label} [{done}/{total}] {description}")
        elif self.reconfigure_output is not None:
            self.reconfigure_output.append(line)
        elif not NINJA_NOISE_RE.match(line):
            self.console.relay(line)

    def finish(self, succeeded: bool) -> None:
        if succeeded:
            self._end_reconfigure()
        elif self.reconfigure_output is not None:
            for line in self.reconfigure_output:
                self.console.relay(line)
            self.reconfigure_output = None

    def _end_reconfigure(self) -> None:
        if self.reconfigure_output is None:
            return
        for line in meson_diagnostics(self.reconfigure_output):
            self.console.relay(line)
        self.console.result(f"reconfigure OK{self.suffix}")
        self.reconfigure_output = None


class MesonTestFilter(Sink):
    """Relays failing tests with their logs; passing results become status updates."""

    def __init__(self, console: Console) -> None:
        self.console = console
        self.log_rule_width = 0  # nonzero inside a failing test's log, which is relayed verbatim
        self.in_trailer = False
        # Blank lines separate meson's blocks; holding them back keeps a dropped block's separator
        # from dangling.
        self.pending_blanks = 0

    def feed(self, line: str) -> None:
        if self.log_rule_width:
            if len(line) == self.log_rule_width and MESON_LOG_END_RE.match(line):
                self.log_rule_width = 0
        elif self.in_trailer or MESON_TRAILER_START_RE.match(line):
            # Anything in the trailer besides its own lines is meson reporting a problem.
            self.in_trailer = True
            if not line.strip() or MESON_TRAILER_LINE_RE.match(line) or MESON_RESULT_RE.match(line):
                return
        elif not line.strip():
            self.pending_blanks += 1
            return
        elif (match := MESON_RESULT_RE.match(line)) is not None:
            done, total, name, result = match.groups()
            self.console.status(f"test [{done}/{total}] {test_name(name)}")
            if result in MESON_PASSING:
                return
        elif MESON_LOG_START_RE.match(line):
            self.log_rule_width = len(line)
        for _ in range(self.pending_blanks):
            self.console.relay("")
        self.pending_blanks = 0
        self.console.relay(line)


class Drop(Sink):
    """Relays every line but those that fully match a pattern."""

    def __init__(self, console: Console, pattern: re.Pattern[str]) -> None:
        self.console = console
        self.pattern = pattern

    def feed(self, line: str) -> None:
        if not self.pattern.fullmatch(line):
            self.console.relay(line)


class ClangTidyFilter(Sink):
    """Drops run-clang-tidy's per-file invocations and clang-tidy's warning counts."""

    def __init__(self, console: Console, clang_tidy: str) -> None:
        self.console = console
        self.invocation = f"{clang_tidy} "
        self.after_summary = False

    def feed(self, line: str) -> None:
        if TIDY_HEADING_RE.match(line):
            return
        position = line.find(self.invocation)
        progress = TIDY_PROGRESS_RE.fullmatch(line[:position]) if position > 0 else None
        if position == 0 or progress is not None:
            source = os.path.relpath(line.rsplit(" ", 1)[-1])
            count = f"[{progress[1]}/{progress[2]}] " if progress is not None else ""
            self.console.status(f"lint clang-tidy {count}{source}")
            return
        if TIDY_SUMMARY_RE.fullmatch(line):
            self.after_summary = True
            return
        if self.after_summary and not line.strip():
            return
        self.after_summary = False
        self.console.relay(line)


def command_echo(cmd: list[str]) -> str:
    """The line verbose output shows before running cmd."""
    shown = "+"
    for count, arg in enumerate(cmd):
        quoted = " " + shlex.quote(arg)
        if count and len(shown) + len(quoted) > ECHO_LIMIT:
            return f"{shown} ... (+{len(cmd) - count} more)"
        shown += quoted
    return shown


def run(console: Console, cmd: list[str], sink: Sink, env: dict[str, str] | None = None) -> int:
    """Run cmd with stdout and stderr merged into sink, line by line; returns its exit status.

    An interrupt or termination takes effect once cmd exits, by raising KeyboardInterrupt or
    exiting with the conventional status.
    """
    if console.mode is Mode.VERBOSE:
        console.relay(command_echo(cmd))
        sink = Relay(console)
    stop_signal: int | None = None
    proc: subprocess.Popen[bytes] | None = None

    # A stop request waits for cmd to exit: meson reports the tests it cancels, which needs its
    # output pipe, and cmd may still be using the locked build directory. SIGTERM is passed on, as
    # it may be meant for this process alone; SIGINT is not, as the terminal sends it to cmd too and
    # meson takes a second one as "abort now". Unlike SIG_IGN, a handler stays out of cmd.
    def note_stop(signum: int, frame: object) -> None:
        nonlocal stop_signal
        stop_signal = signum
        if signum == signal.SIGTERM and proc is not None:
            proc.send_signal(signum)

    previous = {sig: signal.signal(sig, note_stop) for sig in (signal.SIGINT, signal.SIGTERM)}
    try:
        with subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env
        ) as proc:
            assert proc.stdout is not None
            if stop_signal == signal.SIGTERM:  # arrived before there was a cmd to pass it on to
                proc.send_signal(stop_signal)
            try:
                for raw in proc.stdout:
                    sink.feed(raw.decode("utf-8", "replace").rstrip("\n").rstrip("\r"))
            except BrokenPipeError:
                # Nobody reads this run's output any more, so cmd's remaining work is wasted, and
                # it may hold up another run waiting for the build directory.
                proc.terminate()
                for _ in proc.stdout:
                    pass
                raise
    except FileNotFoundError:
        sys.exit(f"error: {cmd[0]} not found")
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)
    if stop_signal == signal.SIGINT:
        raise KeyboardInterrupt
    if stop_signal is not None:
        sys.exit(128 + stop_signal)
    sink.finish(proc.returncode == 0)
    return proc.returncode


class TestResult(NamedTuple):
    name: str
    result: str
    failed: bool
    duration: float
    skips: list[str]


def test_name(meson_name: str) -> str:
    """Drop the project prefix meson qualifies test names with."""
    return meson_name.split(":", 1)[-1]


def skip_line(where: str, why: str) -> str:
    # The location trails the reason: a line led by `file:line:` parses as a diagnostic, and an
    # editor's :make would jump to a skip in a passing run.
    return f"skip: {why} ({where})" if where else f"skip: {why}"


def read_testlog(path: Path, rebase: Callable[[str], str]) -> list[TestResult]:
    results = []
    for record in path.read_text(encoding="utf-8").splitlines():
        try:
            entry = json.loads(record)
        except json.JSONDecodeError:
            continue  # cut off by a meson that died mid-write, which its exit status reports
        output = entry.get("stdout", "") + entry.get("stderr", "")
        skips = [skip_line(rebase(where), why) for where, why in SKIP_RE.findall(output)]
        results.append(
            TestResult(
                test_name(entry["name"]),
                entry["result"],
                entry["result"] in MESON_FAILING,
                entry["duration"],
                skips,
            )
        )
    return results


def test_summary(
    results: list[TestResult], status: int, selected: bool, rerun: str, suffix: str
) -> list[str]:
    """Rows for every selected test, or only the noteworthy ones, then the verdict line.

    The verdict also takes meson's exit status, since a run that dies leaves a partial log. A run
    with failed tests ends with the command that reruns just them, `rerun` plus their names.
    """
    rows = [r for r in sorted(results) if selected or r.result != "OK" or r.skips]
    width = max((len(r.name) for r in rows), default=0)
    lines = []
    for r in rows:
        label = RESULT_LABELS.get(r.result, r.result.lower())
        lines.append(f"{label:<8}{r.name:<{width}}  {r.duration:.2f}s")
        lines.extend(f"{'':8}{skip}" for skip in r.skips)

    failed = [r.name for r in results if r.failed]
    skipped = sum(r.result == "SKIP" for r in results)
    passed = len(results) - len(failed) - skipped
    counts = ((len(failed), "failed"), (passed, "passed"), (skipped, "skipped"))
    tally = ", ".join(f"{n} {what}" for n, what in counts if n)
    if status != 0 and not failed:
        tally += f"; meson test exited with status {status}"
    lines.append(f"tests {'FAILED' if failed or status != 0 else 'OK'}{suffix}: {tally}")
    if failed:
        lines.append(f"rerun: {rerun} {shlex.join(failed)}")
    return lines


def canonical_build_dir(raw: str) -> str:
    """Spell a build directory inside the repository relative to its root, as presets name them.

    A relative path is relative to the repository root, and symlinks resolve before `..` collapses,
    as they do for meson and ninja.
    """
    path = os.path.realpath(ROOT / raw)
    relative = os.path.relpath(path, ROOT)
    return path if Path(relative).parts[0] == ".." else relative


def rebase_prefix(build_dir: str) -> str:
    """The parent traversal compilers prefix repository paths with when run from build_dir."""
    if os.path.isabs(build_dir) or Path(build_dir).parts[0] == "..":
        return ""
    return "../" * len(Path(build_dir).parts)


def meson_version() -> tuple[int, ...]:
    output = subprocess.run(
        ["meson", "--version"], capture_output=True, text=True, check=False
    ).stdout
    return tuple(int(part) for part in re.findall(r"\d+", output)[:2])


def lock_build_dir(build_dir: str, on_wait: Callable[[], None]) -> int | None:
    """Take the lock that serializes runs in build_dir, creating the directory if needed.

    Calls on_wait first if another run holds the lock. Returns the descriptor holding it; the lock
    ends when the descriptor closes, at the latest when this process exits however it does. Returns
    None where the filesystem cannot lock a directory, such as NFS on Linux, which emulates the lock
    with one that needs a writable descriptor; runs there go unserialized.
    """
    os.makedirs(build_dir, exist_ok=True)
    # The directory itself is the lock: a file in it would keep meson from treating a new build
    # directory as empty, and so from marking it with CACHEDIR.TAG and ignore files.
    fd = os.open(build_dir, os.O_RDONLY)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        on_wait()
        fcntl.flock(fd, fcntl.LOCK_EX)
    except OSError:
        os.close(fd)
        return None
    return fd


def detect_mode() -> Mode:
    if os.environ.get("V", "") not in ("", "0"):
        return Mode.VERBOSE
    if sys.stderr.isatty() and os.environ.get("TERM", "dumb") != "dumb":
        return Mode.LIVE
    return Mode.COMPACT


def llvm_tool(name: str) -> str:
    if (path := shutil.which(name)) is not None:
        return path
    # Homebrew's keg-only LLVM is not linked into PATH.
    try:
        prefix = subprocess.run(
            ["brew", "--prefix", "llvm"], capture_output=True, text=True, check=True
        ).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        prefix = ""
    candidate = Path(prefix, "bin", name)
    if prefix and os.access(candidate, os.X_OK):
        return str(candidate)
    sys.exit(f"error: {name} not found; see the development tools section in README.md")


def kept_prefix(prefix: str) -> str:
    """The prefix as meson keeps it: with `~` expanded and one trailing slash dropped.

    Unlike normpath, this leaves `..` alone, which past a symlink can name a different directory.
    """
    prefix = os.path.expanduser(prefix)
    return prefix[:-1] if len(prefix) > 1 and prefix.endswith("/") else prefix


def configured_prefix(build_dir: str) -> str:
    result = subprocess.run(
        ["meson", "introspect", "--buildoptions", build_dir],
        capture_output=True,
        text=True,
        check=True,
    )
    return next(opt["value"] for opt in json.loads(result.stdout) if opt["name"] == "prefix")


class Checker:
    def __init__(self, console: Console, build_dir: str, prefix: str = "") -> None:
        self.console = console
        self.build_dir = build_dir
        self.prefix = prefix
        self.suffix = "" if build_dir == DEFAULT_BUILD_DIR else f" ({build_dir})"

    def step(
        self, failure: str, cmd: list[str], sink: Sink, env: dict[str, str] | None = None
    ) -> None:
        """Run one command of a phase, raising Failed(failure) if it fails."""
        if run(self.console, cmd, sink, env) != 0:
            raise Failed(failure)

    def setup(self, announce: bool = True) -> None:
        """Take the build directory for this run, then set it up unless meson already has.

        Runs sharing a build directory take turns: two ninjas in one directory corrupt each
        other's outputs, and a test run would compete with another for the machine.
        """
        configured = Path(self.build_dir, CONFIGURED_MARKER)
        options = PRESETS.get(self.build_dir)
        if options is None and not configured.exists():
            sys.exit(
                f"error: build dir '{self.build_dir}' is not set up; "
                f"run: meson setup {self.build_dir} <options>"
            )
        waiting = f"waiting for another check in {self.build_dir}"
        lock_build_dir(self.build_dir, lambda: self.console.result(waiting))  # held until exit
        prefix_option = [f"--prefix={self.prefix}"] if self.prefix else []
        if configured.exists():
            if prefix_option and configured_prefix(self.build_dir) != kept_prefix(self.prefix):
                self.console.status(f"configure {self.build_dir}")
                cmd = ["meson", "configure", self.build_dir, *prefix_option]
                self.step(f"configure FAILED{self.suffix}", cmd, Buffer(self.console))
                if announce:
                    self.console.result(f"configure OK{self.suffix}: prefix {self.prefix}")
            return
        assert options is not None  # an unconfigured directory without a preset exited above
        self.console.status(f"setup {self.build_dir}")
        cmd = ["meson", "setup", self.build_dir, *options, *prefix_option]
        self.step(f"setup FAILED{self.suffix}", cmd, Buffer(self.console))
        if announce:
            self.console.result(f"setup OK{self.suffix}")

    def build(self) -> None:
        self.setup()
        failure = f"build FAILED{self.suffix}"
        cmd = ["ninja", "-C", self.build_dir]
        if self.console.mode is Mode.VERBOSE:
            self.step(failure, cmd, Relay(self.console))
        else:
            env = dict(os.environ, NINJA_STATUS=NINJA_STATUS)
            self.step(failure, cmd, NinjaFilter(self.console, "build", self.suffix), env)
        self.console.result(f"build OK{self.suffix}")

    def test(self, names: list[str]) -> None:
        self.build()
        # A log of its own keeps this run from summarizing a concurrent run in the same build
        # directory, or a previous run when this one dies before meson writes its log.
        logs = Path(self.build_dir, "meson-logs")
        logbase = f"testlog-check-{secrets.token_hex(6)}"
        cmd = ["meson", "test", "-C", self.build_dir, "--no-rebuild", "--print-errorlogs"]
        verbose = self.console.mode is Mode.VERBOSE
        # Meson lists only the last 100 lines of a failing test's log unless told otherwise, which
        # it can be from 1.5 on; in CI the console is the only copy of the log.
        if verbose and meson_version() >= (1, 5):
            cmd.append(f"--max-lines={sys.maxsize}")
        cmd += ["--logbase", logbase, *names]
        # Meson reports a test only once it finishes, which for one slow test is the whole run.
        self.console.status(" ".join(["test running", *names]))
        try:
            status = run(self.console, cmd, MesonTestFilter(self.console))
            log = logs / f"{logbase}.json"
            results = read_testlog(log, self.console.rebase) if log.exists() else None
        finally:
            # Meson's usual names keep holding the latest run's full logs. Verbose output already
            # named the files meson wrote, so they also stay where it said.
            publish = shutil.copyfile if verbose else os.replace
            for suffix in (".json", ".txt", ".junit.xml"):
                if (written := logs / f"{logbase}{suffix}").exists():
                    publish(written, logs / f"testlog{suffix}")
        if results is None:
            if status != 0:
                raise Failed(f"tests FAILED{self.suffix}")
            return
        rerun = "scripts/check.py test"
        if self.build_dir != DEFAULT_BUILD_DIR:
            rerun = f"BUILD_DIR={shlex.quote(self.build_dir)} {rerun}"
        for line in test_summary(results, status, bool(names), rerun, self.suffix):
            self.console.result(line, failed=status != 0)
        if status != 0:
            # Verbose output already named the full log; elsewhere only this line does.
            if not verbose:
                self.console.result(f"full log: {logs / 'testlog.txt'}", failed=True)
            raise Failed("")

    def lint(self) -> None:
        clang_format = llvm_tool("clang-format")
        clang_tidy = llvm_tool("clang-tidy")
        run_clang_tidy = llvm_tool("run-clang-tidy")

        # Apple's cc resolves the SDK implicitly, so the compile database lacks -isysroot and
        # Homebrew's clang-tidy cannot find system headers. Clang's Darwin driver honors SDKROOT.
        if platform.system() == "Darwin" and not os.environ.get("SDKROOT"):
            os.environ["SDKROOT"] = subprocess.run(
                ["xcrun", "--show-sdk-path"], capture_output=True, text=True, check=True
            ).stdout.strip()

        sources = sorted(
            str(path)
            for root in ("src", "tests")
            for path in Path(root).rglob("*")
            if path.suffix in (".c", ".h") and path.is_file()
        )
        self.console.status("lint clang-format")
        cmd = [clang_format, "--dry-run", "--Werror", "--ferror-limit=1", *sources]
        self.step("lint FAILED: clang-format", cmd, Relay(self.console))
        self.console.status("lint style")
        cmd = [sys.executable, "scripts/lint_style.py"]
        self.step("lint FAILED: style", cmd, Relay(self.console))
        missing = self.lint_python()

        # Regenerate the compile database before clang-tidy; otherwise translation units added
        # since the last Meson setup are silently skipped.
        self.setup(announce=False)
        self.console.status("lint compile database")
        cmd = ["ninja", "-C", self.build_dir, "build.ninja"]
        self.step("lint FAILED: compile database", cmd, Buffer(self.console))
        self.console.status("lint clang-tidy")
        cmd = [run_clang_tidy, "-clang-tidy-binary", clang_tidy, "-quiet", "-p", self.build_dir]
        self.step("lint FAILED: clang-tidy", cmd, ClangTidyFilter(self.console, clang_tidy))
        self.console.result(f"lint OK (without {', '.join(missing)})" if missing else "lint OK")

    def lint_python(self) -> list[str]:
        """Format, lint, and type-check the Python code; returns the tools that are not installed.

        A missing ruff or ty skips its checks rather than failing the run, since some platforms do
        not package them yet (Debian stable has neither).
        """
        missing = [tool for tool in ("ruff", "ty") if shutil.which(tool) is None]
        if missing:
            self.console.warn(f"Python checks did not run: {', '.join(missing)} not found")
        if "ruff" not in missing:
            self.console.status("lint ruff format")
            cmd = ["ruff", "format", "--check", "--quiet", "--output-format=concise"]
            self.step("lint FAILED: ruff format", cmd, Relay(self.console))
            self.console.status("lint ruff check")
            cmd = ["ruff", "check", "--quiet", "--output-format=concise"]
            self.step("lint FAILED: ruff check", cmd, Relay(self.console))
        if "ty" not in missing:
            self.console.status("lint ty")
            cmd = ["ty", "check", "--output-format=concise"]
            self.step("lint FAILED: ty", cmd, Drop(self.console, TY_SUMMARY_RE))
        return missing


def main(argv: list[str]) -> int:
    action = argv[1] if len(argv) > 1 else ""
    if action not in ("build", "test", "lint") or (action != "test" and len(argv) > 2):
        print(USAGE, file=sys.stderr)
        return 2
    # The summary, rerun command, and log handling all assume plain test names; meson's options
    # would change what runs, or where meson logs it, behind their back.
    if any(arg.startswith("-") for arg in argv[2:]):
        print(
            "error: scripts/check.py test takes only test names; for meson's options, run "
            "meson test -C <build dir> directly",
            file=sys.stderr,
        )
        return 2
    os.chdir(ROOT)
    # Meson and run-clang-tidy are Python programs, which would hold piped output back until they
    # exit: progress would stall, and a killed run would lose what it had printed.
    os.environ["PYTHONUNBUFFERED"] = "1"
    build_dir = canonical_build_dir(os.environ.get("BUILD_DIR") or DEFAULT_BUILD_DIR)
    console = Console(detect_mode(), rebase_prefix(build_dir))
    checker = Checker(console, build_dir, os.environ.get("PREFIX", ""))
    try:
        if action == "build":
            checker.build()
        elif action == "test":
            checker.test(argv[2:])
        else:
            checker.lint()
    except Failed as failure:
        if str(failure):
            console.result(str(failure), failed=True)
        return 1
    except KeyboardInterrupt:
        return 130
    finally:
        console.clear()
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except BrokenPipeError:
        # The reader went away, as with `| head`: stop quietly, as shell tools do. Pointing stdout
        # at /dev/null keeps the interpreter's final flush from failing again.
        os.dup2(os.open(os.devnull, os.O_WRONLY), sys.stdout.fileno())
        sys.exit(1)
