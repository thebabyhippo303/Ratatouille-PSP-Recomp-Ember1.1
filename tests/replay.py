#!/usr/bin/env python3
"""Headless boot smoke test from a blank, isolated memory stick.

Runs: boot -> logo movies (audio+video decode) -> title -> New Game ->
first room with analog-stick run. Asserts the host exit counters.
Requires a local build (scripts/build_all.sh) and logs/captures land
under work/replay-*/. Counters alone cannot tell you what is on
screen: inspect any captured PNGs.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]

# FIELD BUTTONS [LEN [LX LY]]  (Nimbus single-player text format)
ROUTE = """\
900 CROSS 11
1500 CROSS 11
2100 CROSS 11
2600 CROSS 11
3000 0x0 500 128 40
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("iso", type=Path)
    parser.add_argument("--frames", type=int, default=3600, help="display fields to run")
    parser.add_argument("--shots", default="600,1200,3400", help="comma-separated fields to capture as PNG")
    args = parser.parse_args()
    base = ROOT / "work"
    base.mkdir(exist_ok=True)
    out = Path(tempfile.mkdtemp(dir=base, prefix="replay-"))
    log = out / "run.log"
    route_file = out / "route.input"
    route_file.write_text(ROUTE)
    print("Local logs and captures in", out, flush=True)
    cmd = [str(ROOT / "scripts" / "run.sh"), str(args.iso.resolve()), "--headless", "--no-hud",
           "--memstick", str(out / "test"), "--log", str(log), "--frames", str(args.frames),
           "--input", str(route_file)]
    if args.shots:
        cmd += ["--shots", args.shots, "--shot-dir", str(out / "shots")]
    env = dict(os.environ, RAT_AUDIO_DEVICE="null")
    subprocess.run(cmd, check=True, env=env)
    data = log.read_text(errors="replace")
    for part in (f"exit code=0 fields={args.frames} ", "refused=0 ==",
                 "unsupported=0 mem_faults=0 list_errors=0",
                 "[mpeg] create", "raw-vram"):
        if part not in data:
            raise SystemExit(f"Missing {part!r} in {log}")
    print("\n".join(data.splitlines()[-2:]))
    save = out / "test" / "memstick" / "SAVEDATA"
    slots = sorted(p.name for p in save.iterdir()) if save.is_dir() else []
    print("Save slots:", slots if slots else "none created in this run (boot only queries sizes)")

    # Phase 2: relaunch on the same memory stick and LOAD the save
    # (title -> DOWN to Load Game -> CROSS). Fresh route file, same stick.
    if slots:
        load_route = out / "load.input"
        load_route.write_text("900 CROSS 11\n2500 UP 30\n2600 0x0 10 128 0\n2700 RIGHT 6\n2850 CROSS 11\n3300 0x0 300 128 60\n")
        log2 = out / "run-load.log"
        cmd2 = [str(ROOT / "scripts" / "run.sh"), str(args.iso.resolve()), "--headless", "--no-hud",
                "--memstick", str(out / "test"), "--log", str(log2), "--frames", "3600",
                "--input", str(load_route), "--shots", "3500", "--shot-dir", str(out / "shots-load")]
        subprocess.run(cmd2, check=True, env=env)
        data2 = log2.read_text(errors="replace")
        for part in ("exit code=0 fields=3600 ", "refused=0 ==", "op mode=2 "):
            if part not in data2:
                raise SystemExit(f"Load phase missing {part!r} in {log2}")
        print("Load phase passed (see shots-load/ for the loaded scene).")
    print("Boot counters passed. Check any captured images for visual correctness.")


if __name__ == "__main__":
    main()
