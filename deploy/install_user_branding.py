#!/usr/bin/env python3
"""Install the ArchStreamer launcher and icons, for runs from the build tree.

    install_user_branding.py [BINARY]            for the current user
    install_user_branding.py --system [BINARY]   for every account (asks for admin rights)
    install_user_branding.py --repair [BINARY]   only if the current launcher is broken

The GUI runs --repair when it starts, so updates and new accounts get a working launcher.
"""

from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(_ROOT / "scripts"))
sys.path.insert(0, str(Path(__file__).resolve().parent))
from linux_launcher import install_launcher, repair_launcher  # noqa: E402
from scriptutil import repo_root, require_linux, which  # noqa: E402


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    p.add_argument(
        "binary",
        nargs="?",
        type=Path,
        default=None,
        help="Path to archstreamer_gui (default: build/archstreamer_gui or PATH)",
    )
    how = p.add_mutually_exclusive_group()
    how.add_argument("--system", action="store_true", help="Install for every account")
    how.add_argument("--repair", action="store_true", help="Do nothing if the launcher works")
    return p.parse_args()


def _resolve_binary(root: Path, explicit: Path | None) -> Path:
    if explicit is not None:
        binary = explicit.expanduser()
        if not binary.is_file():
            raise SystemExit(f"Binary not found: {binary}")
        return binary.resolve()
    built = root / "build" / "archstreamer_gui"
    if built.is_file() and os.access(built, os.X_OK):
        return built.resolve()
    found = which("archstreamer_gui")
    if found:
        return Path(found).resolve()
    raise SystemExit("archstreamer_gui was not found; pass its path")


def main() -> int:
    args = parse_args()
    require_linux()
    root = repo_root(Path(__file__))
    binary = _resolve_binary(root, args.binary)
    if args.repair:
        repair_launcher(root, binary)
        return 0
    install_launcher(root, binary, "system" if args.system else "user")
    print("Quit ArchStreamer fully and start it again to see the icon.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
