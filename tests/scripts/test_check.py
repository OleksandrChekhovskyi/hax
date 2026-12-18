#!/usr/bin/env python3
"""Unit tests for scripts/check.py, the build, test, and lint driver behind the Makefile."""

from __future__ import annotations

import contextlib
import errno
import importlib.util
import io
import json
import os
import signal
import sys
import tempfile
import threading
import unittest
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location("check", ROOT / "scripts" / "check.py")
assert _spec is not None and _spec.loader is not None
check = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(check)

CLEAR = "\r\x1b[K"


class RecordingConsole:
    def __init__(self) -> None:
        self.lines: list[str] = []
        self.statuses: list[str] = []

    def relay(self, line: str) -> None:
        self.lines.append(line)

    def status(self, text: str) -> None:
        self.statuses.append(text)

    def result(self, text: str) -> None:
        self.lines.append(f"result: {text}")


class Terminal(io.StringIO):
    """Records each write separately, as a terminal may render between any two.

    Streams sharing a `writes` list record the order of writes across them.
    """

    def __init__(self, writes: list[str] | None = None) -> None:
        super().__init__()
        self.writes = writes if writes is not None else []

    def write(self, text: str) -> int:
        self.writes.append(text)
        return super().write(text)


def feed_all(sink: check.Sink, text: str) -> None:
    for line in text.splitlines():
        sink.feed(line)


class ConsoleTest(unittest.TestCase):
    def setUp(self) -> None:
        os.environ.pop("NO_COLOR", None)
        os.environ["COLUMNS"] = "12"

    def test_compact_rebases_leading_path_and_strips_color(self) -> None:
        out, err = io.StringIO(), io.StringIO()
        console = check.Console(check.Mode.COMPACT, "../", out, err)
        console.relay("\x1b[01m../src/a.c:1:2:\x1b[m warning: see ../src/b.c")
        console.status("hidden")
        self.assertEqual(err.getvalue(), "src/a.c:1:2: warning: see ../src/b.c\n")

    def test_results_go_to_stdout_unless_failed(self) -> None:
        out, err = io.StringIO(), io.StringIO()
        console = check.Console(check.Mode.COMPACT, "", out, err)
        console.result("build OK")
        console.result("lint FAILED: style", failed=True)
        self.assertEqual(out.getvalue(), "build OK\n")
        self.assertEqual(err.getvalue(), "lint FAILED: style\n")

    def test_live_keeps_status_below_output_until_a_result(self) -> None:
        terminal = Terminal()  # where both streams land
        console = check.Console(check.Mode.LIVE, "../", terminal, terminal)
        console.status("build [1/2] Compiling")
        console.relay("\x1b[01m../src/a.c:1:2:\x1b[m warning")
        console.status("test [1/2]")  # shorter, leaving a tail to erase
        console.result("build OK")
        console.clear()
        status = "build [1/2]"  # truncated to one column less than the terminal
        self.assertEqual(
            terminal.writes,
            [
                f"\r{status}\x1b[K",
                f"{CLEAR}\x1b[01msrc/a.c:1:2:\x1b[m warning\n{status}",
                "\rtest [1/2]\x1b[K",
                f"{CLEAR}build OK\n",
            ],
        )

    def test_live_result_on_stdout_clears_status_on_stderr_first(self) -> None:
        writes: list[str] = []
        out, err = Terminal(writes), Terminal(writes)
        console = check.Console(check.Mode.LIVE, "", out, err)
        console.status("build [1/2]")
        console.result("build OK")
        self.assertEqual(writes, ["\rbuild [1/2]\x1b[K", CLEAR, "build OK\n"])
        self.assertEqual(out.getvalue(), "build OK\n")


class BuildDirTest(unittest.TestCase):
    def test_rebase_prefix_climbs_out_of_in_tree_dirs_only(self) -> None:
        self.assertEqual(check.rebase_prefix("build"), "../")
        self.assertEqual(check.rebase_prefix("out/asan"), "../../")
        self.assertEqual(check.rebase_prefix("../elsewhere"), "")
        self.assertEqual(check.rebase_prefix("/tmp/elsewhere"), "")

    def test_canonical_build_dir_names_in_tree_dirs_from_the_root(self) -> None:
        # A scratch root, since a developer's own build directories may be symlinks.
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch).resolve()
            with mock.patch.object(check, "ROOT", root):
                self.assertEqual(check.canonical_build_dir("./build-asan/"), "build-asan")
                self.assertEqual(check.canonical_build_dir(str(root / "build-tsan")), "build-tsan")
                self.assertEqual(check.canonical_build_dir("/nonexistent/b"), "/nonexistent/b")

    def test_canonical_build_dir_resolves_symlinks_before_parent_steps(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch).resolve()
            (root / "right" / "child").mkdir(parents=True)
            (root / "link").symlink_to(root / "right" / "child")
            self.assertEqual(check.canonical_build_dir(f"{root}/link/../out"), f"{root}/right/out")


