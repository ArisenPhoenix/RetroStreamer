#!/usr/bin/env python3
"""Puts Controller Names in the app menu, started from this checkout.

For this account by default, or for everybody with --system (needs sudo). --remove undoes it.
"""

import argparse
import os
import subprocess
from pathlib import Path

APP = Path(__file__).resolve().with_name("controller_names.py")
LAUNCHER = "home.family.ControllerNames.desktop"
ENTRY = f"""[Desktop Entry]
Type=Application
Name=Controller Names
Comment=Add Bluetooth controllers and give them their own names
Exec=/usr/bin/python3 "{APP}"
Icon=input-gaming
Terminal=false
Categories=Settings;HardwareSettings;
Keywords=controller;gamepad;bluetooth;rename;pair;add;
StartupWMClass=home.family.ControllerNames
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--system", action="store_true", help="for every account on this computer")
    parser.add_argument("--remove", action="store_true", help="take it out of the menu again")
    args = parser.parse_args()
    data = Path("/usr/local/share") if args.system else Path(
        os.environ.get("XDG_DATA_HOME") or Path.home() / ".local" / "share")
    launcher = data / "applications" / LAUNCHER
    try:
        if args.remove:
            launcher.unlink(missing_ok=True)
        else:
            launcher.parent.mkdir(parents=True, exist_ok=True)
            launcher.write_text(ENTRY, encoding="utf-8")
            launcher.chmod(0o644)
    except PermissionError:
        raise SystemExit(f"Cannot change {launcher}. Run this with sudo.")
    print(f"Removed {launcher}" if args.remove else f"Installed {launcher}")
    try:
        subprocess.run(["update-desktop-database", str(launcher.parent)], check=False, stderr=subprocess.DEVNULL)
    except FileNotFoundError:
        pass


if __name__ == "__main__":
    main()
