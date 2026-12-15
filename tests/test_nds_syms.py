#!/usr/bin/env python3
"""Host tests verifying tools/nds_syms.py config parsing and generated invariants."""

import re
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import nds_syms  # noqa: E402


class TestNdsSyms(unittest.TestCase):
    def test_parse_overlays_yaml_count_and_windows(self):
        overlays = nds_syms.parse_overlays_yaml(ROOT / "upstream" / "mml1" / "config" / "overlays.us.yaml")
        self.assertEqual(len(overlays), 44)
        kinds = {o["kind"] for o in overlays}
        self.assertEqual(kinds, {"stage", "shl", "support"})
        for ov in overlays:
            self.assertEqual(len(ov["sha1"]), 40)
            self.assertGreater(ov["size"], 0)
            self.assertIn(ov["kind"], nds_syms.WINDOW_MAP)

    def test_parse_aliases_contains_scene_work(self):
        aliases = nds_syms.parse_aliases(ROOT / "upstream" / "mml1" / "config" / "link_aliases.us.txt")
        self.assertEqual(aliases.get("Scene_work"), "D_800C4C48")

    def test_generated_build_outputs_if_present(self):
        gen = ROOT / "build" / "nds" / "gen"
        if not (gen / ".stamp").is_file():
            self.skipTest("build/nds/gen/.stamp not built yet")

        stubs_txt = (gen / "stubs_main.c").read_text(encoding="utf-8")
        # Picolibc functions must NEVER be overridden by missing stubs
        for libc_fn in ("memcpy(", "memset(", "printf(", "puts(", "strcpy("):
            self.assertNotIn(libc_fn, stubs_txt)

        syms_txt = (gen / "syms_all.ld").read_text(encoding="utf-8")
        self.assertIn("Scene_work = ps1ram + 0xC4C48;", syms_txt)
        self.assertIn("pc_main_bss_start = ps1ram + 0x98158;", syms_txt)
        self.assertIn("pc_main_bss_end = ps1ram + 0xC5688;", syms_txt)

        # Verify every one of the 44 overlays has a well-formed sorted R4 table
        overlays = nds_syms.parse_overlays_yaml(ROOT / "upstream" / "mml1" / "config" / "overlays.us.yaml")
        for ov in overlays:
            oid = ov["id"]
            p = gen / "ovl" / oid / "r4_ovl.c"
            self.assertTrue(p.is_file(), f"missing {p}")
            txt = p.read_text(encoding="utf-8")
            addrs = [int(m.group(1), 16) for m in re.finditer(r"\{(0x[0-9A-Fa-f]+)u,", txt)]
            self.assertEqual(addrs, sorted(addrs), f"{oid} addresses not sorted")
            self.assertEqual(len(addrs), len(set(addrs)), f"{oid} duplicate addresses")
            _, wbase, wend = nds_syms.WINDOW_MAP[ov["kind"]]
            for a in addrs:
                self.assertTrue(wbase <= a < wend, f"{oid} addr 0x{a:X} outside [0x{wbase:X}, 0x{wend:X})")


if __name__ == "__main__":
    unittest.main()
