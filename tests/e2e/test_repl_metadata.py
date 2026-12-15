#!/usr/bin/env python3
"""Waiting for model metadata that is still being fetched: /session and a send wait behind a
spinner that Esc cancels, rather than acting on metadata about to change."""

from __future__ import annotations

import contextlib
from collections.abc import Generator

import harness


@contextlib.contextmanager
def held_listing() -> Generator[tuple[harness.ModelListing, harness.Terminal]]:
    """hax at its prompt with the model probe held in flight."""
    with harness.ModelListing({"id": "m", "type": "model", "max_input_tokens": 200000}) as listing:
        term = harness.Terminal("", extra_env=listing.env)
        term.wait_for("❯")
        yield listing, term


def test_session_waits() -> None:
    """Esc abandons the wait without printing rows; once the metadata lands, the context row shows
    the probed window."""
    with held_listing() as (listing, term):
        term.type("/session")
        term.send("Enter")
        term.wait_for("fetching model metadata...")
        term.send("Escape")
        # Well inside the five-second metadata budget, so only the Esc can have ended the wait.
        term.expect_screen(
            """
            ▌ hax › anthropic-compatible · m
            ▌ ctrl-d quit · try /help

            ▌ /session

            [interrupted]

            ❯
            """,
            timeout=2,
        )

        listing.release.set()
        term.type("/session")
        term.send("Enter")
        term.expect_screen(
            """
            ▌ hax › anthropic-compatible · m
            ▌ ctrl-d quit · try /help

            ▌ /session

            [interrupted]

            ▌ /session

              session       not recorded
              provider      anthropic-compatible · m

              context       ? / 200k

            ❯
            """
        )


def test_send_waits() -> None:
    """Esc during the wait before a request returns the prompt to the editor unsent."""
    with held_listing() as (listing, term):
        term.type("hello")
        term.send("Enter")
        term.wait_for("fetching model metadata...")
        term.send("Escape")
        term.expect_screen(
            """
            ▌ hax › anthropic-compatible · m
            ▌ ctrl-d quit · try /help

            ▌ hello

            [interrupted]

            message not sent — press Enter to send it

            ❯ hello
            """,
            timeout=2,
        )
        harness.expect(listing.messages_requests == 0, "no request reached the provider")


harness.main(globals())
