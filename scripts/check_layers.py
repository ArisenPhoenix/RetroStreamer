#!/usr/bin/env python3
"""Check host and GUI includes against the library layout in docs/library-split-plan.md.

Every file maps to one library, and a library may only include the ones listed
for it. Prints each include that breaks that and exits 1 if there are any.
"""

import collections
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

# library -> libraries it may include. archstreamer_core is open to all.
ALLOWED = {
    "contracts": set(),
    "gst": set(),
    "emulator_ipc": set(),
    "gpu": {"contracts"},
    "audio": {"contracts", "gst"},
    "video": {"contracts", "gst", "audio", "gpu"},
    "input": {"contracts", "controller", "emulator_ipc"},
    "emulators": {"contracts", "gpu", "input", "emulator_ipc"},
    "catalog": {"contracts", "emulators"},
    "admin": {"contracts", "gpu", "audio", "video", "input", "emulators", "catalog"},
}
for _top in ("session", "lobby", "host"):
    ALLOWED[_top] = set(ALLOWED) | {"controller"}
# The GUI runs host_runner as a separate process and never uses its internals.
ALLOWED["gui"] = {"admin", "catalog", "controller"}

# First match wins. Paths are relative to src/ or include/.
RULES = [
    (r"client/(sdl2_)?controller_(backend|manager)", "controller"),
    (r"gui/|tools/archstreamer_gui\.", "gui"),
    (r"host/contracts/", "contracts"),
    (r"host/video/gst/", "gst"),
    (r"host/emulator_ipc/", "emulator_ipc"),
    (r"host/gpu/", "gpu"),
    (r"host/audio/", "audio"),
    (r"host/video/", "video"),
    (r"host/input/", "input"),
    (r"host/emulators/", "emulators"),
    (r"host/catalog/", "catalog"),
    (r"host/admin/", "admin"),
    (r"host/lobby/", "lobby"),
    (r"host/host_app\.", "host"),
    # Sessions plus the stores, stream policy and launch code only they need.
    (r"host/", "session"),
]


def library(path):
    return next((lib for pattern, lib in RULES if re.match(pattern, path)), None)


def main():
    violations = collections.defaultdict(list)
    lines = collections.Counter()
    for base, folder in (("src", "host"), ("include", "host"), ("src", "gui"), ("src", "tools")):
        for path in sorted((ROOT / base / folder).rglob("*")):
            if path.suffix not in {".c", ".cpp", ".hpp"}:
                continue
            owner = library(path.relative_to(ROOT / base).as_posix())
            if owner is None:
                continue  # a command-line tool
            text = path.read_text(encoding="utf-8", errors="replace")
            lines[owner] += text.count("\n")
            for include in re.findall(r'^\s*#include "([^"]+)"', text, re.M):
                used = library(include)
                if used and used != owner and used not in ALLOWED[owner]:
                    violations[owner, used].append(f"{path.relative_to(ROOT)} -> {include}")
    if "-v" in sys.argv:
        for name in ALLOWED:
            print(f"{name:13} {lines[name]:6} lines")
    for (owner, used), found in sorted(violations.items()):
        print(f"{owner} must not include {used}:")
        for item in found:
            print(f"  {item}")
    total = sum(map(len, violations.values()))
    print(f"{total} layering violation(s)")
    return 1 if total else 0


if __name__ == "__main__":
    sys.exit(main())
