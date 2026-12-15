#!/usr/bin/env python3
"""Build a synthetic Mode2/2352 disc image (ISO9660 + Form1 + sparse zeros + Form2 XA),
pack it with tools/pack_disc_nds.py, and verify round-trip fidelity via C cd_nds.c."""

import os
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import pack_disc_nds  # noqa: E402


def make_mode2_sector(lba: int, user2048: bytes, subheader: bytes = b"\x00" * 8, tail280: bytes = b"\x00" * 280) -> bytes:
    assert len(user2048) == 2048
    assert len(subheader) == 8
    assert len(tail280) == 280
    abs_f = lba + 150
    mm = abs_f // (75 * 60)
    ss = (abs_f // 75) % 60
    ff = abs_f % 75
    hdr = bytes((
        ((mm // 10) << 4) | (mm % 10),
        ((ss // 10) << 4) | (ss % 10),
        ((ff // 10) << 4) | (ff % 10),
        0x02,
    ))
    return pack_disc_nds.SYNC_PATTERN + hdr + subheader + user2048 + tail280


def build_synthetic_bin(bin_path: Path, total_lbas: int = 64):
    exe_lba = 22
    exe_data = b"PS-X EXE" + os.urandom(4096)

    # ISO9660 root dir at LBA 18 containing ROCK_NEO.EXE;1
    root_dir = bytearray(2048)
    name = b"ROCK_NEO.EXE;1"
    rec_len = 33 + len(name)
    if rec_len & 1:
        rec_len += 1
    root_dir[0] = rec_len
    struct.pack_into("<I", root_dir, 2, exe_lba)
    struct.pack_into("<I", root_dir, 10, len(exe_data))
    root_dir[32] = len(name)
    root_dir[33 : 33 + len(name)] = name

    # PVD at LBA 16 pointing root record at LBA 18
    pvd = bytearray(2048)
    pvd[0:6] = b"\x01CD001"
    pvd[156] = 34
    struct.pack_into("<I", pvd, 156 + 2, 18)
    struct.pack_into("<I", pvd, 156 + 10, 2048)

    with bin_path.open("wb") as f:
        for lba in range(total_lbas):
            if lba == 16:
                f.write(make_mode2_sector(lba, bytes(pvd)))
            elif lba == 18:
                f.write(make_mode2_sector(lba, bytes(root_dir)))
            elif exe_lba <= lba < exe_lba + 3:
                off = (lba - exe_lba) * 2048
                chunk = exe_data[off : off + 2048].ljust(2048, b"\x00")
                f.write(make_mode2_sector(lba, chunk))
            elif 30 <= lba < 34:
                # Sparse all-zero Form 1 padding sectors
                f.write(make_mode2_sector(lba, b"\x00" * 2048))
            elif 40 <= lba < 45:
                # Mode 2 Form 2 / XA audio sectors (full 2352B preservation)
                sub = bytes((1, 2, 0x64, 0x01, 1, 2, 0x64, 0x01))
                f.write(make_mode2_sector(lba, os.urandom(2048), subheader=sub, tail280=os.urandom(280)))
            else:
                f.write(make_mode2_sector(lba, os.urandom(2048) if (lba % 3 == 0) else b"\x00" * 2048))


def main():
    c_reader = sys.argv[1]
    with tempfile.TemporaryDirectory(prefix="mml1_pak_test_") as td:
        tdir = Path(td)
        bin_path = tdir / "test.bin"
        cue_path = tdir / "test.cue"
        out_dir = tdir / "sd"
        build_synthetic_bin(bin_path, 64)
        cue_path.write_text(
            'FILE "test.bin" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n',
            encoding="utf-8",
        )
        rc = pack_disc_nds.main(["--input", str(cue_path), "--out-dir", str(out_dir), "--allow-synthetic"])
        if rc != 0:
            raise SystemExit(f"pack_disc_nds failed with {rc}")

        pak_path = out_dir / "mml1" / "mml1_ds.pak"
        res = subprocess.run([c_reader, str(pak_path), str(bin_path)], check=False)
        if res.returncode != 0:
            raise SystemExit(res.returncode)
    print("PASS test_pak_roundtrip")


if __name__ == "__main__":
    main()
