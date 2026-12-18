#!/usr/bin/env python3
"""Effort selection on llama-server models, whose levels come from each model's /props: a model
whose chat template can only switch thinking off offers "none" beside the default through /effort
alone, and a model picked from a router's list offers its own levels."""

from __future__ import annotations

import http.server
import json
import threading
import urllib.parse
from typing import Any

import harness

# A Qwen3-style template that reads enable_thinking but renders no effort levels.
TOGGLE_PROPS = {
    "default_generation_settings": {"n_ctx": 32768},
    "chat_template": "{%- if enable_thinking is defined and enable_thinking is false %}{% endif %}",
    "chat_template_caps": {"reasoning_effort_levels": []},
}

# A Qwen4-style template that also renders effort levels.
LEVELS_PROPS = {**TOGGLE_PROPS, "chat_template_caps": {"reasoning_effort_levels": ["low", "high"]}}


class LlamaServer:
    """llama-server on a free loopback port, serving each model's props from /props?model=. With
    `router`, the listing marks every model loaded, as a router does; otherwise it lists one."""

    def __init__(self, models: dict[str, dict[str, Any]], router: bool = False) -> None:
        entries = [
            {"id": id, **({"status": {"value": "loaded"}} if router else {})} for id in models
        ]
        listing = json.dumps({"data": entries}).encode()
        first = next(iter(models))

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self) -> None:
                url = urllib.parse.urlparse(self.path)
                if url.path == "/v1/models":
                    body = listing
                elif url.path == "/props":
                    model = urllib.parse.parse_qs(url.query).get("model", [first])[0]
                    body = json.dumps(models[model]).encode()
                else:
                    self.send_error(404)
                    return
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, format: str, *args: object) -> None:
                pass

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.server.daemon_threads = True
        self.env = {
            "HAX_PROVIDER": "llama.cpp",
            "HAX_LLAMACPP_BASE_URL": f"http://127.0.0.1:{self.server.server_address[1]}/v1",
        }

    def __enter__(self) -> LlamaServer:
        threading.Thread(
            target=self.server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True
        ).start()
        return self

    def __exit__(self, *exc: object) -> None:
        self.server.shutdown()


def test_toggle_only_model() -> None:
    """/effort lists "none" alone beside the default. /model then asks nothing: this server
    serves one model, so the effort picker was all /model would show."""
    with LlamaServer({"local": TOGGLE_PROPS}) as server:
        term = harness.Terminal("", extra_env=server.env)
        term.wait_for("❯")

        term.type("/effort")
        term.wait_for("❯ /effort")
        term.send("Enter")
        term.expect_screen(
            """
            ▌ hax › llama.cpp · local
            ▌ ctrl-d quit · try /help

            ▌ /effort

            select reasoning effort

            ⌕ type to search 2 items

            → default
              none

              Let the provider choose the reasoning effort
            """
        )
        term.send("Down", "Enter")
        term.wait_for("❯")

        term.type("/model")
        term.wait_for("❯ /model")
        term.send("Enter")
        term.expect_screen(
            """
            ▌ hax › llama.cpp · local
            ▌ ctrl-d quit · try /help

            ▌ /effort

            ▌ hax › llama.cpp · local · none
            ▌ ctrl-d quit · try /help

            ▌ /model

            ▌ hax › llama.cpp · local · none
            ▌ ctrl-d quit · try /help

            ❯
            """
        )


def test_router_pick_offers_its_levels() -> None:
    """The effort picker that follows a pick from the router's list offers the picked model's
    levels, not those of the model running before."""
    models = {"toggle": TOGGLE_PROPS, "levels": LEVELS_PROPS}
    with LlamaServer(models, router=True) as server:
        term = harness.Terminal("", extra_env={**server.env, "HAX_MODEL": "toggle"})
        term.wait_for("❯")

        term.type("/model")
        term.wait_for("❯ /model")
        term.send("Enter")
        term.wait_for("select a model")
        term.type("levels")
        term.send("Enter")
        term.expect_screen(
            """
            ▌ hax › llama.cpp · toggle
            ▌ ctrl-d quit · try /help

            ▌ /model

            select reasoning effort

            ⌕ type to search 4 items

            → default
              none
              low
              high

              Let the provider choose the reasoning effort
            """
        )


harness.main(globals())
