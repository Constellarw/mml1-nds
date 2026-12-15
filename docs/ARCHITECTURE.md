# MML1-NDS Architecture & Memory Design

This document details how *Mega Man Legends 1* (`ch3mic4l/mega_man_legends_1_decompiled`, US `SLUS-00603`) is adapted from a PS1/PC target into a native Original Nintendo DS (NTR, 4 MB RAM) binary built with BlocksDS v2.0.2.

---

## 1. Memory Budget & Linker Map (4 MB NTR)

The original Nintendo DS provides `4,096 KiB` of main EWRAM at `0x02000000..0x02400000`. BlocksDS's `ds_arm9_crt0.o` reserves the top `48 KiB` (`0x023F4000..0x02400000`) for BIOS vectors/stacks/shared state, leaving **`4,048 KiB` (`0x02000000..0x023F4000`)** usable by ARM9.

### Linker Layout ([`src/nds/link/nds_arena.ld`](../src/nds/link/nds_arena.ld), [`src/nds/link/mml1_arm9.specs`](../src/nds/link/mml1_arm9.specs))

| Address Range / Section | Purpose | Size |
|---|---|---|
| `.itcm` (`0x01000000`, 32 KiB) | ARM9 GTE hot command dispatch (`pc_gte_cmd`) | `6,344 B` |
| `.dtcm` (`0x02FF0000`, 16 KiB) | `pc_gte` register file + Z-hint hash table (`128` slots) | `3,104 B` |
| `.text` + `.rodata` + `.data` + `.bss` | Main game (`37` CUs), NDS runtime (`14` CUs), upstream PC core (`21` CUs), `r4_main`, `ovl_manifest`, `dsl_exports` | `485,820 B` (`474.4 KiB`) |
| `.ps1arena` (`NOLOAD`, after `.bss`) | `4 KiB` guard + `2,048 KiB` `ps1ram` (`0x80000000..0x80200000`) | `2,101,248 B` (`2,052.0 KiB`) |
| Dynamic heap `[__end__, fake_heap_end)` | Active `.dsl` slots (1 stage + 1 SHL + 1 support), `128 KiB` card image, active coroutine stacks (`12 KiB` each), temporary `ROCK_NEO.EXE` loader buffer | `~1,461 KiB` total heap (`1,338.9 KiB` free even at worst-case 3-overlay peak) |

Three linker assertions enforce integrity at build time:
1. `g_arena_end - g_arena <= 0x1000000` (24-bit PS1 OT offset invariant).
2. `ps1ram == g_arena` (ordering table walker assumption).
3. `__end__ >= g_arena_end` (newlib/picolibc heap strictly follows `.ps1arena`).

Note that `.ps1arena` is `(NOLOAD)` after `.bss`, so `ds_arm9_crt0.o` does not zero it; `main()` in [`src/nds/main_nds.c`](../src/nds/main_nds.c) explicitly clears `[g_arena, g_arena_end)` before any runtime setup.

---

## 2. Dynamic Overlay System (`.dsl` via `dsltool`)

On the original PS1, MML1 streams overlays into three non-overlapping KSEG0 windows inside `ps1ram`:
- **Slot 0 (`SHL`, weapons):** `0x800D8800 .. 0x80100000` (`12` overlays: `shl_02`..`shl_0d`)
- **Slot 1 (`STAGE`, levels/cutscenes):** `0x80100000 .. 0x801D8000` (`31` overlays: `st00`..`st1e`)
- **Slot 2 (`SUPPORT`):** `0x801D8000 .. 0x80200000` (`1` overlay: `support`)

Instead of linking all 44 overlays statically into `arm9.elf` (which would bloat EWRAM past 4 MB):
1. [`tools/nds_syms.py`](../tools/nds_syms.py) inspects all main/runtime/overlay objects via `arm-none-eabi-nm` and upstream configs:
   - Generates `syms_all.ld` binding `5,966` PS1 data/scratchpad symbols directly to offsets inside `ps1ram` / `g_scratch`.
   - Generates `dsl_exports.c` (`.rodata.mml1_dsl_exports`, explicitly preserved via `KEEP()` in `mml1_arm9.ld`) referencing all `287` main/runtime/stub/`__aeabi_*`/libc symbols used by overlays so `--gc-sections` never strips them from `arm9.elf`.
   - Generates `ovl/<id>/r4_ovl.c` exporting `Mml1OvlDesc mml1_ovl_desc` per overlay (sorted PS1->native dispatch table + local typed function twins for `st09`, `st0e`, `st11`).
