#!/usr/bin/env python3
"""Check host includes against the library layout in docs/library-split-plan.md.

Every host file maps to one library, and a library may only include the ones
listed for it. Prints each include that breaks that and exits 1 if there are any.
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
}
ALLOWED["host"] = set(ALLOWED) | {"controller"}

# First match wins. Paths are relative to src/ or include/.
RULES = [
    (r"client/(sdl2_)?controller_(backend|manager)", "controller"),
    (r"host/contracts/", "contracts"),
    (r"host/client/client_info", "contracts"),
    (r"host/video/gst/", "gst"),
    (r"host/console/(retroarch_netcmd|nds/melonds_ctrl_client)", "emulator_ipc"),
    (r"host/hardware/gpu_", "gpu"),
    (r"host/audio/", "audio"),
    (r"host/video/", "video"),
    (r"host/virtual/|host/hardware/platform_host_pad|host/platform/host_pad", "input"),
    (r"host/console/launch_content", "host"),
    (r"host/console/(game_catalog|catalog_|game_config)", "catalog"),
    (r"host/(db/game_meta|save_manager|user/user_credentials)", "catalog"),
    (r"host/console/|host/platform/default_save_profile", "emulators"),
    (r"host/", "host"),
]


def library(path):
    return next((lib for pattern, lib in RULES if re.match(pattern, path)), None)


def main():
    violations = collections.defaultdict(list)
    lines = collections.Counter()
    for base in ("src", "include"):
        for path in sorted((ROOT / base / "host").rglob("*")):
            if path.suffix not in {".c", ".cpp", ".hpp"}:
                continue
            owner = library(path.relative_to(ROOT / base).as_posix())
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
