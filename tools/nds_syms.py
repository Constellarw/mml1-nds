#!/usr/bin/env python3
"""Standalone NDS symbol, R4 table, stub, and overlay-manifest generator.

Reads committed symbol/overlay configs from upstream/mml1/config/ plus compiled
ARM9 object files (main, overlays, and NDS runtime) via arm-none-eabi-nm,
requiring NO retail disc image at build time.

Outputs into --out-dir (default build/nds/gen):
  syms_all.ld       PS1 RAM / scratchpad symbol placements for arm9.elf
  r4_main.c         Main EXE PS1-address -> native-function table (pc_r4_main)
  stubs_main.c      Stubs for any unimplemented Psy-Q or asm functions
  dsl_exports.c     Keep-alive table ensuring arm9.elf retains symbols needed by .dsl overlays
  ovl_manifest.c    Metadata table of all 44 overlays (window, size, SHA-1)
  ovl/<id>/r4_ovl.c Per-overlay Mml1OvlDesc + R4 lookup table (compiled into <id>.dsl)
"""

import argparse
import collections
import os
import re
import subprocess
import sys
from pathlib import Path

RAM_BASE = 0x80000000
RAM_SIZE = 0x00200000
SCRATCH_BASE = 0x1F800000
SCRATCH_SIZE = 0x00002000

# Verified against upstream/mml1/config/splat.us.main.yaml & tools/pc/gen_syms.py
MAIN_BSS_START_OFF = 0x00098158
MAIN_BSS_END_OFF = 0x000C5688

SYM_LINE_RE = re.compile(r"^\s*(?P<name>[A-Za-z_][A-Za-z0-9_]*)\s*=\s*(?P<addr>0[xX][0-9A-Fa-f]+)\s*;(?P<rest>.*)$")
ALIAS_LINE_RE = re.compile(r"^\s*(?P<alias>[A-Za-z_][A-Za-z0-9_]*)\s*=\s*(?P<target>[A-Za-z_][A-Za-z0-9_]*)\s*;")
D_ADDR_RE = re.compile(r"^D_([0-9A-F]{8})$")
FUNC_ADDR_RE = re.compile(r"^func_([0-9A-F]{8})$")

NATIVE_ALIASES = {
    "psyq_catan": "catan",
    "psyq_ccos": "ccos",
    "psyq_rand": "rand",
    "psyq_open": "open",
    "psyq_read": "read",
    "psyq_write": "write",
    "psyq_close": "close",
}

WINDOW_MAP = {
    "shl": (0, 0x800D8800, 0x80100000),
    "stage": (1, 0x80100000, 0x801D8000),
    "support": (2, 0x801D8000, 0x80200000),
}

# Standard C / libgcc / libm / libnds symbols resolved by the toolchain or arm9.elf
LIBC_LIBGCC_KEEP_PREDEFINED = {
    "memcpy", "memset", "memmove", "memcmp", "strlen", "strcmp", "strncmp",
    "strcpy", "strncpy", "strcat", "abs", "labs", "snprintf", "vsnprintf",
    "sprintf", "printf", "fprintf", "puts", "malloc", "calloc", "realloc",
    "free", "abort", "exit", "strtoul", "strtol", "bzero", "bcopy",
    "setjmp", "longjmp", "atoi", "qsort",
}


class GenError(Exception):
    pass


def c_str(s):
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def write_if_changed(path: Path, text: str) -> bool:
    if path.is_file() and path.read_text(encoding="utf-8") == text:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    return True


def parse_overlays_yaml(path: Path):
    """Minimal dependency-free parser for upstream/mml1/config/overlays.us.yaml."""
    units = []
    cur = None
    in_units = False
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].rstrip()
        if not line.strip():
            continue
        if line.strip() == "units:":
            in_units = True
            continue
        if not in_units:
            continue
        if line.startswith("- id:"):
            if cur is not None:
                units.append(cur)
            cur = {"id": line.split(":", 1)[1].strip()}
        elif cur is not None and line.startswith("  ") and not line.startswith("  - ") and ":" in line:
            k, v = line.strip().split(":", 1)
            v = v.strip().strip("'\"")
            if k in ("kind", "name", "vram", "size", "sha1"):
                cur[k] = int(v) if k == "size" else (int(v, 16) if k == "vram" else v)
    if cur is not None:
        units.append(cur)
    if len(units) != 44:
        raise GenError(f"{path}: expected 44 overlay units, parsed {len(units)}")
    return units


