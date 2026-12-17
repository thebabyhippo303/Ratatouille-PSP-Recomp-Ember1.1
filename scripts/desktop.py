#!/usr/bin/env python3
"""Create a local Linux desktop entry pointing at this checkout.

Usage: scripts/desktop.py [directory]
The entry launches the graphical launcher; its icon is the disc's
ICON0.PNG extracted with 7z when available (cached under work/).
"""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def quote_exec(path):
    text = str(path).replace("%", "%%")
    if "\n" in text or "\r" in text:
        raise ValueError("Newlines in paths are unsupported.")
    for char in ("\\", '"', "$", chr(96)):
        text = text.replace(char, "\\" + char)
    return '"' + text.replace("\\", "\\\\") + '"'


def find_iso(folder):
    try:
        choice = json.loads((folder / "launcher-settings.json").read_text()).get("iso")
    except (OSError, ValueError, AttributeError):
        choice = None
    cands = [choice, folder / "disc.iso"]
    cands += sorted(ROOT.glob("*.iso"))
    cands += sorted((ROOT / "iso_files").glob("*.iso"))
    for c in cands:
        if c and Path(c).is_file():
            return Path(c)
    return None


def icon():
    folder = ROOT / "work"
    folder.mkdir(exist_ok=True)
    iso = find_iso(folder)
    if iso:
        try:
            with tempfile.TemporaryDirectory(dir=folder) as td:
                r = subprocess.run(["7z", "x", "-y", "-o" + td, str(iso),
                                    "PSP_GAME/ICON0.PNG"],
                                   capture_output=True, timeout=120)
                src = Path(td) / "PSP_GAME" / "ICON0.PNG"
                if r.returncode == 0 and src.is_file():
                    data = src.read_bytes()
                    if data.startswith(b"\x89PNG\r\n\x1a\n"):
                        path = folder / "launcher-icon.png"
                        path.write_bytes(data)
                        return str(path).replace("\\", "\\\\")
        except Exception:
            pass
    return "applications-games"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, nargs="?", default=ROOT)
    args = parser.parse_args()
    os.umask(0o077)
    target = args.directory.expanduser().resolve() / "Play Ratatouille.desktop"
    if not target.parent.is_dir():
        parser.error("Choose an existing directory.")
    launch = quote_exec(ROOT / "scripts" / "launcher.sh")
    data = f"""[Desktop Entry]
Type=Application
Name=Play Ratatouille
Comment=Disney-Pixar Ratatouille (PSP) — Nimbus native recompilation
Exec={launch}
Icon={icon()}
Terminal=false
Categories=Game;
"""
    target.write_text(data)
    target.chmod(0o755)
    print(target)


if __name__ == "__main__":
    main()