2. Each overlay `.a` links with `ds_arm9_dsl.specs` and converts with `dsltool -i <ovl>.elf -o <ovl>.dsl -m build/nds/arm9.elf` with **zero unresolved symbols**.
3. [`src/nds/r4_nds.c`](../src/nds/r4_nds.c) detects overlay loads on `FlushCache()` or indirect `pc_ps1_fn()` calls into an overlay window using incremental streaming SHA-1 (`pc_sha1_*`) + a `(kind, first_word)` tag cache, unloads the old `.dsl` in that slot via `dlclose()`, and loads the new `.dsl` via `dlopen("fat:/mml1/ovl/<id>.dsl")` (with `nitro:/ovl/<id>.dsl` fallback).

---

## 3. Sub-4MB Hardware Rendering (`src/nds/gpu_nds.c`)

Keeping a software `1024x512` 16-bit PS1 VRAM mirror consumes `1,024 KiB` of main RAM — incompatible with 4 MB NTR. [`src/nds/gpu_nds.c`](../src/nds/gpu_nds.c) avoids any main-RAM VRAM mirror:

- **PS1 Ordering Table -> DS GX:** `libgpu.c` walks `ClearOTagR` chains via `gpu_walk_ot()` directly into `gpu_soft_gp0()`, emitting DS GX vertices (`v16` shifted `<< 4` under `glOrthof32`) in painter's order (`z` mapped monotonically in `[-15800, -2150]`). `nds_gpu_end_frame()` (`glFlush(0)`) only swaps buffers when primitives or full-screen fills ran, avoiding 30 Hz flicker when MML1 waits across two vblanks.
- **Hardware VRAM Allocation:**
  - `VRAM_A..D` (`512 KiB`): `16` fixed `32 KiB` PS1 TPage LRU slots (`64` halfwords/row x `256` rows — byte-identical layout to PS1 4bpp, 8bpp, and 15bpp TPages).
  - `VRAM_E` (`64 KiB`): `128` x `512 B` CLUT palette slots (`GL_RGB16` / `GL_RGB256`, index 0 forced transparent).
  - `VRAM_G` (`16 KiB`): `32` x `512 B` staging rows for horizontal 1-line CLUT `LoadImage` uploads.
  - `VRAM_H` (`32 KiB`): Sub-screen 2D text console (`consoleInit(..., mapBase=0, tileBase=1)`), intentionally avoiding `consoleDemoInit()` which would overwrite `VRAM_C`.

---

## 4. Storage, Saves, Coroutines & Phase-1 Audio

- **CD Images (`src/nds/cd_nds.c` & `tools/pack_disc_nds.py`):** Mounts Slot-1 flashcard FAT via `fatInitDefault()` and NitroFS via `nitroFSInit(NULL)`. Reads either raw `2352 B` BINs or `mml1_ds.pak` v1 (`MML1PAK\0`) with a compact `4`-sector cache (`~9.4 KiB`). Empty zero-filled Form-1 sectors are omitted sparsely; Form-1 data sectors store `2048 B` and synthesize Mode 2 sync/BCD-MSF headers on read; XA/Form-2 or non-zero subheader sectors are stored full `2352 B` (`PAK_FLAG_RAW`).
- **Coroutines (`src/nds/coro_swap_arm.S`, `src/nds/coro_nds.c`):** Pure ARM9 AAPCS stack switch (`{r4-r11, lr}`) with compact `12 KiB` default thread stacks (`NDS_CORO_DEFAULT_STACK`).
- **Memory Card (`src/nds/card_nds.c`):** Uses upstream `card_model.c`/`mcd.c` over a `128 KiB` RAM slot image backed by `fat:/mml1/slot1.mcd` on dirty-generation changes.
- **Audio (`src/nds/audio_nds.c`):** Phase-1 contract-preserving Psy-Q `LIBSND`/`LIBSPU` layer keeping all VAB transfer state, `SsUtGetVagAddr` layouts, sequence slot open/close checks, and 24-voice `SpuGetKeyStatus` tracking within `~9 KiB` of BSS (prioritizing 4 MB NTR fit and visual/gameplay compatibility before ARM7 streaming audio in Phase 2).
