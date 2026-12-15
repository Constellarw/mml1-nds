# MML1-NDS port notes

Short map of how the PS1 game runs on the DS, for whoever picks the port up next. The game code is the upstream
decompilation (upstream/mml1/src/main, src/ovl) compiled unchanged for ARM9; everything PS1-specific is shimmed.

## Execution model
- main_nds.c loads ROCK_NEO.EXE from the disc pack into the 2 MiB ps1ram arena (.ps1arena), checks its SHA-1 and runs
  Game_run_frame_loop() natively. PS1 data symbols are bound to their arena offsets by tools/nds_syms.py.
- Game threads (Thread_open_slot) are ARM9 coroutines (coro_nds.c, coro_swap_arm.S).
- Overlays: the 44 PS1 overlays are native .dsl libraries (dsltool, linked against arm9.elf). r4_nds.c notices an
  overlay image being loaded into its PS1 window (FlushCache / indirect call) and dlopen()s the matching
  fat:/mml1/ovl/<id>.dsl (nitro:/ovl fallback). The .dsl files must come from the same build as the .nds.

## Time
- upstream runtime/clock.c is a virtual PS1 clock. Virtual vblanks fire whenever the model time crosses a frame
  boundary (VSync(1), CD polls, waits), i.e. also in the middle of a game frame.
- on_game_vblank (main_nds.c) paces virtual vblanks against real time (bus-clock timer 2+3): it only waits while
  the virtual clock is ahead. It never presents a frame.

## Video (gpu_nds.c, gpu_tex_nds.c)
- libgpu.c (upstream) feeds GP0/GP1 words synchronously into gpu_soft_gp0/gp1, implemented by gpu_nds.c on the GX
  3D engine: polygons, rectangles, lines and fills become GX polygons in painter order (z strictly increasing per
  primitive), orthographic projection of the PS1 draw area onto 256x192.
- A frame is presented (glFlush) on GP1(05h), the display flip PutDispEnv sends. Everything drawn between two
  flips is one PS1 frame; GX keeps re-rendering the last one until the next swap, so there is no flicker.
- PS1 VRAM is a RAM shadow of 64x16-pixel tiles (allocated on the first non-zero write; framebuffer areas are
  not shadowed). Texture VRAM is split in halves A+B / C+D (8 x 32 KiB slots each) and palettes in F / G. The
  frame being built only writes the half the 3D engine is not reading; halves swap at every present. Texture
  pages are uploaded on first use per half and when their shadow changed (region generation counters).
- VRAM_H: sub-screen console with live telemetry (FPS, logic ticks/s, clock speed, polys, slots, tiles).

## GTE
- gte_nds.c: bit-exact GTE (verified on host by make host-test against the upstream reference), built as ARM code.

## CD / storage / saves
- cd_nds.c reads mml1_ds.pak (tools/pack_disc_nds.py) or a raw MML.bin from fat:/mml1/ or nitro:/.
- card_nds.c keeps memory card slot 1 (128 KiB) in RAM and writes fat:/mml1/slot1.mcd when it changes.

## Input
- pad_nds.c: D-pad, A=Circle, B=Cross, X=Triangle, Y=Square, L/R=L1/R1, START, SELECT; touch left/right half = L2/R2.
  SELECT+B toggles the sub-screen console.

## Audio
- audio_nds.c keeps the LIBSND/LIBSPU contracts (VAB state, voice status) but produces no sound yet.

## Testing
- melonDS 1.1 AppImage under Xvfb with DLDI pointing at a FAT32 image holding mml1/mml1_ds.pak and mml1/ovl
  (scripts kept outside the repo). Test builds: make BUILD=build/prof EXTRA_CFLAGS=-DMML1_PROF=<vblank> samples the
  PC at 1 kHz and writes fat:/mml1/prof.bin.