class CommandEchoTest(unittest.TestCase):
    def test_short_commands_are_shown_whole(self) -> None:
        self.assertEqual(check.command_echo(["ninja", "-C", "my build"]), "+ ninja -C 'my build'")

    def test_long_commands_are_cut_short_with_a_count(self) -> None:
        cmd = ["clang-format", "--dry-run"] + [f"src/file{n:03}.c" for n in range(100)]
        echo = check.command_echo(cmd)
        self.assertLessEqual(len(echo), check.ECHO_LIMIT + len(" ... (+100 more)"))
        self.assertTrue(echo.startswith("+ clang-format --dry-run src/file000.c src/file001.c"))
        shown = echo.count("src/file")
        self.assertTrue(echo.endswith(f" ... (+{100 - shown} more)"))


class MainTest(unittest.TestCase):
    def test_test_rejects_meson_options(self) -> None:
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            status = check.main(["check.py", "test", "buf", "--wrapper=env"])
        self.assertEqual(status, 2)
        self.assertIn("takes only test names", stderr.getvalue())


class SetupPrefixTest(unittest.TestCase):
    def test_prefix_applies_at_setup_and_reconfigures_only_when_it_differs(self) -> None:
        with tempfile.TemporaryDirectory() as project:
            Path(project, "meson.build").write_text("project('t')\n")
            out = io.StringIO()
            console = check.Console(check.Mode.COMPACT, "", out, io.StringIO())
            cwd = os.getcwd()
            os.chdir(project)
            try:
                # Each setup holds its lock until the process exits, which would stop the next.
                with (
                    mock.patch.dict(check.PRESETS, {"b": []}, clear=True),
                    mock.patch.object(check, "lock_build_dir"),
                    mock.patch.dict(os.environ, {"HOME": "/home/t"}),
                ):
                    # Unchanged only if it compares as meson keeps it: `~` expanded, `..` kept, and
                    # the trailing slash dropped.
                    check.Checker(console, "b", "~/one/../two/").setup()
                    check.Checker(console, "b", "~/one/../two/").setup()
                    check.Checker(console, "b", "/opt/three").setup()
                    check.Checker(console, "b").setup()
            finally:
                os.chdir(cwd)
            results = ["setup OK (b)", "configure OK (b): prefix /opt/three"]
            self.assertEqual(out.getvalue().splitlines(), results)


