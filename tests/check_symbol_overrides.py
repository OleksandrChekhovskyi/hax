#!/usr/bin/env python3
"""Fail when a test's object file defines a global symbol the hax library also defines.

A test that redefines a library function or object to stub it depends on the linker preferring
the test's copy: static archives skip the library's object, ELF interposition hands the library
the test's definition, and macOS's two-level namespace ignores it altogether. Tests replace
collaborators through seams their modules expose instead.

Object files rather than executables, because a position-independent executable that reads a
library's data object holds a copy of it, which `nm` lists as defined there.

Names starting with two underscores are reserved for the implementation, whose generated symbols
may coincide across objects, such as OpenBSD's RETGUARD cookies; macOS's leading underscore keeps
them in that range.

Usage: check_symbol_overrides.py STAMP LIBRARY OBJECT...
Writes STAMP when no object redefines a library symbol.
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path


def defined_globals(paths: list[str]) -> list[tuple[str, str]]:
    """(file, symbol) for each global symbol the files define. Given several files or an archive,
    nm heads each file's listing with a one-field `name:` line; undefined symbols print without
    an address. Archive members are attributed to the archive."""
    listing = subprocess.run(
        ["nm", "-g", *paths], capture_output=True, encoding="utf-8", check=True
    ).stdout
    current = paths[0]
    defined = []
    for line in listing.splitlines():
        fields = line.split()
        if len(fields) == 1 and fields[0].endswith(":") and fields[0][:-1] in paths:
            current = fields[0][:-1]
        elif len(fields) == 3:
            defined.append((current, fields[2]))
    return defined


def main() -> int:
    stamp, library, *objects = sys.argv[1:]
    exported = {symbol for _, symbol in defined_globals([library])}
    overrides = sorted(
        (path, symbol)
        for path, symbol in defined_globals(objects)
        if symbol in exported and not symbol.startswith("__")
    )
    for path, symbol in overrides:
        print(f"{path}: redefines library symbol {symbol}; replace it through a seam instead")
    if overrides:
        return 1
    Path(stamp).touch()
    return 0


if __name__ == "__main__":
    sys.exit(main())
