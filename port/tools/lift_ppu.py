#!/usr/bin/env python3
"""Translate Lair's PowerPC code to C++, from the user's own decrypted EBOOT.elf.

    python port/tools/lift_ppu.py EBOOT.elf OUTDIR [--sdk port/sdk] [--analysis DIR]

First the function and import tables (ppu_loader.py), then the code itself (ppu_lifter.py, half a minute), then the names
of the functions that port/src replaces (hooks.py). OUTDIR is the "ppu" folder of the build's LIFT_DIR.
Everything it writes is translated game code: never ship or commit it.
"""
import argparse, hashlib, re, subprocess, sys
from pathlib import Path

ELF_SHA1 = "1a828275d34064182eaa8aae0ec52c2c8e9ee939"      # BCUS98112, disc version 02.00
CODE_END = 0xA21FE0                                         # after .text comes read-only data in the same segment

# Loops over lists of pointers to objects that are seldom in the cache: fetch an object a few turns before its own.
# Function, the line that reads the pointer, how many bytes further on in the list, offset in the object, times the line is there.
LOOK_AHEAD = [
    ("004BE7F8", "        r27 = vm_read32(r9 + 0x0);\n", "r9", 16, 0, 1),            # the renderer's scene objects, by view
    ("004BE7F8", "        r26 = vm_read32(r9 + 0x0);\n", "r9", 4, 0, 2),             # the same objects, much work for each
    ("00471E80", "        r3 = vm_read32(r9 + 0x4);\n", "r9 + 0x4", 24, 0x540, 1),   # a flag at +0x570 of each
]


def look_ahead(out):
    left = set(LOOK_AHEAD)
    for f in sorted(out.glob("ppu_recomp_[0-9]*.cpp")):
        old = f.read_bytes().decode("latin-1"); nl = "\r\n" if "\r\n" in old else "\n"; text = old.replace("\r\n", "\n")
        for entry in LOOK_AHEAD:
            func, line, ea, ahead, off, times = entry
            at = text.find(f"\nvoid func_{func}(ppu_context* ctx) {{\n")
            if at < 0: continue
            end = text.index("\n}\n", at); body = text[at:end]
            if body.count(line) != times: break
            body = body.replace(line, line + f"#ifdef PPU_INLINE_VM\n        ppu_prefetch_listed(vm_base, {ea}, {ahead}, {off});\n#endif\n")
            text = text[:at] + body + text[end:]; left.discard(entry)
        text = text.replace("\n", nl)
        if text != old: f.write_bytes(text.encode("latin-1"))
    if left: raise SystemExit("look_ahead: not found as expected: " + ", ".join(f"func_{e[0]} {e[1].strip()}" for e in sorted(left)))


def main():
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("elf", type=Path); ap.add_argument("out", type=Path)
    ap.add_argument("--sdk", type=Path, default=here.parent / "sdk")
    ap.add_argument("--analysis", type=Path, help="where the tables go (default: OUTDIR/../analysis)")
    ap.add_argument("--chunks", type=int, default=256)
    ap.add_argument("--src", type=Path, default=here.parent / "src", help="where the functions are named that port/src replaces")
    a = ap.parse_args()
    sha = hashlib.sha1(a.elf.read_bytes()).hexdigest()
    if sha != ELF_SHA1:
        raise SystemExit(f"{a.elf} is not the executable this port is written for (SHA-1 {sha}, expected {ELF_SHA1})")
    tables = a.analysis or a.out.parent / "analysis"
    tables.mkdir(parents=True, exist_ok=True); a.out.mkdir(parents=True, exist_ok=True)
    hooks = sorted({m for f in a.src.glob("*.c*") for m in re.findall(r"\bfunc_([0-9A-F]{8})_lifted\b", f.read_text("utf-8"))})
    run = lambda *c: subprocess.run([sys.executable, *map(str, c)], check=True)
    run(a.sdk / "tools" / "ppu_loader.py", a.elf, "-o", tables)
    run(a.sdk / "tools" / "ppu_lifter.py", a.elf, "--functions", tables / "EBOOT.functions.json", "--hle-stubs", tables / "EBOOT.imports.json",
        "--code-end", hex(CODE_END), "--chunks", a.chunks, "--output", a.out, "--nonvolatile-locals", "--resv-open-count", *(x for h in hooks for x in ("--hook", "0x" + h)))
    look_ahead(a.out)
    # The registers a call leaves in locals depend on what is behind it: hooks.py asks for a new lift when the hooks change.
    (a.out / "hooks.txt").write_text("\n".join(hooks) + "\n"); (a.out / "locals.txt").write_text("registers in locals\n")


if __name__ == "__main__":
    main()
