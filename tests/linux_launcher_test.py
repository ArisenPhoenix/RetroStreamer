#!/usr/bin/env python3
"""The launcher repair: leaves a working one alone and replaces a broken one."""

import os
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "deploy"))
import linux_launcher as launcher  # noqa: E402


def check(ok, what):
    if not ok:
        raise SystemExit(f"FAIL: {what}")


with tempfile.TemporaryDirectory() as tmp:
    home, system = Path(tmp) / "home", Path(tmp) / "system"
    os.environ["XDG_DATA_HOME"] = str(home)
    os.environ["XDG_DATA_DIRS"] = str(system)
    gui = Path(tmp) / "a dir" / "archstreamer_gui"
    other = Path(tmp) / "other_gui"
    gui.parent.mkdir()
    for program in (gui, other):
        program.write_text("#!/bin/sh\n")
        program.chmod(0o755)
    shared = system / "applications" / f"{launcher.APP_ID}.desktop"
    own = home / "applications" / shared.name

    def shared_entry(program, icon):
        shared.parent.mkdir(parents=True, exist_ok=True)
        shared.write_text(f"[Desktop Entry]\nExec={program}\nIcon={icon}\n[Desktop Action x]\nExec=/no\n")

    check(launcher.repair_launcher(ROOT, gui), "a missing launcher is installed")
    check(not launcher.launcher_problem(), f"and works: {launcher.launcher_problem()}")
    check(not launcher.repair_launcher(ROOT, gui), "a working one is left alone")
    check(f'Exec="{gui}"\n' in own.read_text(), "a path with a space is quoted")

    own.unlink()
    shared_entry(other, "/gone/icon.svg")
    check("icon that is missing" in launcher.launcher_problem(), "a dead icon path is noticed")
    check(launcher.repair_launcher(ROOT, gui), "and repaired")
    check(str(other) in own.read_text(), "still starting the same program")
    check("/gone/" in shared.read_text(), "without touching the shared launcher")

    own.unlink()
    shared_entry("/gone/gui", launcher.ICON_NAME)
    check("program that is missing" in launcher.launcher_problem(), "a dead program is noticed")
    check(launcher.repair_launcher(ROOT, gui) and str(gui) in own.read_text(), "and replaced")

    own.unlink()
    shared_entry(other, launcher.ICON_NAME)
    check(not launcher.repair_launcher(ROOT, gui) and not own.exists(), "a good shared one is enough")
print("linux launcher: ok")
