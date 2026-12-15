#!/usr/bin/env python3
"""Measure Original Nintendo DS (4 MB NTR RAM) static and peak overlay footprint."""

import argparse
import re
import subprocess
import sys
from pathlib import Path

from nds_syms import parse_overlays_yaml

DS_TOTAL_RAM = 4096 * 1024
DS_USABLE_RAM = 4048 * 1024   # crt0 fake_heap_end = 0x023F4000
DS_PEAK_CAP = 3750 * 1024     # Strict < 3,750 KiB plan target
DSL_HEAP_OVERHEAD = 24 * 1024


def readelf_sections(readelf: str, elf_path: Path):
    res = subprocess.run([readelf, "-S", "-W", str(elf_path)], capture_output=True, text=True, check=True)
    secs = {}
    pat = re.compile(r"\[\s*\d+\]\s+(\S+)\s+\S+\s+[0-9a-fA-F]+\s+[0-9a-fA-F]+\s+([0-9a-fA-F]+)")
    for line in res.stdout.splitlines():
        m = pat.search(line)
        if m:
            secs[m.group(1)] = int(m.group(2), 16)
    return secs


def section_ram_size(readelf: str, path: Path) -> int:
    res = subprocess.run([readelf, "-S", "-W", str(path)], capture_output=True, text=True, check=True)
    total = 0
    for line in res.stdout.splitlines():
        # Match allocated PROGBITS / NOBITS sections loaded into main RAM
        m = re.search(r"\[\s*\d+\]\s+(\.\S+)\s+(PROGBITS|NOBITS)\s+[0-9a-fA-F]+\s+[0-9a-fA-F]+\s+([0-9a-fA-F]+)\s+\S+\s+([A-Z]*)", line)
        if not m:
            continue
        name, _stype, sz_hex, flags = m.group(1), m.group(2), m.group(3), m.group(4)
        if "A" not in flags or name.startswith((".itcm", ".dtcm", ".sbss")):
            continue
        total += int(sz_hex, 16)
    return total


def parse_readelf_all(text: str):
    """Parse combined `readelf -S -W <file1> <file2>...` text into per-file dicts."""
    files = {}
    cur = None
    pat_sec = re.compile(
        r"\[\s*\d+\]\s+(\S+)\s+(PROGBITS|NOBITS|\S+)\s+[0-9a-fA-F]+\s+[0-9a-fA-F]+\s+([0-9a-fA-F]+)\s+\S+\s+([A-Z]*)"
    )
    for line in text.splitlines():
        if line.startswith("File: "):
            cur = Path(line[6:].strip()).as_posix()
            files[cur] = []
            continue
        m = pat_sec.search(line)
        if m:
            if cur is None:
                cur = "<single>"
                files[cur] = []
            files[cur].append((m.group(1), m.group(2), int(m.group(3), 16), m.group(4)))
    return files


