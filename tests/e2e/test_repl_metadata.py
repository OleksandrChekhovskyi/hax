#!/usr/bin/env python3
"""Waiting for model metadata that is still being fetched: /session waits behind a spinner that Esc
cancels, rather than printing rows the metadata would change."""

from __future__ import annotations

import contextlib
import http.server
import json
import threading
from collections.abc import Generator

import harness


class _Listing:
    """An Anthropic-style model listing on a free loopback port, held until `release` is set: a
    remote API that reports each model's context window, as hax probes it after startup."""

    def __init__(self) -> None:
        self.release = threading.Event()
        listing = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                if not self.path.startswith("/v1/models"):
                    self.send_error(404)
                    return
                listing.release.wait(timeout=30)
                model = {"id": "m", "type": "model", "max_input_tokens": 200000}
                data = json.dumps({"data": [model], "has_more": False}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def log_message(self, format: str, *args: object) -> None:
                pass

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True


@contextlib.contextmanager
def held_listing() -> Generator[tuple[_Listing, harness.Terminal]]:
    """hax at its prompt with the model probe held in flight."""
    listing = _Listing()
    threading.Thread(target=listing.server.serve_forever, daemon=True).start()
    try:
        term = harness.Terminal(
            "",
            extra_env={
                "HAX_PROVIDER": "anthropic-compatible",
                "HAX_ANTHROPIC_BASE_URL": f"http://127.0.0.1:{listing.server.server_address[1]}/v1",
                "HAX_MODEL": "m",
            },
        )
        term.wait_for("❯")
        yield listing, term
    finally:
        listing.release.set()
        listing.server.shutdown()


def test_session_waits() -> None:
    """Esc abandons the wait without printing rows; once the metadata lands, the context row shows
    the probed window."""
    with held_listing() as (listing, term):
        term.type("/session")
        term.send("Enter")
        term.wait_for("fetching model metadata...")
        # The first Esc requests a pause and the second the abort that ends the wait.
        term.send("Escape")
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


harness.main(globals())