def parse_symfile(path: Path):
    """Return dict {name: (addr, is_func, is_jtbl)} from a splat symbol file."""
    out = {}
    if not path.is_file():
        return out
    for raw in path.read_text(encoding="utf-8").splitlines():
        m = SYM_LINE_RE.match(raw)
        if not m:
            continue
        name = m.group("name")
        addr = int(m.group("addr"), 16)
        rest = m.group("rest")
        is_func = bool(re.search(r"\btype:func\b", rest))
        is_jtbl = bool(re.search(r"\btype:jtbl\b", rest))
        out[name] = (addr, is_func, is_jtbl)
    return out


def parse_aliases(path: Path):
    """Return dict {alias: target} from config/link_aliases.us.txt."""
    out = {}
    if not path.is_file():
        return out
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        m = ALIAS_LINE_RE.match(line)
        if m:
            out[m.group("alias")] = m.group("target")
    return out


def nm_scan(nm_tool: str, paths):
    """Run `<nm_tool> -g -P` over object/archive paths.

    Returns (defs_by_file, global_defs, undefs_by_file) where:
      defs_by_file[path] = {sym: letter}
      global_defs = {sym: letter}
      undefs_by_file[path] = set(sym)
    """
    defs_by_file = collections.defaultdict(dict)
    global_defs = {}
    undefs_by_file = collections.defaultdict(set)
    if not paths:
        return defs_by_file, global_defs, undefs_by_file

    # Batch calls so command line stays short
    batch_size = 128
    str_paths = [str(p) for p in paths]
    for i in range(0, len(str_paths), batch_size):
        chunk = str_paths[i:i + batch_size]
        cmd = [nm_tool, "-g", "-P", *chunk]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode not in (0, 1):
            raise GenError(f"{nm_tool} failed ({res.returncode}): {res.stderr.strip()}")
        cur_file = chunk[0] if len(chunk) == 1 else None
        for line in res.stdout.splitlines():
            if not line.strip():
                continue
            if line.endswith(":") and " " not in line.rstrip(":"):
                cur_file = line[:-1]
                continue
            if ":" in line and line.split(":", 1)[0].endswith((".o", ".a")):
                # Archive member header like foo.a[bar.o]:
                cur_file = line.split(":", 1)[0]
                rest = line.split(":", 1)[1].strip()
                if not rest:
                    continue
                parts = rest.split()
            else:
                parts = line.split()
            if len(parts) < 2:
                continue
            sym, letter = parts[0], parts[1]
            if cur_file is None:
                cur_file = "<unknown>"
            if letter in ("U", "w"):
                undefs_by_file[cur_file].add(sym)
            else:
                defs_by_file[cur_file][sym] = letter
                if sym not in global_defs or global_defs[sym] in ("V", "W", "C"):
                    global_defs[sym] = letter
    return defs_by_file, global_defs, undefs_by_file


def nm_scan_single(nm_tool: str, path: Path):
    """Scan a single .o or .a cleanly without archive-prefix ambiguity."""
    cmd = [nm_tool, "-g", "-P", str(path)]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode not in (0, 1):
        raise GenError(f"{nm_tool} {path} failed: {res.stderr.strip()}")
    defs = {}
    undefs = set()
    for line in res.stdout.splitlines():
        s = line.strip()
        if not s or s.endswith(":"):
            continue
        parts = s.split()
        if len(parts) < 2:
            continue
        sym, letter = parts[0], parts[1]
        if letter in ("U", "w"):
            undefs.add(sym)
        else:
            if sym not in defs or defs[sym] in ("V", "W", "C"):
                defs[sym] = letter
    undefs -= set(defs.keys())
    return defs, undefs


def ps1_place_expr(addr: int):
    if RAM_BASE <= addr < RAM_BASE + RAM_SIZE:
        return f"ps1ram + 0x{addr - RAM_BASE:X}"
    if SCRATCH_BASE <= addr < SCRATCH_BASE + SCRATCH_SIZE:
        return f"g_scratch + 0x{addr - SCRATCH_BASE:X}"
    return None


