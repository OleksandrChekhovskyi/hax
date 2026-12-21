#!/usr/bin/env python3
"""Markdown links at the configured display width and the terminal's own autowrap edge."""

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


def test_link_in_table_on_wide_terminal() -> None:
    term = harness.Terminal(
        r"""
        text | Section | Status |\n|---|---|\n
        text | [Quick Start Tips](https://example.org/tips) | Published yesterday |\n
        end-turn
        """,
        extra_env={"HAX_DISPLAY_WIDTH": "48"},
        size=(100, 16),
    )
    term.wait_for("❯")
    term.type("go")
    term.send("Enter")
    term.expect_screen(
        """
        ▌ hax › mock · mock-model
        ▌ ctrl-d quit · try /help

        ▌ go

        • Section: [Quick Start Tips]
          (https://example.org/tips)
          Status: Published yesterday

        {*}s

        ❯
        """
    )


if __name__ == "__main__":
    harness.main(globals())
