#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
r"""Record Project+ from a folder on two machines, compare RAM, and replay with late inputs.

On each machine, from the checkout, using a fresh output directory:
  python3 Tools/orca/verify-folder-sd.py record run-a --exe <dolphin-emu-nogui> \
    --disc <Brawl.iso> --launcher <launcher.dol> --folder <sd>
Copy the two output directories onto one machine, then:
  python3 Tools/orca/verify-folder-sd.py compare run-a run-b
  python3 Tools/orca/verify-folder-sd.py replay run-b --exe <dolphin-emu-nogui> \
    --disc <Brawl.iso> --launcher <launcher.dol> --folder <sd>

The reference contains scripted input and checksums. A replay uses a virtual remote.
"""

import argparse
import hashlib
import os
import re
import subprocess
import tempfile
from pathlib import Path


def check(condition, reason):
    if not condition:
        raise SystemExit(reason)


def frames(directory, count):
    """Ignore host shutdown latency after the requested range. Reject holes and early exits."""
    log = (directory / "boot.log").read_text(errors="replace")
    match = re.search(r"verified SD folder .* \(([0-9a-f]{32})\)", log)
    check(match and "orca error" not in log, f"{directory}: folder boot failed")
    end = re.search(r"Harness done at frame (\d+):", log)
    check(end and int(end[1]) >= count, f"{directory}: incomplete run")
    hashes = (directory / "ram.log").read_text().splitlines()
    pads = (directory / "pads.dat").read_text().splitlines()
    check(min(len(hashes), len(pads)) >= count, f"{directory}: short trace")
    result = []
    for i in range(count):
        mem = hashes[i].split()
        pad = pads[i].split()
        check(
            len(mem) in (2, 3)
            and len(pad) == 6
            and mem[0] == pad[0] == str(i)
            and all(re.fullmatch("[0-9a-f]{16}", h) for h in [mem[-1], *pad[1:]]),
            f"{directory}: invalid trace at frame {i}",
        )
        result.append((mem[1:-1], pad[1:5], mem[-1], pad[-1]))
    check(
        any(scene == ["scMelee"] for scene, *_ in result),
        f"{directory}: never reached a match",
    )
    return match[1], result


def compare(a, b, count):
    card_a, left = frames(a, count)
    card_b, right = frames(b, count)
    check(card_a == card_b, f"Different card hashes: {card_a} and {card_b}")
    for i, (x, y) in enumerate(zip(left, right)):
        for label, first, second in zip(
            ("scene", "pads", "RAM hash", "session checksum"), x, y
        ):
            check(
                first == second,
                f"First difference at frame {i}, {label}: {first} vs {second}",
            )
    print(
        f"PASS: card {card_a}, inputs, scenes and both RAM checksums match for frames 0–{count - 1}"
    )


def run(args):
    ref = args.directory.resolve()
    with tempfile.TemporaryDirectory(prefix="orca-sd-") as tmp:
        work = Path(tmp)
        env = {
            k: v
            for k, v in os.environ.items()
            if not k.startswith(("YG_", "ORCA_", "YOUGAME_"))
        }
        env.update(
            ORCA_SESSION="1",
            ORCA_NO_LOCAL_INPUT="1",
            ORCA_PROFILE=args.profile,
            ORCA_SD_FOLDER=str(args.folder.resolve()),
            YG_SCENES="1",
        )
        if args.mode == "record":
            ref.mkdir(parents=True)
            script = Path(__file__).resolve().parent / "inputs" / "pplus-1v1.txt"
            env.update(
                YG_INPUT=str(script),
                YG_PADREC=str(ref / "pads.dat"),
                YG_HASHLOG=str(ref / "ram.log"),
                YG_EXIT_AFTER=str(args.frames),
            )
            print(
                "Input SHA-256",
                hashlib.sha256(script.read_bytes()).hexdigest(),
                flush=True,
            )
            log = ref / "boot.log"
        else:
            expected, _ = frames(ref, args.frames)
            env.update(
                YG_LOOPBACK=str(ref / "pads.dat"),
                YG_LOOPBACK_LAG="5",
                YG_LOOPBACK_JITTER="2",
                YG_LOOPBACK_CHECKSUM_EVERY="5",
                YG_COW_SYNC_CHECKSUM="1",
                YG_EXIT_AFTER=str(args.frames - 200),
            )
            log = work / "replay.log"
        cmd = [
            str(args.exe.resolve()),
            "-p",
            "headless",
            "-v",
            "Null",
            "-u",
            str(work / "User"),
            "-C",
            "Dolphin.DSP.Backend=No Audio Output",
            "-C",
            "Logger.Logs.ROLLBACK=True",
            "-C",
            "Logger.Logs.BOOT=True",
            "-C",
            "Logger.Options.Verbosity=2",
            "-C",
            f"Dolphin.Core.DefaultISO={args.disc.resolve()}",
            "-e",
            str(args.launcher.resolve()),
        ]
        with log.open("wb") as out:
            result = subprocess.run(
                cmd,
                check=False,
                env=env,
                cwd=work,
                stdout=out,
                stderr=subprocess.STDOUT,
                timeout=args.timeout,
            )
        text = log.read_text(errors="replace")
        check(result.returncode == 0 and "orca error" not in text, text[-2000:])
        if args.mode == "record":
            card, _ = frames(ref, args.frames)
            print(f"Recorded {args.frames} frames with card {card} in {ref}")
        else:
            for line in text.splitlines():
                if "Loopback done" in line or "Desync at frame" in line:
                    print(line)
            check(
                f"({expected})" in text
                and f"Loopback done at frame {args.frames - 200} (PASS)" in text,
                text[-1500:],
            )


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    sub = parser.add_subparsers(dest="mode", required=True)
    for action in ("record", "replay", "compare"):
        p = sub.add_parser(action)
        p.add_argument("directory", type=Path)
        p.add_argument("--frames", type=int, default=3600)
        if action == "compare":
            p.add_argument("other", type=Path)
        else:
            for opt in ("exe", "disc", "launcher", "folder"):
                p.add_argument("--" + opt, type=Path, required=True)
            p.add_argument(
                "--profile", choices=["PPLUS32", "PPLUS321"], default="PPLUS321"
            )
            p.add_argument("--timeout", type=int, default=600)
    args = parser.parse_args()
    check(args.frames >= 1000, "Use at least 1,000 frames to reach a match")
    if args.mode == "compare":
        compare(args.directory, args.other, args.frames)
    else:
        run(args)


if __name__ == "__main__":
    main()
