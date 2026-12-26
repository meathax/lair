#!/usr/bin/env python3
"""Make the game functions that port/src replaces callable as func_ADDR_lifted.

    python port/tools/hooks.py LIFT_DIR/ppu [--src port/src]

A native replacement is written in port/src as `void func_ADDR(ppu_context* ctx)`, and names the original
`func_ADDR_lifted`. This renames the lifted bodies to match (and back, once nothing names them): the same result as
ppu_lifter.py --hook ADDR, without lifting again. Only the files that change are rewritten."""
import argparse, re, sys
from pathlib import Path


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ppu"); ap.add_argument("--src", default=str(Path(__file__).resolve().parents[1] / "src"))
    a = ap.parse_args()
    want = set()
    for f in sorted(Path(a.src).glob("*.c*")):
        want |= set(re.findall(r"\bfunc_([0-9A-F]{8})_lifted\b", f.read_text("utf-8")))
    left, changed = set(want), 0
    state = Path(a.ppu) / "hooks.txt"
    before = set(state.read_text().split()) if state.exists() else set()
    if want == before:
        return 0
    if (Path(a.ppu) / "locals.txt").exists():                 # lift_ppu.py works out which registers a hook may read
        print("the replaced functions changed: " + " ".join(sorted(want ^ before)) + " -- the game code must be translated again (port/tools/lift_ppu.py)", file=sys.stderr)
        return 1
    body = re.compile(rb"^void func_([0-9A-F]{8})(_lifted)?\(ppu_context\* ctx\) \{", re.M)
    touch = want ^ before
    for f in sorted(Path(a.ppu).glob("ppu_recomp_[0-9]*.cpp")):
        data = f.read_bytes()
        if not any(t.encode() in data for t in touch | left):
            continue

        def fix(m):
            addr = m[1].decode()
            if addr in want:
                left.discard(addr)
            suffix = b"_lifted" if addr in want else b""
            return b"void func_" + m[1] + suffix + b"(ppu_context* ctx) {"
        new = body.sub(fix, data)
        if new != data:
            f.write_bytes(new); changed += 1
    if left:
        sys.exit("hooks.py: no lifted body for " + ", ".join(sorted(left)))
    state.write_text("\n".join(sorted(want)) + "\n")
    print(f"hooks.py: {len(want)} functions hooked, {changed} files changed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