class LockTest(unittest.TestCase):
    def test_a_second_run_waits_until_the_first_releases_the_build_dir(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            build_dir = os.path.join(scratch, "build")
            first = check.lock_build_dir(build_dir, lambda: self.fail("the first run waited"))
            self.assertEqual(os.listdir(build_dir), [])  # empty, so meson still marks it
            waiting = threading.Event()
            acquired = threading.Event()

            def second_run() -> None:
                os.close(check.lock_build_dir(build_dir, waiting.set))
                acquired.set()

            thread = threading.Thread(target=second_run)
            thread.start()
            self.assertTrue(waiting.wait(5))
            self.assertFalse(acquired.is_set())
            os.close(first)
            thread.join(5)
            self.assertTrue(acquired.is_set())

    def test_a_filesystem_without_directory_locks_leaves_runs_unserialized(self) -> None:
        refused = OSError(errno.EBADF, "Bad file descriptor")
        with (
            tempfile.TemporaryDirectory() as scratch,
            mock.patch.object(check.fcntl, "flock", side_effect=refused),
        ):
            build_dir = os.path.join(scratch, "build")
            lock = check.lock_build_dir(build_dir, lambda: self.fail("waited without a lock"))
            self.assertIsNone(lock)
            self.assertTrue(os.path.isdir(build_dir))


class NinjaFilterTest(unittest.TestCase):
    def test_progress_becomes_status_and_noise_is_dropped(self) -> None:
        console = RecordingConsole()
        feed_all(
            check.NinjaFilter(console, "build", ""),
            "ninja: Entering directory `build'\n"
            "ninja: entering directory 'build'\n"
            "HAX_NINJA_STATUS [1/2] Compiling C object a.c.o\n"
            "../src/a.c:1:2: warning: unused\n"
            "ninja: no work to do.\n"
            "ninja: nothing to do\n",
        )
        self.assertEqual(console.statuses, ["build [1/2] Compiling C object a.c.o"])
        self.assertEqual(console.lines, ["../src/a.c:1:2: warning: unused"])

    def test_successful_reconfigure_relays_only_meson_diagnostics(self) -> None:
        console = RecordingConsole()
        ninja = check.NinjaFilter(console, "build", " (build-asan)")
        feed_all(ninja, RECONFIGURE_OUTPUT + "HAX_NINJA_STATUS [1/146] Generating version.h\n")
        self.assertEqual(
            console.lines,
            [
                "../tests/meson.build:220: WARNING: probe warning",
                "../my src/meson.build:2:4: DEPRECATION: probe deprecation",
                "WARNING: Broken features used:",
                " * 1.1.0: {'feature'}",
                "result: reconfigure OK (build-asan)",
            ],
        )
        self.assertEqual(
            console.statuses,
            ["build [0/1] Regenerating build files", "build [1/146] Generating version.h"],
        )

    def test_reconfigure_ending_the_run_reports_on_finish(self) -> None:
        console = RecordingConsole()
        ninja = check.NinjaFilter(console, "build", "")
        feed_all(ninja, RECONFIGURE_OUTPUT)
        self.assertEqual(console.lines, [])
        ninja.finish(True)
        self.assertEqual(console.lines[-1], "result: reconfigure OK")

    def test_failed_reconfigure_relays_all_its_output(self) -> None:
        console = RecordingConsole()
        ninja = check.NinjaFilter(console, "build", "")
        failure = (
            "HAX_NINJA_STATUS [0/1] Regenerating build files\n"
            "The Meson build system\n"
            "../tests/meson.build:221:7: ERROR: Expecting rparen got eof.\n"
            "FAILED: [code=1] build.ninja\n"
            "ninja: error: rebuilding 'build.ninja': subcommand failed\n"
        )
        feed_all(ninja, failure)
        ninja.finish(False)
        self.assertEqual(console.lines, failure.splitlines()[1:])


class BufferTest(unittest.TestCase):
    def test_relays_diagnostics_on_success_and_everything_on_failure(self) -> None:
        output = ["The Meson build system", "../meson.build:3: WARNING: probe warning"]
        for succeeded, relayed in ((True, output[1:]), (False, output)):
            console = RecordingConsole()
            buffer = check.Buffer(console)
            for line in output:
                buffer.feed(line)
            buffer.finish(succeeded)
            self.assertEqual(console.lines, relayed)


RECONFIGURE_OUTPUT = """\
HAX_NINJA_STATUS [0/1] Regenerating build files
Cleaning... 0 files.
The Meson build system
Version: 1.12.1
Dependency libcurl for host machine found: YES 8.7.1 (cached)
../tests/meson.build:220: WARNING: probe warning
../my src/meson.build:2:4: DEPRECATION: probe deprecation
Build targets in project: 143
WARNING: Broken features used:
 * 1.1.0: {'feature'}

hax 0.7.0

  User defined options
    b_sanitize: address,undefined

Found ninja-1.13.2 at /opt/homebrew/bin/ninja
"""

MESON_OUTPUT = """\
1/5 demo:pass     OK              0.01s
2/5 demo:grp/fail FAIL            0.01s   exit status 1
>>> MESON_TEST_ITERATION=1 /b/fail
――――――――― ✀  ―――――――――
stderr:
Ok: 3
x.c:3: error: bad
――――――――――――――――――――――

3/5 demo:skip77   SKIP            0.01s   exit status 77
4/5 demo:caseskip OK              0.01s
demo:slow time out (After 1 seconds)
5/5 demo:slow     TIMEOUT         1.01s   killed by signal 15 SIGTERM
>>> MESON_TEST_ITERATION=1 /b/slow


Summary of Failures:

2/5 demo:grp/fail FAIL            0.01s   exit status 1
5/5 demo:slow     TIMEOUT         1.01s   killed by signal 15 SIGTERM

Ok:                2
Fail:              1

Full log written to /b/meson-logs/testlog.txt
"""


class MesonTestFilterTest(unittest.TestCase):
    def test_relays_failures_with_logs_and_drops_the_trailer(self) -> None:
        console = RecordingConsole()
        feed_all(check.MesonTestFilter(console), MESON_OUTPUT)
        self.assertEqual(
            console.lines,
            [
                "2/5 demo:grp/fail FAIL            0.01s   exit status 1",
                ">>> MESON_TEST_ITERATION=1 /b/fail",
                "――――――――― ✀  ―――――――――",
                "stderr:",
                "Ok: 3",
                "x.c:3: error: bad",
                "――――――――――――――――――――――",
                "",
                "demo:slow time out (After 1 seconds)",
                "5/5 demo:slow     TIMEOUT         1.01s   killed by signal 15 SIGTERM",
                ">>> MESON_TEST_ITERATION=1 /b/slow",
            ],
        )
        self.assertEqual(
            console.statuses,
            [
                "test [1/5] pass",
                "test [2/5] grp/fail",
                "test [3/5] skip77",
                "test [4/5] caseskip",
                "test [5/5] slow",
            ],
        )

    def test_relays_a_log_between_ascii_rules_verbatim(self) -> None:
        console = RecordingConsole()
        log = [
            "1/1 hax:buf FAIL 0.01s   exit status 1",
            "------- 8< -------",
            "---",
            "Summary of Failures:",
            "",
            "x.c:3: error: bad",
            "------------------",
        ]
        feed_all(check.MesonTestFilter(console), "\n".join(log) + "\n\nOk:  0\nFail:  1\n")
        self.assertEqual(console.lines, log)

    def test_relays_meson_errors_in_the_trailer(self) -> None:
        console = RecordingConsole()
        feed_all(
            check.MesonTestFilter(console),
            "Ok:  1\nFail:  0\n\nFull log written to testlog.txt\nERROR: cannot write junit\n",
        )
        self.assertEqual(console.lines, ["ERROR: cannot write junit"])

    def test_success_relays_nothing(self) -> None:
        console = RecordingConsole()
        feed_all(
            check.MesonTestFilter(console),
            "1/1 hax:buf OK 0.01s\n\nOk:  1\nFail:  0\n\nFull log written to testlog.txt\n",
        )
        self.assertEqual(console.lines, [])


class ClangTidyFilterTest(unittest.TestCase):
    def test_drops_invocations_and_counts_but_keeps_findings(self) -> None:
        console = RecordingConsole()
        feed_all(
            check.ClangTidyFilter(console, "/llvm/clang-tidy"),
            "Running clang-tidy in 10 threads for 2 files out of 286 in compilation database ...\n"
            f"[ 1/2][0.1s] /llvm/clang-tidy -p=build -quiet {ROOT}/src/buf.c\n"
            "12 warnings generated.\n"
            "\n"
            "/llvm/clang-tidy -p=build -quiet /elsewhere/x.c\n"
            "../src/x.c:3:1: error: macro replacement list [bugprone-macro-parentheses]\n"
            "1 warning and 1 error generated.\n"
            "Error while processing /elsewhere/x.c.\n",
        )
        self.assertEqual(
            console.lines,
            [
                "../src/x.c:3:1: error: macro replacement list [bugprone-macro-parentheses]",
                "Error while processing /elsewhere/x.c.",
            ],
        )
        self.assertEqual(len(console.statuses), 2)
        self.assertTrue(console.statuses[0].startswith("lint clang-tidy [1/2] "))
        self.assertTrue(console.statuses[0].endswith("src/buf.c"))


class DropTest(unittest.TestCase):
    def test_drops_ty_tallies_but_keeps_findings(self) -> None:
        console = RecordingConsole()
        feed_all(
            check.Drop(console, check.TY_SUMMARY_RE),
            "All checks passed!\n"
            "x.py:4:12: error[invalid-return-type] Found 1 diagnostic in this line\n"
            "Found 1 diagnostic\n"
            "Found 2 diagnostics\n",
        )
        self.assertEqual(
            console.lines, ["x.py:4:12: error[invalid-return-type] Found 1 diagnostic in this line"]
        )


def testlog_entry(
    name: str, result: str, duration: float = 0.5, **output: str
) -> dict[str, object]:
    return {
        "name": f"hax:{name}",
        "result": result,
        "duration": duration,
        **output,
    }


class TestSummaryTest(unittest.TestCase):
    def read(self, *entries: dict[str, object], tail: str = "") -> list[check.TestResult]:
        with tempfile.TemporaryDirectory() as scratch:
            log = Path(scratch, "testlog.json")
            records = "".join(json.dumps(e) + "\n" for e in entries) + tail
            log.write_text(records, encoding="utf-8")
            return check.read_testlog(log, lambda text: text.removeprefix("../"))

    def test_reads_skipped_cases_from_both_streams(self) -> None:
        results = self.read(
            testlog_entry("tools/bash", "OK", stdout="noise\n", stderr="../t.c:9: skip: no tty\n"),
            testlog_entry("e2e/repl", "SKIP", stderr="SKIP: tmux not found\n"),
            testlog_entry("io", "OK", stderr="../my src/io.c:4: skip: no pipe\n"),
        )
        self.assertEqual(results[0].skips, ["skip: no tty (t.c:9)"])
        self.assertEqual(results[1].skips, ["skip: tmux not found"])
        self.assertEqual(results[2].skips, ["skip: no pipe (my src/io.c:4)"])

    def test_full_run_lists_only_noteworthy_tests(self) -> None:
        results = self.read(
            testlog_entry("buf", "OK"),
            testlog_entry("tools/bash", "OK", 1.834, stderr="t.c:9: skip: no tty\n"),
            testlog_entry("e2e/repl", "SKIP", 0.02, stderr="SKIP: tmux not found\n"),
        )
        self.assertEqual(
            check.test_summary(results, 0, False, "scripts/check.py test", ""),
            [
                "skip    e2e/repl    0.02s",
                "        skip: tmux not found",
                "ok      tools/bash  1.83s",
                "        skip: no tty (t.c:9)",
                "tests OK: 2 passed, 1 skipped",
            ],
        )

    def test_selected_run_lists_every_test(self) -> None:
        results = self.read(testlog_entry("buf", "OK", 0.01), testlog_entry("io", "OK", 0.02))
        self.assertEqual(
            check.test_summary(results, 0, True, "scripts/check.py test", " (build-asan)"),
            ["ok      buf  0.01s", "ok      io   0.02s", "tests OK (build-asan): 2 passed"],
        )

    def test_failed_run_ends_with_a_rerun_command(self) -> None:
        results = self.read(
            testlog_entry("buf", "OK"),
            testlog_entry("e2e/repl", "TIMEOUT", 60.0),
            testlog_entry("tools/bash", "FAIL", 0.1),
        )
        self.assertEqual(
            check.test_summary(results, 1, False, "BUILD_DIR=b scripts/check.py test", ""),
            [
                "timeout e2e/repl    60.00s",
                "fail    tools/bash  0.10s",
                "tests FAILED: 2 failed, 1 passed",
                "rerun: BUILD_DIR=b scripts/check.py test e2e/repl tools/bash",
            ],
        )

    def test_meson_dying_mid_run_fails_despite_passing_entries(self) -> None:
        results = self.read(testlog_entry("buf", "OK", 0.01), tail='{"name": "hax:io", "res')
        self.assertEqual(
            check.test_summary(results, -9, False, "scripts/check.py test", ""),
            ["tests FAILED: 1 passed; meson test exited with status -9"],
        )


class SignalingSink(check.Sink):
    """On the command's first line, its pid, sends signum here, and to the command if to_command."""

    def __init__(self, signum: int, to_command: bool) -> None:
        self.signum = signum
        self.to_command = to_command
        self.lines: list[str] = []

    def feed(self, line: str) -> None:
        self.lines.append(line)
        if len(self.lines) == 1:
            if self.to_command:
                os.kill(int(line), self.signum)
            os.kill(os.getpid(), self.signum)


# Prints its pid, then on SIGINT or SIGTERM reports which and exits successfully.
STOPS_CLEANLY = """\
import os, signal, sys, time
def stop(signum, _):
    print(f"stopping on {signal.Signals(signum).name}", flush=True)
    sys.exit(0)
signal.signal(signal.SIGINT, stop)
signal.signal(signal.SIGTERM, stop)
print(os.getpid(), flush=True)
time.sleep(10)
"""


class RunTest(unittest.TestCase):
    def run_stopped(self, sink: SignalingSink) -> None:
        console = check.Console(check.Mode.COMPACT, "", io.StringIO(), io.StringIO())
        check.run(console, [sys.executable, "-c", STOPS_CLEANLY], sink)

    def test_interrupt_waits_for_the_command_then_stops_even_on_success(self) -> None:
        # The terminal interrupts the whole process group.
        sink = SignalingSink(signal.SIGINT, to_command=True)
        with self.assertRaises(KeyboardInterrupt):
            self.run_stopped(sink)
        self.assertEqual(sink.lines[1:], ["stopping on SIGINT"])

    def test_termination_of_this_process_alone_reaches_the_command(self) -> None:
        sink = SignalingSink(signal.SIGTERM, to_command=False)
        with self.assertRaises(SystemExit) as stopped:
            self.run_stopped(sink)
        self.assertEqual(stopped.exception.code, 128 + signal.SIGTERM)
        self.assertEqual(sink.lines[1:], ["stopping on SIGTERM"])


if __name__ == "__main__":
    unittest.main()
