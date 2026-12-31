#!/usr/bin/env python3
"""The Linux launcher: the .desktop entry and its icons.

GNOME and KDE on Wayland take the window's icon from the launcher too, so a launcher whose
icon is missing leaves the running app without one.
"""

from __future__ import annotations

import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(_ROOT / "scripts"))
from scriptutil import eprint, require_cmd, run  # noqa: E402

APP_ID = "io.github.ArisenPhoenix.ArchStreamer"
ICON_NAME = APP_ID
SYSTEM_DATA = Path("/usr/local/share")


def user_data_dir() -> Path:
    return Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local" / "share")


def data_dirs() -> list[Path]:
    """Where the desktop looks, the user's own directory first."""
    system = os.environ.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share"
    return [user_data_dir(), *(Path(part) for part in system.split(":") if part)]


def _entry_values(entry: Path) -> dict[str, str]:
    values: dict[str, str] = {}
    group = ""
    for line in entry.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("["):
            group = line.strip()
        elif group == "[Desktop Entry]" and "=" in line:
            key, _, value = line.partition("=")
            values.setdefault(key.strip(), value.strip())
    return values


def current_entry() -> Path | None:
    """The launcher this account sees."""
    for base in data_dirs():
        entry = base / "applications" / f"{APP_ID}.desktop"
        if entry.is_file():
            return entry
    return None


def _program(values: dict[str, str]) -> Path | None:
    try:
        words = shlex.split(values.get("Exec", ""))
    except ValueError:
        return None
    if not words:
        return None
    found = shutil.which(words[0])
    return Path(found) if found else None


def _quote_exec(program: Path) -> str:
    """Quoting as the desktop entry format has it, which is not the shell's."""
    text = str(program)
    if all(ch.isalnum() or ch in "/._-+" for ch in text):
        return text
    for ch in ("\\", '"', "`", "$"):
        text = text.replace(ch, "\\" + ch)
    return '"' + text.replace("\\", "\\\\").replace("%", "%%") + '"'


def _icon_exists(icon: str) -> bool:
    if not icon:
        return False
    if icon.startswith("/"):
        return Path(icon).is_file()
    for base in data_dirs():
        if any((base / "icons" / "hicolor").glob(f"*/apps/{icon}.*")):
            return True
    return any(Path("/usr/share/pixmaps").glob(f"{icon}.*"))


def launcher_problem() -> str:
    """What is wrong with the launcher this account sees; empty when nothing is."""
    entry = current_entry()
    if entry is None:
        return "there is no launcher"
    values = _entry_values(entry)
    if _program(values) is None:
        return f"{entry} starts a program that is missing: {values.get('Exec', '')}"
    if not _icon_exists(values.get("Icon", "")):
        return f"{entry} names an icon that is missing: {values.get('Icon', '')}"
    return ""


def repair_launcher(root: Path, gui: Path) -> bool:
    """Give this account a working launcher if it has none. Needs no admin rights."""
    problem = launcher_problem()
    if not problem:
        return False
    print(f"Repairing the launcher: {problem}")
    entry = current_entry()
    # A launcher that starts another copy of the program is somebody's choice.
    program = _program(_entry_values(entry)) if entry is not None else None
    install_launcher(root, program or gui, "user")
    return True


def _install_files_privileged(
    files: list[tuple[Path, Path, str]],
    update_cmds: list[list[str | Path]],
) -> None:
    if not files and not update_cmds:
        return
    if os.geteuid() == 0:
        for src, dest, mode in files:
            run(["install", "-D", "-m", mode, src, dest])
        for cmd in update_cmds:
            subprocess.run([str(a) for a in cmd], check=False)
        return

    lines = ["set -eu"]
    for src, dest, mode in files:
        lines.append(
            "install -D -m "
            f"{shlex.quote(mode)} {shlex.quote(str(src))} {shlex.quote(str(dest))}"
        )
    for cmd in update_cmds:
        lines.append(" ".join(shlex.quote(str(a)) for a in cmd) + " || true")

    with tempfile.NamedTemporaryFile(
        "w",
        encoding="utf-8",
        prefix="archstreamer-install-",
        suffix=".sh",
        delete=False,
    ) as tmp:
        tmp.write("\n".join(lines))
        tmp.write("\n")
        script = Path(tmp.name)
    try:
        script.chmod(0o700)
        run(_privileged_command(["sh", script]))
    finally:
        script.unlink(missing_ok=True)


def _privileged_command(argv: list[str | Path]) -> list[str | Path]:
    if os.geteuid() == 0:
        return argv
    if sys.platform.startswith("linux") and shutil.which("pkexec") and (
        os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY")
    ):
        return ["pkexec", *argv]
    require_cmd("sudo")
    return ["sudo", *argv]


def install_launcher(root: Path, gui: Path, scope: str) -> None:
    """Write the launcher and icons for this account ("user") or for all of them ("system")."""
    if scope == "none":
        print("Skipping Linux desktop entry registration.")
        return
    if not gui.is_file():
        eprint(f"Warning: GUI binary missing; skipping desktop entry: {gui}")
        return

    base = SYSTEM_DATA if scope == "system" else user_data_dir()
    app_dir = base / "applications"
    icon_root = base / "icons" / "hicolor"
    branding = root / "branding"

    files: list[tuple[Path, Path, str]] = []
    icons = [
        (branding / f"archstreamer-icon-{size}.png", Path(f"{size}x{size}") / "apps" / f"{ICON_NAME}.png")
        for size in (16, 24, 32, 48, 64, 128, 256, 512)
    ]
    icons.append((branding / "archstreamer-icon.svg", Path("scalable") / "apps" / f"{ICON_NAME}.svg"))
    for src, rel in icons:
        if src.is_file():
            files.append((src, icon_root / rel, "0644"))
        else:
            eprint(f"Warning: missing icon asset {src}")

    updates: list[list[str | Path]] = []
    if shutil.which("update-desktop-database"):
        updates.append(["update-desktop-database", app_dir])
    if shutil.which("gtk-update-icon-cache"):
        updates.append(["gtk-update-icon-cache", "-q", "-f", "-t", icon_root])

    with tempfile.TemporaryDirectory(prefix="archstreamer-") as tmp:
        entry = Path(tmp) / f"{APP_ID}.desktop"
        entry.write_text(
            "[Desktop Entry]\n"
            "Type=Application\n"
            "Name=ArchStreamer\n"
            "Comment=Local/LAN RetroArch streaming host and client\n"
            f"Exec={_quote_exec(gui)}\n"
            f"TryExec={gui}\n"
            f"Icon={ICON_NAME}\n"
            "Terminal=false\n"
            "Categories=Game;Emulator;\n"
            "StartupWMClass=ArchStreamer\n",
            encoding="utf-8",
        )
        # Last, so that the desktop finds the icons when it notices the launcher.
        files.append((entry, app_dir / entry.name, "0644"))
        if scope == "system":
            _install_files_privileged(files, updates)
        else:
            for src, dest, mode in files:
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dest)
                dest.chmod(int(mode, 8))
            for cmd in updates:
                subprocess.run([str(a) for a in cmd], check=False, capture_output=True)

    print(f"Installed desktop entry: {app_dir / entry.name}")
    print(f"Installed icons under: {icon_root}")
