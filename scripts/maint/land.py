#!/usr/bin/env python3
"""Fast-forward master onto the current branch once its CI run is green.

Usage: scripts/maint/land.py [-t seconds] [-y]

The branch is never switched, and the remote moves before the local ref: a rejected push leaves the
local one untouched, whereas the reverse order would need a manual rollback.

Landing is confirmed, at the prompt or by -y, before the CI wait, so the wait can run unattended.
Without a terminal and without -y, the run is a dry run.

Exit status: 0 landed, 2 usage or environment error, 5 the repository is not in a landable state, 6
the landing was not confirmed. A CI verdict short of green passes through from ci_wait unchanged, so
1, 3, and 4 keep the meanings given there.
"""

from __future__ import annotations

import argparse
import io
import os
import shutil
import subprocess
import sys
from pathlib import Path
from typing import NoReturn

import ci_wait
from ci_wait import ANSI_GREEN, ANSI_RED, Repo, paint

REMOTE: str = ci_wait.PUSH_REMOTE
TARGET: str = "master"
CONFIRM_LOG_LIMIT: int = 10
DEFAULT_TIMEOUT_SECONDS: int = 1800

NOT_LANDABLE: int = 5
NOT_CONFIRMED: int = 6


def refuse(message: str) -> NoReturn:
    print(f"{paint('error:', ANSI_RED, sys.stderr)} {message}", file=sys.stderr)
    sys.exit(NOT_LANDABLE)


def git(*args: str) -> str:
    """Run a git command that is expected to succeed, returning its trimmed output."""
    proc = subprocess.run(("git", *args), capture_output=True, text=True, check=False)
    if proc.returncode != 0:
        refuse(f"git {' '.join(args)} failed: {proc.stderr.strip()}")
    return proc.stdout.strip()


def git_succeeds(*args: str) -> bool:
    """Whether a git command exits zero, for the ones asked as questions."""
    return (
        subprocess.run(("git", *args), capture_output=True, text=True, check=False).returncode == 0
    )


def rev_parse(ref: str) -> str | None:
    """Resolve a ref, or None where it does not exist."""
    proc = subprocess.run(
        ("git", "rev-parse", "--verify", "--quiet", ref),
        capture_output=True,
        text=True,
        check=False,
    )
    return proc.stdout.strip() or None


def is_ancestor(earlier: str, later: str) -> bool:
    return git_succeeds("merge-base", "--is-ancestor", earlier, later)


def gh_json(args: list[str], jq: str, env: dict[str, str] | None = None) -> str | None:
    """Run a gh query, returning its trimmed output or None if gh failed."""
    proc = subprocess.run(
        ("gh", *args, "--jq", jq),
        capture_output=True,
        text=True,
        env={**os.environ, **env} if env else None,
        check=False,
    )
    return proc.stdout.strip() if proc.returncode == 0 else None


def refuse_if_target_checked_out() -> None:
    """The final update-ref would move the target under a worktree that has it checked out, leaving
    that worktree's files behind its branch."""
    path = ""
    for line in git("worktree", "list", "--porcelain").splitlines():
        if line.startswith("worktree "):
            path = line[len("worktree ") :]
        elif line == f"branch refs/heads/{TARGET}":
            refuse(f"{TARGET} is checked out in {path}; move that worktree off {TARGET} first")


def refuse_if_pull_request_open(branch: str, repo: Repo) -> None:
    """A branch with an open pull request lands through it instead, so the merge honors the PR's
    strategy and required checks.

    gh pr list --head matches the branch name alone, so a fork's same-named branch would match too.
    The REST filter takes owner:branch, and the head repository is still compared, since one account
    can own both this repository and a fork of it. Passing the filter with -f lets gh encode a
    branch name holding & or #.
    """
    owner = repo.slug.split("/")[0]
    open_pr = gh_json(
        [
            "api",
            "--method",
            "GET",
            f"repos/{repo.slug}/pulls",
            *repo.api_host,
            "-f",
            "state=open",
            "-f",
            f"head={owner}:{branch}",
        ],
        "[.[] | select(.head.repo.full_name == env.HAX_REPO)] | .[0].number // empty",
        env={"HAX_REPO": repo.slug},
    )
    if open_pr is None:
        refuse("cannot query pull requests")
    if open_pr:
        refuse(
            f"{branch} has open pull request #{open_pr}; "
            f"land it with: gh pr merge --rebase {open_pr}"
        )


