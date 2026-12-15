#!/usr/bin/env python3
"""Validate a US Mega Man Legends 1 (SLUS-00603) PS1 disc image and pack
flashcard-ready files for Nintendo DS:
  <out-dir>/mml1/mml1_ds.pak   Sparse-LBA sector archive (Form1 2048B / Form2-XA 2352B)
  <out-dir>/mml1/ovl/*.dsl     Dynamic ARM9 overlay modules copied from build/nds
"""

import argparse
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

RAW_SECTOR_SIZE = 2352
USER_DATA_OFF = 24
USER_DATA_SIZE = 2048
SYNC_PATTERN = b"\x00" + b"\xff" * 10 + b"\x00"
PAK_MAGIC = b"MML1PAK\x00"
PAK_VERSION = 1
PAK_FLAG_RAW = 1

US_EXE_NAME = "ROCK_NEO.EXE"
US_EXE_SHA1 = "ffc08fd2b6113e84dc0e75ba63a4feaca0eb1d46"


class PackError(Exception):
    pass


def parse_cue_bin(cue_path: Path) -> Path:
    text = cue_path.read_text(encoding="utf-8", errors="replace")
    seen_file = None
    seen_mode2 = False
    seen_idx = False
    for raw in text.splitlines():
        s = raw.strip()
        if not s or s.startswith("REM"):
            continue
        m = re.match(r'^FILE\s+"([^"]+)"\s+BINARY', s, re.IGNORECASE)
        if m and seen_file is None:
            seen_file = m.group(1)
        elif "MODE2/2352" in s.upper():
            seen_mode2 = True
        elif s.upper().startswith("INDEX 01"):
            seen_idx = True
    if not (seen_file and seen_mode2 and seen_idx):
        raise PackError(f"{cue_path}: expected MODE2/2352 FILE/TRACK/INDEX 01 CUE sheet")
    bin_path = (cue_path.parent / seen_file) if not Path(seen_file).is_absolute() else Path(seen_file)
    if not bin_path.is_file():
        raise PackError(f"{cue_path}: referenced BIN not found: {bin_path}")
    return bin_path