def main(argv=None):
    ap = argparse.ArgumentParser(description="Report Original DS 4 MB RAM footprint.")
    ap.add_argument("--arm9", default="build/nds/arm9.elf")
    ap.add_argument("--dsl-dir", default="build/nds/sd_card/mml1/ovl")
    ap.add_argument("--ovl-elf-dir", default="build/nds/ovl_elf")
    ap.add_argument("--upstream", default="upstream/mml1")
    ap.add_argument("--readelf", default="arm-none-eabi-readelf")
    ap.add_argument("--readelf-file", default="", help="Optional combined `readelf -S -W` output")
    ap.add_argument("--cap-kib", type=int, default=3750)
    args = ap.parse_args(argv)

    arm9 = Path(args.arm9)
    dsl_dir = Path(args.dsl_dir)
    elf_dir = Path(args.ovl_elf_dir)
    overlays = parse_overlays_yaml(Path(args.upstream) / "config" / "overlays.us.yaml")

    if args.readelf_file:
        re_map = parse_readelf_all(Path(args.readelf_file).read_text(encoding="utf-8", errors="replace"))
        arm9_rows = re_map.get(arm9.as_posix(), [])
        secs = {name: sz for name, _st, sz, _fl in arm9_rows}
    else:
        re_map = None
        secs = readelf_sections(args.readelf, arm9)

    arm9_ewram = sum(
        secs.get(s, 0)
        for s in (".text", ".rodata", ".data", ".bss", ".noinit", ".tls", ".tls_extra_threads", ".ps1arena")
    )
    ps1_arena = secs.get(".ps1arena", 0)
    itcm = secs.get(".itcm", 0)
    dtcm = secs.get(".dtcm", 0) + secs.get(".sbss", 0)

    by_kind = {"stage": [], "shl": [], "support": []}
    for ov in overlays:
        oid = ov["id"]
        kind = ov["kind"]
        dsl_path = dsl_dir / f"{oid}.dsl"
        elf_path = elf_dir / f"{oid}.elf"
        dsl_bytes = dsl_path.stat().st_size if dsl_path.is_file() else 0
        if re_map is not None:
            rows = re_map.get(elf_path.as_posix(), [])
            ram_bytes = sum(
                sz for name, stype, sz, flags in rows
                if stype in ("PROGBITS", "NOBITS") and "A" in flags and not name.startswith((".itcm", ".dtcm", ".sbss"))
            )
        else:
            ram_bytes = section_ram_size(args.readelf, elf_path) if elf_path.is_file() else dsl_bytes
        by_kind[kind].append((ram_bytes, dsl_bytes, oid))

    for k in by_kind:
        by_kind[k].sort(reverse=True)

    max_stage = by_kind["stage"][0]
    max_shl = by_kind["shl"][0]
    max_sup = by_kind["support"][0]

    peak = arm9_ewram + max_stage[0] + max_shl[0] + max_sup[0] + DSL_HEAP_OVERHEAD
    headroom = DS_USABLE_RAM - peak
    cap_bytes = args.cap_kib * 1024

    print("=== MML1-NDS Original DS (4 MB NTR) Memory Report ===")
    print(f"arm9.elf EWRAM (.text+.rodata+.data+.bss+.ps1arena): {arm9_ewram:,} B ({arm9_ewram / 1024.0:.1f} KiB)")
    print(f"  of which .ps1arena (NOLOAD PS1 RAM + guard):      {ps1_arena:,} B ({ps1_arena / 1024.0:.1f} KiB)")
    print(f"  arm9.elf base (code+rodata+data+bss):             {arm9_ewram - ps1_arena:,} B ({(arm9_ewram - ps1_arena) / 1024.0:.1f} KiB)")
    print(f"  ITCM / DTCM:                                      {itcm:,} B / {dtcm:,} B")
    print(f"Largest stage  ({max_stage[2]:7s}):                          {max_stage[0]:,} B ELF RAM / {max_stage[1]:,} B .dsl ({max_stage[0] / 1024.0:.1f} KiB)")
    print(f"Largest weapon ({max_shl[2]:7s}):                          {max_shl[0]:,} B ELF RAM / {max_shl[1]:,} B .dsl ({max_shl[0] / 1024.0:.1f} KiB)")
    print(f"Support        ({max_sup[2]:7s}):                          {max_sup[0]:,} B ELF RAM / {max_sup[1]:,} B .dsl ({max_sup[0] / 1024.0:.1f} KiB)")
    print(f"Runtime + card + DSL heap overhead:                 {DSL_HEAP_OVERHEAD:,} B ({DSL_HEAP_OVERHEAD / 1024.0:.1f} KiB)")
    print(f"----------------------------------------------------")
    print(f"Peak Main RAM (base + all 3 slots loaded):          {peak:,} B ({peak / 1024.0:.1f} KiB) / {args.cap_kib} KiB cap")
    print(f"Remaining NTR usable heap headroom (of 4,048 KiB):  {headroom:,} B ({headroom / 1024.0:.1f} KiB)")

    if peak > cap_bytes:
        print(f"ERROR: peak RAM {peak / 1024.0:.1f} KiB exceeds {args.cap_kib} KiB cap", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
