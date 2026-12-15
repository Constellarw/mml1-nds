#!/usr/bin/env python3
"""Make the DS build's copy of an upstream libsnd HLE source (src/pc/psyq/libsnd.c, libsnd_seq.c).

The PC port sizes its tables for any Psy-Q game: 16 VAB banks with a fixed 64 KiB tone copy each (1 MiB) and 32 x 32
sequence tracks (240 KiB). The DS has 4 MiB in total, so the copy keeps the logic and only resizes storage:
- VAB banks: 8 entries (the game opens ids 0-4); the packed tone records are allocated per bank at their real size
  (programs x 0x200) instead of 128 x 0x200, and the bank under construction is no longer a 66 KiB stack object.
- sequences: 8 accesses x 8 tracks (the game calls SsSetTableSize(.., 4, 4)).
Every replacement must match exactly once, so an upstream change fails the build instead of silently diverging.
"""
import sys

PATCHES = {
    "libsnd.c": [
        ("#define VAB_ID_COUNT 16 ", "#define VAB_ID_COUNT 8 "),
        ("    u8 tones[128 * 0x200];\n", "    u8 *tones;          /* DS: ps * 0x200 bytes, heap */\n"),
        ("    Vab bank = {0};\n", "    static Vab bank;\n"),
        ("    pc_snd_note(PC_SND_SsVabOpenHeadSticky, vab_id, sb_addr, 0);\n",
         "    memset(&bank, 0, sizeof(bank));\n    pc_snd_note(PC_SND_SsVabOpenHeadSticky, vab_id, sb_addr, 0);\n"),
        ("    memcpy(bank.tones, head + 0x820, ps * 0x200);\n",
         "    bank.tones = (u8 *)realloc(vabs[vab_id].tones, ps * 0x200);\n"
         "    vabs[vab_id].tones = NULL;\n"
         "    if (bank.tones == NULL) {\n"
         "        vabs[vab_id].open = 0;\n"
         "        return -1;\n"
         "    }\n"
         "    memcpy(bank.tones, head + 0x820, ps * 0x200);\n"),
        ("#include <string.h>\n", "#include <string.h>\n#include <stdlib.h>\n"),
    ],
    "libsnd_seq.c": [
        ("#define ACCESS_MAX 32\n", "#define ACCESS_MAX 8\n"),
        ("#define TRACK_MAX 32\n", "#define TRACK_MAX 8\n"),
    ],
}


def main():
    src, dst = sys.argv[1], sys.argv[2]
    name = src.replace("\\", "/").rsplit("/", 1)[-1]
    text = open(src, encoding="utf-8").read()
    for old, new in PATCHES[name]:
        n = text.count(old)
        if n != 1:
            sys.exit(f"patch_snd_nds: '{old.strip()}' found {n} times in {src}")
        text = text.replace(old, new)
    # the copy lives in the build tree: point its same-directory include back at the upstream header
    import os
    hdr = os.path.join(os.path.abspath(os.path.dirname(src)), "libsnd_seq.h").replace("\\", "/")
    text = text.replace('#include "libsnd_seq.h"', f'#include "{hdr}"')
    with open(dst, "w", encoding="utf-8") as f:
        f.write(text)


if __name__ == "__main__":
    main()