def find_iso_file(f, total_lbas: int, target_name: str):
    """Locate a file in the root directory of an ISO 9660 Mode2/2352 BIN."""
    if total_lbas <= 17:
        raise PackError("disc too short for ISO 9660 PVD")
    f.seek(16 * RAW_SECTOR_SIZE + USER_DATA_OFF)
    pvd = f.read(USER_DATA_SIZE)
    if len(pvd) != USER_DATA_SIZE or pvd[0:6] != b"\x01CD001":
        raise PackError("missing ISO 9660 Primary Volume Descriptor at LBA 16")

    # Root directory record sits at PVD + 156
    root_lba = struct.unpack_from("<I", pvd, 156 + 2)[0]
    root_size = struct.unpack_from("<I", pvd, 156 + 10)[0]
    nsecs = (root_size + USER_DATA_SIZE - 1) // USER_DATA_SIZE
    if root_lba + nsecs > total_lbas:
        raise PackError(f"root directory LBA {root_lba}..{root_lba + nsecs} out of bounds")

    dir_bytes = bytearray()
    for i in range(nsecs):
        f.seek((root_lba + i) * RAW_SECTOR_SIZE + USER_DATA_OFF)
        dir_bytes.extend(f.read(USER_DATA_SIZE))

    pos = 0
    want = target_name.upper()
    while pos < len(dir_bytes):
        rec_len = dir_bytes[pos]
        if rec_len == 0:
            # Skip to next 2048-byte sector boundary
            nxt = ((pos // USER_DATA_SIZE) + 1) * USER_DATA_SIZE
            if nxt >= root_size:
                break
            pos = nxt
            continue
        name_len = dir_bytes[pos + 32]
        raw_name = bytes(dir_bytes[pos + 33 : pos + 33 + name_len]).decode("ascii", "replace")
        clean_name = raw_name.split(";", 1)[0].upper()
        if clean_name == want:
            file_lba = struct.unpack_from("<I", dir_bytes, pos + 2)[0]
            file_size = struct.unpack_from("<I", dir_bytes, pos + 10)[0]
            return file_lba, file_size
        pos += rec_len

    raise PackError(f"{target_name} not found in ISO 9660 root directory")


def read_iso_file_bytes(f, start_lba: int, size: int) -> bytes:
    out = bytearray()
    nsecs = (size + USER_DATA_SIZE - 1) // USER_DATA_SIZE
    for i in range(nsecs):
        f.seek((start_lba + i) * RAW_SECTOR_SIZE + USER_DATA_OFF)
        out.extend(f.read(USER_DATA_SIZE))
    return bytes(out[:size])


def classify_sector(sec: bytes, lba: int):
    """Return ('skip', None), ('form1', 2048B), or ('raw', 2352B)."""
    if sec[0:12] != SYNC_PATTERN or sec[15] != 0x02:
        return ("raw", sec)

    abs_f = lba + 150
    mm = abs_f // (75 * 60)
    ss = (abs_f // 75) % 60
    ff = abs_f % 75
    want_msf = bytes((((mm // 10) << 4) | (mm % 10), ((ss // 10) << 4) | (ss % 10), ((ff // 10) << 4) | (ff % 10)))
    if sec[12:15] != want_msf:
        return ("raw", sec)

    sub = sec[16:24]
    submode = sub[2]
    # Keep Form 2 / Real-Time / Audio / non-zero subheader sectors as full 2352-byte raw
    if any(sub) or (submode & 0x64) != 0:
        return ("raw", sec)

    user = sec[USER_DATA_OFF : USER_DATA_OFF + USER_DATA_SIZE]
    if not any(user):
        return ("skip", None)
    return ("form1", user)


def pack_bin_to_pak(bin_path: Path, pak_path: Path, allow_synthetic: bool = False, sparse: bool = True):
    sz = bin_path.stat().st_size
    if sz < RAW_SECTOR_SIZE or (sz % RAW_SECTOR_SIZE) != 0:
        raise PackError(f"{bin_path}: size {sz} is not a positive multiple of {RAW_SECTOR_SIZE}")
    total_lbas = sz // RAW_SECTOR_SIZE

    with bin_path.open("rb") as f:
        exe_lba, exe_size = find_iso_file(f, total_lbas, US_EXE_NAME)
        exe_bytes = read_iso_file_bytes(f, exe_lba, exe_size)
        sha1 = hashlib.sha1(exe_bytes).hexdigest()
        if not allow_synthetic and sha1.lower() != US_EXE_SHA1:
            raise PackError(
                f"{US_EXE_NAME} SHA-1 mismatch ({sha1} != {US_EXE_SHA1}); expected Mega Man Legends (USA) SLUS-00603"
            )

        # Pass 1: discover contiguous ranges (streaming cleanly without loading disc into RAM)
        f.seek(0)
        ranges = []  # [lba_start, lba_count, flags, byte_len]
        cur_kind = None
        cur_start = 0
        cur_count = 0
        form1_sectors = 0
        raw_sectors = 0
        skipped_sectors = 0

        for lba in range(total_lbas):
            sec = f.read(RAW_SECTOR_SIZE)
            kind, _payload = classify_sector(sec, lba) if sparse else ("form1" if sec[15] == 2 and not any(sec[16:24]) else "raw", None)
            if kind == "skip":
                skipped_sectors += 1
                if cur_kind is not None:
                    flags = PAK_FLAG_RAW if cur_kind == "raw" else 0
                    rec_sz = RAW_SECTOR_SIZE if cur_kind == "raw" else USER_DATA_SIZE
                    ranges.append([cur_start, cur_count, flags, cur_count * rec_sz])
                    cur_kind = None
                continue

            if kind == "form1":
                form1_sectors += 1
            else:
                raw_sectors += 1

            if kind == cur_kind:
                cur_count += 1
            else:
                if cur_kind is not None:
                    flags = PAK_FLAG_RAW if cur_kind == "raw" else 0
                    rec_sz = RAW_SECTOR_SIZE if cur_kind == "raw" else USER_DATA_SIZE
                    ranges.append([cur_start, cur_count, flags, cur_count * rec_sz])
                cur_kind = kind
                cur_start = lba
                cur_count = 1

        if cur_kind is not None:
            flags = PAK_FLAG_RAW if cur_kind == "raw" else 0
            rec_sz = RAW_SECTOR_SIZE if cur_kind == "raw" else USER_DATA_SIZE
            ranges.append([cur_start, cur_count, flags, cur_count * rec_sz])

        # Compute exact file offsets following the 32B header + 20B*N table
        data_offset = 32 + len(ranges) * 20
        table_entries = []
        off = data_offset
        for lba_start, lba_count, flags, byte_len in ranges:
            table_entries.append((lba_start, lba_count, off, flags))
            off += byte_len

        pak_path.parent.mkdir(parents=True, exist_ok=True)
        with pak_path.open("wb") as out_f:
            out_f.write(struct.pack("<8sIIIIQ", PAK_MAGIC, PAK_VERSION, USER_DATA_SIZE, total_lbas, len(table_entries), 0))
            for lba_start, lba_count, file_off, flags in table_entries:
                out_f.write(struct.pack("<IIQI", lba_start, lba_count, file_off, flags))

            for lba_start, lba_count, _file_off, flags in table_entries:
                f.seek(lba_start * RAW_SECTOR_SIZE)
                is_raw = (flags & PAK_FLAG_RAW) != 0
                for _ in range(lba_count):
                    sec = f.read(RAW_SECTOR_SIZE)
                    if is_raw:
                        out_f.write(sec)
                    else:
                        out_f.write(sec[USER_DATA_OFF : USER_DATA_OFF + USER_DATA_SIZE])

    return {
        "total_lbas": total_lbas,
        "exe_lba": exe_lba,
        "exe_size": exe_size,
        "exe_sha1": sha1,
        "ranges": len(table_entries),
        "form1_sectors": form1_sectors,
        "raw_sectors": raw_sectors,
        "skipped_sectors": skipped_sectors,
        "pak_bytes": pak_path.stat().st_size,
        "bin_bytes": sz,
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description="Pack SLUS-00603 disc + .dsl overlays for Nintendo DS flashcards.")
    ap.add_argument("--input", required=True, help="Path to US Mega Man Legends 1 .cue, .bin, or .chd")
    ap.add_argument("--out-dir", default="dist/sd_card", help="SD root directory (writes <out-dir>/mml1/...)")
    ap.add_argument("--ovl-dir", default="build/nds/sd_card/mml1/ovl", help="Directory containing built *.dsl overlays")
    ap.add_argument("--nds-rom", default="build/nds/mml1_nds.nds", help="Optional built .nds ROM to copy to SD root")
    ap.add_argument("--allow-synthetic", action="store_true", help="Skip US SLUS-00603 SHA-1 verification (tests only)")
    ap.add_argument("--no-sparse", action="store_true", help="Store zero-filled Form1 sectors explicitly instead of omitting")
    args = ap.parse_args(argv)

    inp = Path(args.input)
    if not inp.is_file():
        print(f"pack_disc_nds: input not found: {inp}", file=sys.stderr)
        return 1

    out_root = Path(args.out_dir)
    mml_dir = out_root / "mml1"
    pak_path = mml_dir / "mml1_ds.pak"

    tmp_dir = None
    try:
        suf = inp.suffix.lower()
        if suf == ".chd":
            if shutil.which("chdman") is None:
                raise PackError(".chd input requires `chdman` (mame-tools) installed on PATH, or pass .cue/.bin directly")
            tmp_dir = tempfile.TemporaryDirectory(prefix="mml1_chd_")
            cue_out = Path(tmp_dir.name) / "disc.cue"
            res = subprocess.run(["chdman", "extractcd", "-i", str(inp), "-o", str(cue_out)], capture_output=True, text=True)
            if res.returncode != 0:
                raise PackError(f"chdman extractcd failed: {res.stderr.strip()}")
            bin_path = parse_cue_bin(cue_out)
        elif suf == ".cue":
            bin_path = parse_cue_bin(inp)
        elif suf == ".bin":
            bin_path = inp
        else:
            raise PackError(f"unsupported disc extension '{inp.suffix}' (expected .cue, .bin, or .chd)")

        stats = pack_bin_to_pak(bin_path, pak_path, allow_synthetic=args.allow_synthetic, sparse=not args.no_sparse)
    except PackError as exc:
        print(f"pack_disc_nds: error: {exc}", file=sys.stderr)
        return 1
    finally:
        if tmp_dir is not None:
            tmp_dir.cleanup()

    ovl_src = Path(args.ovl_dir)
    copied_ovls = 0
    if ovl_src.is_dir():
        ovl_dst = mml_dir / "ovl"
        ovl_dst.mkdir(parents=True, exist_ok=True)
        for p in sorted(ovl_src.glob("*.dsl")):
            shutil.copy2(p, ovl_dst / p.name)
            copied_ovls += 1

    nds_rom = Path(args.nds_rom)
    if nds_rom.is_file():
        out_root.mkdir(parents=True, exist_ok=True)
        shutil.copy2(nds_rom, out_root / nds_rom.name)

    ratio = 100.0 * stats["pak_bytes"] / stats["bin_bytes"]
    print(f"Packed {pak_path}:")
    print(f"  {US_EXE_NAME}: LBA {stats['exe_lba']}, {stats['exe_size']:,} B, SHA-1 {stats['exe_sha1']}")
    print(f"  Sectors: {stats['total_lbas']:,} total ({stats['form1_sectors']:,} form1, {stats['raw_sectors']:,} raw/XA, {stats['skipped_sectors']:,} sparse skipped)")
    print(f"  Ranges: {stats['ranges']} | Size: {stats['pak_bytes'] / (1024*1024):.1f} MiB ({ratio:.1f}% of BIN)")
    print(f"  Overlays copied to {mml_dir / 'ovl'}: {copied_ovls}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
