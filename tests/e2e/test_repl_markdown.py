#!/usr/bin/env python3
"""Markdown replies laid out against the terminal's own autowrap: a link target too long for any
row goes on from where it starts, and text after it fills the row the terminal wrapped it onto."""

import harness


def test_long_link_target() -> None:
    term = harness.Terminal(
        """
        text Some text before [a link label](https://example.com/a/very/long/path/that/cannot/fit)
        space
        text and more words that fill the row it wraps onto.
        end-turn
        """,
        size=(50, 16),
    )
    term.wait_for("❯")
    term.type("go")
    term.send("Enter")
    term.expect_screen(
        """
        ▌ hax › mock · mock-model
        ▌ ctrl-d quit · try /help

        ▌ go

        Some text before [a link label](https://example.co
        m/a/very/long/path/that/cannot/fit) and more
        words that fill the row it wraps onto.

        {*}s

        ❯
        """
    )


if __name__ == "__main__":
    harness.main(globals())