def confirm_landing(base: str, head: str, short_target: str, short_head: str) -> None:
    """Landing takes an explicit yes: -y up front, or an answer at the prompt. With no terminal to
    ask and no -y, report what would land and stop, so an unattended caller never lands by
    accident."""
    landing = int(git("rev-list", "--count", f"{base}..{head}"))
    interactive = sys.stdin.isatty()
    verb = "landing" if interactive else "would land"
    print(f"{verb} {landing} commit(s) onto {TARGET}:", file=sys.stderr)
    print(
        git("log", "--reverse", "--oneline", f"--max-count={CONFIRM_LOG_LIMIT}", f"{base}..{head}"),
        file=sys.stderr,
    )
    if landing > CONFIRM_LOG_LIMIT:
        print(f"  ... and {landing - CONFIRM_LOG_LIMIT} older", file=sys.stderr)

    transition = f"{TARGET} {short_target} -> {short_head} once CI is green"
    if not interactive:
        print(f"{transition}; re-run with -y to land", file=sys.stderr)
        sys.exit(NOT_CONFIRMED)

    print(f"{transition}. Proceed? [y/N] ", end="", file=sys.stderr, flush=True)
    try:
        answer = input()
    except EOFError:
        answer = ""
    if answer.strip() not in ("y", "Y", "yes", "YES"):
        print("aborted", file=sys.stderr)
        sys.exit(NOT_CONFIRMED)


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description=f"Fast-forward {TARGET} onto the current branch once CI is green.",
        allow_abbrev=False,
    )
    parser.add_argument(
        "-t",
        "--timeout",
        type=ci_wait.whole_seconds,
        default=DEFAULT_TIMEOUT_SECONDS,
        metavar="SECONDS",
        help="give up waiting on CI after this long (default: %(default)s)",
    )
    parser.add_argument(
        "-y", "--yes", action="store_true", help="land without asking for confirmation"
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    os.chdir(Path(__file__).resolve().parent.parent)

    if shutil.which("gh") is None:
        print(
            f"{paint('error:', ANSI_RED, sys.stderr)} gh not found; install the GitHub CLI",
            file=sys.stderr,
        )
        return 2

    branch = git("rev-parse", "--abbrev-ref", "HEAD")
    if branch == "HEAD":
        refuse("HEAD is detached; land from a branch")
    if branch == TARGET:
        refuse(f"already on {TARGET}")
    if not git_succeeds("diff", "--quiet"):
        refuse("working tree has unstaged changes")
    if not git_succeeds("diff", "--cached", "--quiet"):
        refuse("index has staged changes")

    refuse_if_target_checked_out()

    repo = ci_wait.origin_repo()
    if repo is None:
        refuse(f"cannot tell which repository {REMOTE} points at")

    # Pushing to the target is for maintainers of the canonical repository; refuse anyone else now
    # rather than fail the push after the CI wait.
    facts = gh_json(
        ["repo", "view", repo.spec, "--json", "isFork,nameWithOwner,viewerPermission"],
        '[.isFork, .nameWithOwner, .viewerPermission] | map(tostring) | join(" ")',
    )
    if facts is None:
        refuse("cannot query the repository; check that gh is installed and authenticated")
    is_fork, repo_slug, permission = facts.split(" ")
    # The pull request query compares against the forge's spelling, which a remote URL may not use.
    repo = Repo(repo.host, repo_slug)
    if is_fork != "false":
        refuse(f"{repo_slug} is a fork; contribute through a pull request against upstream")
    if permission not in ("ADMIN", "MAINTAIN", "WRITE"):
        refuse(f"no write access to {repo_slug}; contribute through a pull request")

    refuse_if_pull_request_open(branch, repo)

    if not git_succeeds("fetch", "--quiet", REMOTE):
        refuse(f"cannot fetch from {REMOTE}")

    # Everything below speaks of this commit, not HEAD, which may move while confirmation waits.
    head = git("rev-parse", "HEAD")
    short_head = git("rev-parse", "--short", head)
    local_target = rev_parse(f"refs/heads/{TARGET}")
    if local_target is None:
        refuse(f"no local {TARGET} branch")
    remote_target = rev_parse(f"refs/remotes/{REMOTE}/{TARGET}")
    if remote_target is None:
        refuse(f"{REMOTE} has no {TARGET}")
    remote_branch = rev_parse(f"refs/remotes/{REMOTE}/{branch}")
    if remote_branch is None:
        refuse(f"{REMOTE} has no {branch}; push it first")

    # CI runs only what was pushed, so the branch must match its remote.
    if remote_branch != head:
        if is_ancestor(head, remote_branch):
            refuse(f"{REMOTE}/{branch} is ahead of {short_head}; pull first")
        elif is_ancestor(remote_branch, head):
            refuse(f"{short_head} is not on {REMOTE}/{branch}; push first")
        else:
            refuse(f"{branch} and {REMOTE}/{branch} have diverged")

    # A stale local target is fine, as the final update-ref fast-forwards it. Local commits the
    # remote lacks are not: landing would push them without CI.
    if local_target != remote_target:
        if is_ancestor(remote_target, local_target):
            refuse(f"local {TARGET} is ahead of {REMOTE}/{TARGET}; push it first")
        elif not is_ancestor(local_target, remote_target):
            refuse(f"{TARGET} and {REMOTE}/{TARGET} have diverged")

    short_target = git("rev-parse", "--short", remote_target)
    if remote_target == head:
        refuse(f"{TARGET} is already at {short_head}; nothing to land")
    if not is_ancestor(remote_target, head):
        refuse(f"{branch} is not a fast-forward of {TARGET}; rebase onto {TARGET} first")

    if not args.yes:
        confirm_landing(remote_target, head, short_target, short_head)

    status = ci_wait.wait_for_run(head, branch, args.timeout, repo)
    if status != ci_wait.Exit.GREEN:
        return status

    # Either may have changed during confirmation and the wait; recheck while refusing is free.
    refuse_if_target_checked_out()
    refuse_if_pull_request_open(branch, repo)

    # Push the confirmed, green commit rather than today's HEAD, leased against the base it was
    # measured from: a plain push would also accept a target moved to another ancestor, even back.
    push = subprocess.run(
        (
            "git",
            "push",
            "--quiet",
            f"--force-with-lease=refs/heads/{TARGET}:{remote_target}",
            REMOTE,
            f"{head}:refs/heads/{TARGET}",
        ),
        capture_output=True,
        text=True,
        check=False,
    )
    if push.returncode != 0:
        # Only a lease failure means the target moved; anything else is reported in git's words.
        if "stale info" in push.stderr:
            refuse(f"push to {REMOTE}/{TARGET} was rejected; it moved during the wait")
        if push.stderr.strip():
            print(push.stderr.strip(), file=sys.stderr)
        refuse(f"push to {REMOTE}/{TARGET} failed")

    # The compare-and-swap fails on any change to the local ref, including one that already put it
    # at the landed commit; only a ref that settled elsewhere needs reporting.
    if not git_succeeds("update-ref", f"refs/heads/{TARGET}", head, local_target):
        settled = rev_parse(f"refs/heads/{TARGET}")
        if settled != head:
            # The ref may hold someone's work, which a bare update-ref would drop.
            where = git("rev-parse", "--short", settled) if settled else "no commit"
            refuse(
                f"landed {short_head} on {REMOTE}/{TARGET}, "
                f"but local {TARGET} stands at {where}; reconcile it by hand"
            )

    print(f"{paint('✓ landed', ANSI_GREEN, sys.stdout)} {short_head} on {TARGET}")
    return 0


if __name__ == "__main__":
    # Line-buffered, so the verdict stays in order with errors on stderr.
    if isinstance(sys.stdout, io.TextIOWrapper):
        sys.stdout.reconfigure(line_buffering=True)
    try:
        status = main()
    except KeyboardInterrupt:
        status = 130
    try:
        sys.stdout.flush()
        sys.stderr.flush()
    except BrokenPipeError:
        devnull = os.open(os.devnull, os.O_WRONLY)
        os.dup2(devnull, sys.stdout.fileno())
        os.dup2(devnull, sys.stderr.fileno())
    sys.exit(status)