def parse_nm_file(path: Path):
    """Parse pre-generated `<nm> -g -P -A <objs...>` output."""
    defs_by_file = collections.defaultdict(dict)
    undefs_by_file = collections.defaultdict(set)
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if ": " not in line:
            continue
        fpath, rest = line.split(": ", 1)
        parts = rest.strip().split()
        if len(parts) < 2:
            continue
        sym, letter = parts[0], parts[1]
        norm = Path(fpath).as_posix()
        if letter in ("U", "w"):
            undefs_by_file[norm].add(sym)
        else:
            cur = defs_by_file[norm]
            if sym not in cur or cur[sym] in ("V", "W", "C"):
                cur[sym] = letter
    return defs_by_file, undefs_by_file


def main(argv=None):
    ap = argparse.ArgumentParser(description="Generate NDS linker symbols, R4 tables, stubs, and overlay manifests.")
    ap.add_argument("--upstream", required=True, help="Path to upstream/mml1")
    ap.add_argument("--build-dir", required=True, help="Path to build/nds")
    ap.add_argument("--out-dir", required=True, help="Path to build/nds/gen")
    ap.add_argument("--nm", default="arm-none-eabi-nm", help="nm binary")
    ap.add_argument("--nm-file", default="", help="Optional pre-dumped output of `<nm> -g -P -A`")
    ap.add_argument("--main-objs", nargs="*", default=[], help="Compiled main object files")
    ap.add_argument("--rt-objs", nargs="*", default=[], help="Compiled NDS runtime object files")
    ap.add_argument("--ovl-dir", required=True, help="Directory holding build/nds/obj/ovl/<id>/*.o")
    args = ap.parse_args(argv)

    up = Path(args.upstream)
    cfg = up / "config"
    out_dir = Path(args.out_dir)

    overlays = parse_overlays_yaml(cfg / "overlays.us.yaml")
    aliases = parse_aliases(cfg / "link_aliases.us.txt")

    main_game_syms = {}
    main_game_syms.update(parse_symfile(cfg / "symbols.us.main.txt"))
    main_game_syms.update(parse_symfile(cfg / "symbols.us.main.extern.txt"))
    psyq_syms = parse_symfile(cfg / "symbols.us.main.psyq.txt")

    # Collect overlay symbol tables and merge data addresses across all units
    ovl_sym_tables = {}
    all_data_addrs = {}
    for name, (addr, is_func, _is_jtbl) in main_game_syms.items():
        if not is_func and ps1_place_expr(addr) is not None:
            all_data_addrs[name] = addr

    for ov in overlays:
        oid = ov["id"]
        st = parse_symfile(cfg / f"symbols.us.ovl.{oid}.txt")
        ovl_sym_tables[oid] = st
        for name, (addr, is_func, _is_jtbl) in st.items():
            if not is_func and ps1_place_expr(addr) is not None:
                if name in all_data_addrs and all_data_addrs[name] != addr:
                    raise GenError(f"data symbol {name} has conflicting addresses 0x{all_data_addrs[name]:08X} vs 0x{addr:08X}")
                all_data_addrs[name] = addr

    nm_defs_map = None
    nm_undefs_map = None
    if args.nm_file:
        nm_defs_map, nm_undefs_map = parse_nm_file(Path(args.nm_file))

    def scan_obj(obj_path: Path):
        if nm_defs_map is not None:
            key = obj_path.as_posix()
            d = nm_defs_map.get(key, {})
            u = set(nm_undefs_map.get(key, ())) - set(d.keys())
            return d, u
        return nm_scan_single(args.nm, obj_path)

    # Scan main objects, runtime objects, and all overlay objects
    main_defs = {}
    main_undefs = set()
    for p in args.main_objs:
        d, u = scan_obj(Path(p))
        main_defs.update(d)
        main_undefs |= u

    rt_defs = {}
    rt_undefs = set()
    for p in args.rt_objs:
        d, u = scan_obj(Path(p))
        rt_defs.update(d)
        rt_undefs |= u

    ovl_objs_root = Path(args.ovl_dir)
    ovl_defs = {}
    ovl_undefs = {}
    all_ovl_undefs = set()
    for ov in overlays:
        oid = ov["id"]
        odir = ovl_objs_root / oid
        o_files = sorted(odir.glob("*.o")) if odir.is_dir() else []
        d_all = {}
        u_all = set()
        for of in o_files:
            d, u = scan_obj(of)
            d_all.update(d)
            u_all |= u
        u_all -= set(d_all.keys())
        ovl_defs[oid] = d_all
        ovl_undefs[oid] = u_all
        all_ovl_undefs |= u_all

    all_undefs = (main_undefs | rt_undefs | all_ovl_undefs) - set(main_defs.keys()) - set(rt_defs.keys())

    # 1. Classify functions for pc_r4_main (all C functions defined in main + HLE Psy-Q functions)
    r4_main_by_addr = {}
    for sym, letter in sorted(main_defs.items()):
        if letter not in ("T", "W", "t"):
            continue
        addr = None
        if sym in main_game_syms and main_game_syms[sym][1]:
            addr = main_game_syms[sym][0]
        else:
            m = FUNC_ADDR_RE.match(sym)
            if m:
                addr = int(m.group(1), 16)
        if addr is not None and RAM_BASE <= addr < RAM_BASE + RAM_SIZE:
            r4_main_by_addr[addr] = sym

    # Add HLE Psy-Q functions defined by rt_defs
    reverse_alias = {v: k for k, v in NATIVE_ALIASES.items()}
    for psym, (addr, is_func, _) in psyq_syms.items():
        if not is_func:
            continue
        native_name = reverse_alias.get(psym, psym)
        if native_name in rt_defs and rt_defs[native_name] in ("T", "W"):
            if addr not in r4_main_by_addr:
                r4_main_by_addr[addr] = native_name

    # 2. Classify undefined symbols across main & overlays
    stubs_lib = []     # (c_sym_name, ps1_addr, display_name)
    stubs_game = []    # (c_sym_name, ps1_addr, display_name)
    data_ld = {}       # sym -> (sort_addr, rhs_expr)
    keep_for_dsl = set()

    for sym in sorted(all_undefs):
        # Check standard host/picolibc/libgcc symbols first so stubs_main.c never overrides libc
        if sym in LIBC_LIBGCC_KEEP_PREDEFINED or sym.startswith(("__aeabi_", "__gnu_")):
            keep_for_dsl.add(sym)
            continue

        # Check aliases next (e.g. Scene_work = D_800C4C48)
        if sym in aliases:
            target = aliases[sym]
            if target in main_defs or target in rt_defs:
                data_ld[sym] = (all_data_addrs.get(target, RAM_BASE), target)
                keep_for_dsl.add(target)
                continue
            taddr = all_data_addrs.get(target)
            if taddr is None:
                tdm = D_ADDR_RE.match(target)
                if tdm:
                    taddr = int(tdm.group(1), 16)
            if taddr is not None:
                expr = ps1_place_expr(taddr)
                if expr is not None:
                    data_ld[sym] = (taddr, expr)
                    continue

        # Check Psy-Q native alias (e.g. psyq_rand -> rand)
        orig_psyq = NATIVE_ALIASES.get(sym)
        if orig_psyq and orig_psyq in psyq_syms and psyq_syms[orig_psyq][1]:
            stubs_lib.append((sym, psyq_syms[orig_psyq][0], orig_psyq))
            continue

        # Check Psy-Q symbol directly
        if sym in psyq_syms and psyq_syms[sym][1]:
            stubs_lib.append((sym, psyq_syms[sym][0], sym))
            continue

        # Check main game function (if any missing function remained un-decompiled)
        if sym in main_game_syms and main_game_syms[sym][1]:
            stubs_game.append((sym, main_game_syms[sym][0], sym))
            continue
        fm = FUNC_ADDR_RE.match(sym)
        if fm:
            addr = int(fm.group(1), 16)
            if RAM_BASE <= addr < 0x800D8800:
                stubs_game.append((sym, addr, sym))
                continue

        # Check data symbol in RAM or scratchpad
        if sym in all_data_addrs:
            addr = all_data_addrs[sym]
            expr = ps1_place_expr(addr)
            if expr is not None:
                data_ld[sym] = (addr, expr)
                continue

        dm = D_ADDR_RE.match(sym)
        if dm:
            addr = int(dm.group(1), 16)
            expr = ps1_place_expr(addr)
            if expr is not None:
                data_ld[sym] = (addr, expr)
                continue

    # Ensure every main/runtime/stub/libc/libgcc symbol referenced by any overlay stays alive in arm9.elf
    stub_syms = {cs for cs, _, _ in stubs_lib} | {cs for cs, _, _ in stubs_game}
    for sym in sorted(all_ovl_undefs):
        if (
            sym in main_defs
            or sym in rt_defs
            or sym in stub_syms
            or sym in LIBC_LIBGCC_KEEP_PREDEFINED
            or sym.startswith(("__aeabi_", "__gnu_"))
        ):
            keep_for_dsl.add(sym)

    # Ensure stubbed functions are also in r4_main (or r4_lib)
    for c_sym, addr, _disp in stubs_game:
        r4_main_by_addr.setdefault(addr, c_sym)

    r4_main_sorted = sorted(r4_main_by_addr.items())
    r4_lib_sorted = sorted((addr, disp) for _c_sym, addr, disp in stubs_lib)

    # Emit syms_all.ld
    ld_lines = [
        "/* Generated by tools/nds_syms.py: PS1 RAM and scratchpad data symbol placements.",
        " * Direct assignments ensure arm9.elf exports every data symbol needed by .dsl overlays",
        " * at zero ROM/RAM cost. Do not edit by hand. */",
    ]
    for sym, (_addr, expr) in sorted(data_ld.items(), key=lambda kv: (kv[1][0], kv[0])):
        ld_lines.append(f"{sym} = {expr};")
    ld_lines.append(f"pc_main_bss_start = ps1ram + 0x{MAIN_BSS_START_OFF:X};")
    ld_lines.append(f"pc_main_bss_end = ps1ram + 0x{MAIN_BSS_END_OFF:X};")
    write_if_changed(out_dir / "syms_all.ld", "\n".join(ld_lines) + "\n")

    # Emit stubs_main.c
    stub_lines = [
        "/* Generated by tools/nds_syms.py: fallback stubs for unimplemented Psy-Q or asm symbols. */",
        '#include "missing.h"',
        "",
        f"const PcMissing pc_missing_funcs[{max(len(stubs_game), 1)}] = {{",
    ]
    if stubs_game:
        for _cs, addr, disp in stubs_game:
            stub_lines.append(f"    {{{c_str(disp)}, 0x{addr:08X}u, 0u}},")
    else:
        stub_lines.append("    {0, 0, 0},")
    stub_lines += [
        "};",
        f"const u32 pc_missing_func_count = {len(stubs_game)}u;",
        "",
        f"const PcMissing pc_missing_libs[{max(len(stubs_lib), 1)}] = {{",
    ]
    if stubs_lib:
        for _cs, addr, disp in stubs_lib:
            stub_lines.append(f"    {{{c_str(disp)}, 0x{addr:08X}u, 0u}},")
    else:
        stub_lines.append("    {0, 0, 0},")
    stub_lines += [
        "};",
        f"const u32 pc_missing_lib_count = {len(stubs_lib)}u;",
        "",
    ]
    for idx, (cs, _addr, _disp) in enumerate(stubs_game):
        stub_lines.append(f"PC_MISSING_STUB unsigned long {cs}(void) {{ return pc_missing_func({idx}u); }}")
    for idx, (cs, _addr, _disp) in enumerate(stubs_lib):
        stub_lines.append(f"PC_MISSING_STUB unsigned long {cs}(void) {{ return pc_missing_lib({idx}u); }}")
    write_if_changed(out_dir / "stubs_main.c", "\n".join(stub_lines) + "\n")

    # Emit r4_main.c
    r4_lines = [
        "/* Generated by tools/nds_syms.py: main EXE PS1-to-native function table. */",
        '#include "r4.h"',
        "",
    ]
    for _addr, sym in r4_main_sorted:
        r4_lines.append(f"extern void {sym}(void);")
    r4_lines.append(f"\nstatic const Ps1FnEntry entries[{max(len(r4_main_sorted), 1)}] = {{")
    if r4_main_sorted:
        for addr, sym in r4_main_sorted:
            r4_lines.append(f"    {{0x{addr:08X}u, {sym}}},")
    else:
        r4_lines.append("    {0, 0},")
    r4_lines.append(f"}};\n\nstatic const char *const names[{max(len(r4_main_sorted), 1)}] = {{")
    if r4_main_sorted:
        for _addr, sym in r4_main_sorted:
            r4_lines.append(f"    {c_str(sym)},")
    else:
        r4_lines.append('    "",')
    r4_lines.append(f"}};\n\nstatic const Ps1FnLib lib[{max(len(r4_lib_sorted), 1)}] = {{")
    if r4_lib_sorted:
        for addr, disp in r4_lib_sorted:
            r4_lines.append(f"    {{0x{addr:08X}u, {c_str(disp)}}},")
    else:
        r4_lines.append("    {0, 0},")
    r4_lines.append(f"}};\n\nconst Ps1FnTable pc_r4_main = {{entries, names, {len(r4_main_sorted)}u, lib, {len(r4_lib_sorted)}u}};")
    write_if_changed(out_dir / "r4_main.c", "\n".join(r4_lines) + "\n")

    # Emit dsl_exports.c (retain symbols referenced by .dsl overlays against --gc-sections)
    # Filter out symbols that are macros, weak runtime internals, or undefined in arm9
    # Wait: only reference symbols that are either defined in main_defs/rt_defs, or known stubs/libc/libgcc.
    safe_keep = sorted(
        s for s in keep_for_dsl
        if s in main_defs or s in rt_defs or s in {cs for cs, _, _ in stubs_lib} or s in {cs for cs, _, _ in stubs_game}
        or s in LIBC_LIBGCC_KEEP_PREDEFINED or s.startswith("__aeabi_")
    )
    exp_lines = [
        "/* Generated by tools/nds_syms.py: prevent --gc-sections from stripping symbols",
        " * referenced by dynamically loaded .dsl overlays. */",
        "#include <stddef.h>",
        "typedef unsigned char u8;",
        "typedef unsigned int u32;",
        "",
    ]
    for s in safe_keep:
        exp_lines.append(f"extern u8 {s}[];")
    exp_lines.append("\n__attribute__((used, section(\".rodata.mml1_dsl_exports\"))) const void *g_mml1_dsl_exports[] = {")
    for s in safe_keep:
        exp_lines.append(f"    (const void *){s},")
    exp_lines.append("    NULL\n};")
    exp_lines.append(f"const u32 g_mml1_dsl_exports_count = {len(safe_keep)}u;")
    write_if_changed(out_dir / "dsl_exports.c", "\n".join(exp_lines) + "\n")

    # Emit ovl_manifest.c
    man_lines = [
        "/* Generated by tools/nds_syms.py: metadata for all 44 overlays (no game bytes). */",
        '#include "nds_ovl.h"',
        "",
        f"const Mml1OvlManifestEntry g_mml1_ovl_manifest[{len(overlays)}] = {{",
    ]
    for ov in overlays:
        oid = ov["id"]
        kind_num, wbase, wend = WINDOW_MAP[ov["kind"]]
        sha_bytes = ", ".join(f"0x{int(ov['sha1'][i:i+2], 16):02X}" for i in range(0, 40, 2))
        man_lines.append(
            f"    {{{c_str(oid)}, {kind_num}u, 0x{wbase:08X}u, 0x{wend:08X}u, {ov['size']}u, {{{sha_bytes}}}}},"
        )
    man_lines.append("};")
    man_lines.append(f"const u32 g_mml1_ovl_manifest_count = {len(overlays)}u;")
    write_if_changed(out_dir / "ovl_manifest.c", "\n".join(man_lines) + "\n")

    # Emit per-overlay ovl/<id>/r4_ovl.c
    for ov in overlays:
        oid = ov["id"]
        kind_num, wbase, wend = WINDOW_MAP[ov["kind"]]
        sha_bytes = ", ".join(f"0x{int(ov['sha1'][i:i+2], 16):02X}" for i in range(0, 40, 2))
        st = ovl_sym_tables[oid]
        d_all = ovl_defs[oid]

        by_addr = {}
        for name, (addr, is_func, _) in st.items():
            if is_func and wbase <= addr < wend:
                if name in d_all:
                    by_addr[addr] = name
        # Also include any C-defined func_XXXXXXXX not listed in symbols file
        for name, letter in d_all.items():
            if letter in ("T", "W", "t"):
                fm = FUNC_ADDR_RE.match(name)
                if fm:
                    addr = int(fm.group(1), 16)
                    if wbase <= addr < wend:
                        by_addr.setdefault(addr, name)

        r4_ovl_sorted = sorted(by_addr.items())
        ol = [
            f"/* Generated by tools/nds_syms.py for overlay {oid}. */",
            '#include "nds_ovl.h"',
            '#include "ovl/stgrec.h"',
            "",
        ]
        # Overlay-local typed twins (matching upstream src/pc/runtime/fntwins.c)
        twin_typed = {}
        twin_entries = []
        if oid == "st11" and "Stg_spawn_clozer_entry_flag_records" in d_all:
            twin_typed["Stg_spawn_clozer_entry_flag_records"] = "extern s32 Stg_spawn_clozer_entry_flag_records(StgRec *h);"
            twin_entries.append(("((void (*)(void))Stg_spawn_clozer_entry_flag_records)", "1u", "((void (*)(void))nds_twin_st11_clozer)"))
        elif oid in ("st09", "st0e") and "Stg_actor_update_fade" in d_all:
            twin_typed["Stg_actor_update_fade"] = "extern void Stg_actor_update_fade(u8 *actor);"
            twin_entries.append(("((void (*)(void))Stg_actor_update_fade)", "1u", "((void (*)(void))nds_twin_actor_update_fade)"))

        for _addr, fn in r4_ovl_sorted:
            if fn in twin_typed:
                ol.append(twin_typed[fn])
            else:
                ol.append(f"extern void {fn}(void);")

        if oid == "st11" and "Stg_spawn_clozer_entry_flag_records" in d_all:
            ol += [
                "",
                "static void nds_twin_st11_clozer(StgRec *h) {",
                "    (void)Stg_spawn_clozer_entry_flag_records(h);",
                "}",
            ]
        elif oid in ("st09", "st0e") and "Stg_actor_update_fade" in d_all:
            ol += [
                "",
                "static void nds_twin_actor_update_fade(StgRec *rec) {",
                "    Stg_actor_update_fade((u8 *)rec);",
                "}",
            ]

        ol.append(f"\nstatic const Ps1FnEntry ovl_entries[{max(len(r4_ovl_sorted), 1)}] = {{")
        if r4_ovl_sorted:
            for addr, fn in r4_ovl_sorted:
                ref = f"(void (*)(void)){fn}" if fn in twin_typed else fn
                ol.append(f"    {{0x{addr:08X}u, {ref}}},")
        else:
            ol.append("    {0, 0},")
        ol.append(f"}};\n\nstatic const char *const ovl_names[{max(len(r4_ovl_sorted), 1)}] = {{")
        if r4_ovl_sorted:
            for _addr, fn in r4_ovl_sorted:
                ol.append(f"    {c_str(oid + ':' + fn)},")
        else:
            ol.append('    "",')
        ol.append(f"}};\n\nstatic const Ps1FnTable ovl_table = {{ovl_entries, ovl_names, {len(r4_ovl_sorted)}u, 0, 0u}};")

        if twin_entries:
            ol.append(f"\nstatic const Ps1FnTwin ovl_twins[{len(twin_entries)}] = {{")
            for orig, kind, tw in twin_entries:
                ol.append(f"    {{{orig}, {kind}, {tw}}},")
            ol.append("};")
            tw_ptr, tw_cnt = "ovl_twins", f"{len(twin_entries)}u"
        else:
            tw_ptr, tw_cnt = "NULL", "0u"

        ol += [
            "",
            "const Mml1OvlDesc mml1_ovl_desc = {",
            f"    {c_str(oid)},",
            f"    {kind_num}u,",
            f"    0x{wbase:08X}u,",
            f"    0x{wend:08X}u,",
            f"    {ov['size']}u,",
            f"    {{{sha_bytes}}},",
            "    &ovl_table,",
            f"    {tw_ptr},",
            f"    {tw_cnt},",
            "};",
        ]
        write_if_changed(out_dir / "ovl" / oid / "r4_ovl.c", "\n".join(ol) + "\n")

    print(
        f"nds_syms: {len(r4_main_sorted)} main funcs, {len(data_ld)} data syms, "
        f"{len(stubs_lib)} lib stubs, {len(stubs_game)} game stubs, "
        f"{len(safe_keep)} DSL keep-alive exports, {len(overlays)} overlays",
        file=sys.stderr,
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
