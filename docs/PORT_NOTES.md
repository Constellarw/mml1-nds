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

## FPS pass, 2026-12-16 (DS mode, melonDS headless, first-ruin corridor, static view, 68 one-second samples each)

| Build | fps | CPU vb/frame | polys/frame |
|---|---|---|---|
| A: 2733f21 (baseline) | 10.9 | 5.48 | 497 |
| B: + GX command queue during the pending swap, polygon state cache, gp0/ntex_bind/ps1_to_host/OT walk in ITCM | 12.1 | 4.99 | 496 |
| D: B + inline PS1 pointers in game code (4fd7bf0) | 12.4-12.6 | 4.84-4.87 | 497 |
| D + draw distance clamp 0x0A00 (NDS_MAP_FAR) | 12.2-12.6 | 4.8-4.9 | 496 (no effect) |
| D with the map tiles culled entirely (NDS_MAP_FAR=1, test only, walls gone) | 16.3 | 3.73 | 262 |

The last row is an upper bound for a native map/tile renderer: even at zero cost it would reach about 16 fps here.
About 20 fps would also need native model/actor drawing (wider than the first-ruin PoC that was approved).
Measured with the perf log (debug builds write fat:/mml1/perf.txt at 340 s: rv-seconds, fps x10, cpu x100, polys).
Stage transition fatal (0x80100048 not in overlay st00) fixed in 2733f21: sav3 went past it to st03 at ~36 min.
Save/load verified 02:20: saved at the Support Car (Data > Save > card 1: "Cardon Forest 00:14:34", ap8 build), then on the
final build (4fd7bf0) a fresh SD with that slot1.mcd: title > Continue > card 1 > slot 1 loaded Cardon Forest with the HUD.
Note: an SD image from another build must get that build's ovl files (mkimg.sh) before reuse, or the boot hangs.
Memory regression found 02:25: with inline PS1 pointers (+57 KB code) and a 16 KB GX queue the long run died at ~6 min in the
first ruin ("pc_coro_new: out of memory for 12288-byte stack", heap 13K). The inline pointers are now off by default
(INLINE_PS1PTR=0; they gave only +0.3 fps) and the GX queue is 8 KB (it stalls as before when full). Net cost vs 2733f21: +8 KB.
Long run sav5 on 6c827d9 (02:55): 18 min, no hang; free heap 100K in the ruin corridors, 67K at the boss area.
sav5 at 03:14: 31.6 min (rv 113813), no hang; past the ruin exit and the flight (st02) into Cardon Forest (st03); free heap 67K flight, 135K inside the Flutter, 71K in the forest.
sav5 final (03:38): stopped by hand at 51 min (rv 184106), no hang or fatal. Free heap: 100K ruin corridors, 67K boss/flight,
135K inside the Flutter, 71K Cardon Forest (st03 area 1) at 38 min, 45K with the SUPPORT screen open at 48 min.
Apple Market not reached (the press route ends at the landing; walking there blind was not attempted).
Save/load on the final build: saved on 6c827d9 at the Support Car (Talk to Data > Save > card 1 > slot 1, "Cardon Forest
00:14:34"), then a fresh SD with the release build (same commit) and that slot1.mcd: Continue > card 1 > slot 1 loaded
Cardon Forest and the player runs under control.
## Native map renderer, 2026-12-16 (owner approved native draw paths)
Step 1, mode-2 map model faces (first ruin walls/floors): Model_draw_entry_mode2 transforms the corners natively (GTE
camera snapshot), keeps the original cull/fog/depth-cue/ordering-table decisions, and writes a native 0x28-byte packet
with the 16-bit world corners; gpu_nds.c draws it with a 4x4 position matrix (hardware perspective, clipping and
perspective-correct texturing) at the painter depth of its walk position. No 3x3 split of near faces any more.
Ruin corridor (ctl.press, 272-340 s): 11.8 fps / 5.11 vb/f / 497 polys (6c827d9) -> 13.9 fps / 4.24 vb/f / 413 polys.
Screens at 300 s match the old build. NATIVE_MAP=0 builds the old path.

### Native map step 1b: modes 0/3 and terrain tiles (2026-12-16)
- Model_draw_entry_mode0/mode3 now use the same native GX packet as mode 2
  (kind 0). Tile_draw and Tile_draw_subdivided emit kind 1 (quad) / kind 2
  (tri) native packets: x/z per corner, shared y, uv words; the GPU walker
  loads the per-frame GTE matrix and lets the hardware project and clip.
- Melon DS-mode, debug HUD build, averages from perf.txt:
  - Ruin corridor (272-340 s): baseline 11.80 fps / 5.11 vb/f ->
    mode 2 13.91 / 4.24 -> modes 0/2/3 + tiles 14.59 / 4.11.
  - Cardon Forest after save load (120-340 s): baseline 9.75 fps / 6.02 vb/f
    -> modes 0/2/3 11.14 / 5.23 -> + tiles 11.66 / 5.05.
- Screens at 300 s match the old build in both scenes.
- Code size: native paths cost +20 KB over 6c827d9 (text +16 KB, ring +3.6 KB); one shared
  (noinline) copy of the mode and tile walkers brings it to +15 KB. Free heap at the SUPPORT
  screen must be re-measured (was 45K on 6c827d9).
- Profile after tiles (forest): nds_native_face 17%, nds_native_tile 8.5%, memcmp in the
  matrix snapshot dedup 7%, mode-0 walker 6.7%, remaining GTE (models/actors) ~13%.
- GTE control generation counter (skip the snapshot memcmp when no control reg changed) plus a
  ring-overrun guard: corridor 14.28 / 4.16, forest 11.44 / 5.04 (within noise of the previous
  build; kept for the overrun safety, refusals fall back to the old path).
- Tried nds_native_face + tile walker in ITCM (ARM): corridor dropped to 12.65 / 4.73 (repeatable,
  runs are deterministic), forest unchanged. Reverted.
- 12-minute runs (corridor autopilot, forest after save load) on the guard build: no hang.
- Memory: HUD heap in the forest after the same save load is 165K vs 185K on the old build
  (-20K). Applied to the 45K SUPPORT-screen figure this is ~25K, under the 40K budget; must be
  won back (smaller snapshot ring, -Os for cold game code) before the release zip is rebuilt.

### Heap win back (2026-12-16)
- Cold game code of the main executable (everything outside ARM_HOT_OBJS) is built with -Os
  (GAME_OS=1, default): arm9 text 480316 -> 450916 bytes (-29 KB), data -3.7 KB. Matrix ring
  64 -> 32 entries (-1.8 KB bss).
- HUD heap in the forest after the save load: 201K (old 6c827d9 build 185K, previous native
  build 165K), so +16K over the old build.
- fps: corridor 14.08 / 4.19 vb/f (was 14.28), forest 11.66 / 5.04 (was 11.44).

### Step 2a: native jointed model blocks + early flush (2026-12-16)
- Support Car menu heap (save load, autopilot.cfg "support cd:11+600", HUD): old 6c827d9-era build
  158K, -Os build 174K (+16K). The sav5 45K figure came from a 48-minute session, so the same
  delta puts it at ~61K.
- Model_draw_jointed_block (enemies, NPCs, Roll/Data) goes native: vertices to eye space on the
  CPU (no RTPT), cull by the eye-space triple product, AVSZ slot as before, packet kind 3 names
  the vertex table / uv record / index word; drawn by the GX. Matrix ring back to 64.
  Corridor 14.08 -> 14.49, forest unchanged (few actors), Support room renders the same.
- Profile: 45% of nds_native_face was the GX queue overflow spin. The game walks its OT right
  after the flip (VSync, PutDispEnv, DrawOTag); the flush at the flip made that walk wait for the
  swap at the next vblank. Now, when the previous flip saw a single walk, the frame is flushed at
  the end of its walk (anything drawn after it disables the mode for 120 flips).
  Corridor 14.49 -> 15.45 fps / 3.84 vb/f; forest 11.44 -> 12.79 / 4.58.
- Matrix snapshot compare as an inline 14-word xor instead of memcmp (4.7% of forest CPU):
  corridor 15.45 -> 15.81, forest 12.79 -> 13.36.
- Player meshes (Mesh_draw_gouraud_tris/quads, Mega Man) native: corners to eye space on the CPU,
  triple-product cull, same AVSZ slot; the record keeps its uv/CLUT/tpage words and the screen
  point words carry the native header, vertex table and index word (kind 3, bit 18).
  Corridor 15.81 -> 17.25 fps / 3.47 vb/f; forest 13.36 -> 14.16 / 4.11. GTE vertex count per
  frame in the corridor 1327 -> 214. Mega Man, Roll and Data render as before.
- PS1 pointer translation inlined in game_800203A8.c only (INLINE_PS1PTR_HOT=1, +5.7 KB code;
  inlining it everywhere was +49 KB for one more fps): corridor 17.86 / 3.35, forest 15.36 / 3.84.
- 12-minute runs on 7e6248a (corridor autopilot, forest after save load): no hang; HUD heap
  225K corridor / 189K forest, flat over the run. Support Car menu heap 162K (old build 158K).
- Release zip rebuilt from 7e6248a (build/rel3, no HUD/autopilot, no game data);
  clip /workspace/prints/mml1_gameplay_fps2.mp4 (33 s, Cardon Forest among the trees).

- Native tiles: the corner height is constant per tile, so its rotation column is one product per tile
  instead of three per corner. Corridor 17.86 -> 18.17 fps / 3.29 vb/f, forest 15.33 -> 15.37 / 3.83 (within noise there).
- Tried and reverted: per-face depth by one MTX_TRANS on a pushed projection matrix instead of a 16-word
  position load per native face. Forest 15.33 -> 15.75 but corridor 17.86 -> 16.06 (the push/pop and mode
  switches around every run of native faces between 2D primitives cost more than the loads), and the player
  shading came out lighter in the forest shot; not worth it as is.

- Long run (55 min, release defaults + HUD, autopilot ruin -> boss -> Flutter -> Cardon Forest -> Support Car):
  no hang to the end. Free heap 104K ruin, 71K corridor, 120K boss, 75K outside the Flutter, 49K at the Support
  Car menu (reached at ~32 min, held at 49K for the remaining 23 min with frames still advancing).
- Depth-buffer lever measured before building it: a probe build that reloads the native position matrix only when
  the camera/model base changes (the saving the hardware-depth path would give; depth deliberately wrong) is
  corridor 18.04 -> 18.38 and forest 15.60 -> 16.15 fps (60-340 s windows). That is the ceiling of the lever, well
  under the 1.5 fps bar, before paying for OT-slot tracking and 2D-primitive depth mapping, so it was not built.

## HUD flicker (life / weapon gauge pieces dropped on alternate frames)
- Symptom (mml1_gameplay_fps2.mp4): among the trees of Cardon Forest the dark gauge backing and the ring of the
  life / weapon gauges were present on every other game frame.
- Cause: texture-cache slot exhaustion, not the early flush and not the native paths dropping 2D primitives. The
  texture pool is 64 four-KB units per half; the debug HUD showed S:60-63 used and O:2 (tex overflow) on the flicker
  frames, D:5 polygons dropped. Page entries are ranges of 32-row bands, and a request that no single entry covered
  allocated its own range, so one page ended up with overlapping fragments (bands 0-1, 1-1, 1-2, 2-3, 3-3, ...):
  61 units for a frame whose pages need 45. The HUD sprites are the last primitives of the ordering table, so they
  were the ones that found no free group.
- Checks: with NDS_NO_EARLY_FLUSH the overflow was far worse (64/64, 6866 overflows, HUD missing most frames), with
  NATIVE_MAP=0 it still happened (26 overflows, 13 bad frames), on the old c90496f build it did not show in that
  route only because it ran slower and never reached the same view. It reproduced 3 of 3 runs on the previous head
  with a keyscript that walks through the trees (60 fps screen grab, per-unique-frame HUD pixel check).
- Fix (gpu_tex_nds.c get_page): a new entry takes the hull of the request and the page's entries used in the last
  8 frames (not those of the current frame), a lookup picks the widest covering entry, and if the hull finds no free
  group the plain request is tried. Steady-state slots in the forest walk: 61 -> 50-53; overflow events per 340 s
  run: 1-9 (transients when new pages enter) instead of 244-6866 in the bad runs.
- Debug counters (pal/tex overflow, slots) are under MML1_DEBUG_HUD; perf.txt got 6 extra columns (p4 max, p8 max,
  p4 over, p8 over, tex over, slots max per window).
- Numbers (same session, concurrent runs, +-0.3 fps noise): corridor 17.78 -> 17.35, forest (ks_load) 15.33 ->
  15.04, forest walk 17.5 -> 17.1-17.5. Release text +292 B (no data/bss change), so Support Car heap stays at the
  49K of the 55-minute run minus about 0.3K; not re-measured.
- Verification on the release build (no HUD, no autopilot): 3 forest walks, 60 fps grabs, 2500 unique frames, 1 frame
  with a missing HUD piece; the 30 s clip /workspace/prints/mml1_hud_fix.mp4 has the HUD in every frame.
- Release zip rebuilt from this commit (build/rM).

## Silent footsteps and other SFX (sound RAM budget eviction)
- Symptom: Mega Man walks silently (footstep SFX command 0x91, voice 23, SPU address 0x9EA0), and in the ruin corridor
  the repeated SFX command 0x84 (SPU 0x18380) is silent too. Buster/jump/landing at 0x8D60/0x16280 only played
  until the first stage load.
- Cause: not the sound driver (commands reach Sound_frame_step and key on), but the DS sound RAM page budget
  (DS_SPU_BUDGET 224 KiB of the 512 KiB SPU RAM, lazily allocated 2 KiB pages). The banks the game loads at boot
  (common/player SFX VAB first, then stage and music banks, ~480 KiB written in all) overflow the budget about 3.7 s
  after start. page_steal() then recycled the page *written* longest ago, i.e. exactly the first-loaded common SFX
  bank (victims 0x002, 0x003, ... in write order), zeroing it. Every later key-on of those samples decoded zeros:
  silent. 100% of the footstep key-ons had no page (300 of 300 in the forest, 100 of 100 for 0x18380 in the corridor);
  the music samples (high addresses, loaded last) all kept their pages. Any SFX in an early bank is affected, not only
  footsteps; later stage loads steal more.
- Fix (spu_nds.c): evicted pages are written to a swap file (fat:/mml1/spu.swp, append-only slots, unbuffered
  FILE, the file is recreated at start) and read back on demand. Eviction is least-recently-used (write, key-on
  prefetch and fault-in refresh a page's stamp) and skips pages a keyed voice pins. voice_prefetch() runs in
  pc_spu_key_on (main thread, never the 200 Hz tick IRQ): it faults in the voice's sample (pages from the start
  address up to the first Loop End block, max 12 pages) and the repeat page, and pins them while the voice is keyed.
  Writes to a swapped page fault it in (or drop the swap copy when the whole page is replaced). Without a writable
  SD, behaviour is the old stealing. DSi mode (512 KiB, no eviction) is unchanged. No extra heap beyond one FILE.
- Result (debug key-on log, 345 s autopilot runs): every key-on now has its sample resident (corridor 3000/3000,
  forest 357/357, before 107 and 354 without data); swap traffic 518/497 page writes (boot, one-off) and 200/83
  page reads in 345 s. fps 60-340 s: corridor 17.6 (was 17.4), forest 15.8 (same scene route, +-0.3 noise).
- Levels: the mix follows the PS1 SPU model (voice vol x ADSR env x main vol >> 15, same as the PC port): footstep voice
  volume 0x410 (6% of full scale), music 0x2xx-0x7xx, so the port output peaks ~-16 dBFS in melonDS. hw_levels now
  rounds instead of truncating the 7-bit channel volume (low-level voices were up to 12% too quiet).
- Debug aid: MML1_DEBUG_HUD builds log every key-on (tick, voice, address, pitch, vol, page present) and eviction to
  fat:/mml1/kon.txt at 340 s with MML1_AUTOPILOT.

## WIP (2026-12-16 afternoon): busy-dungeon flicker, XA stutter, dialogue text (real hardware reports)
- Busy ruin rooms (long.press route, debug HUD): texture slot pool full (S:64) with O:61-81 overflows per frame around
  240-280 s; polys only 450-650 (far below the 1950 GX cap), so the vanishing geometry/text is texture-slot overflow
  (late polygons of the ordering table -- Mega Man, HUD, dialogue glyphs -- find no free group and are dropped), not
  GX polygon/vertex RAM. Dialogue at 280 s showed most glyphs missing in melonDS too. An overflow inventory dump
  (odump.txt, debug builds) is being collected to see which page types fill the pool.
- XA: debug HUD shows U (underruns) 11-14 in melonDS already during Roll's lines. Commit 623393f: mono streams use
  both rings as one 16384-sample ring (866 ms at 18.9 kHz, lead 592 ms) and the virtual clock catches up fully while
  CD audio streams (no 10-vblank cap, no debt drop), so CD sectors keep real-time pace when frames are slow.
- Dialogue font: 320->256 nearest sampling drops 1-px strokes (same on melonDS); box translucency in melonDS is fine.
- Debug builds: log buffers shrunk (kon log 256 entries) after a debug-only out-of-memory with the 24 KB dump buffer.
- Overflow inventory (odump, busy room ~240-280 s on the long route): every entry 4bpp; a frame held 63 units for
  pages whose band union is 41 (page 6,1 as 8 overlapping fragments 3-5, 6-7, 3-4, 7-7, 2-3, 1-3, 0-1, 5-6). Each
  request hit its own fragment, so the hull rule (only on a miss) never ran. Fix 0c66367: on a hit whose entry does
  not cover the hull of the page's entries of the last 8 frames, make one hull entry (once per entry per frame); later
  requests pick it as the widest cover. Long route 0-360 s (debug build): tex overflow drops 52777 -> 3510, fps in
  the 230-300 s window 12.0 -> 12.7. Remaining overflow: windows 245-285 s still ~45-56 drops/s (union 41-55 units
  plus transient fragments in the frame a hull is made); next step is a cheaper steady state there.
- Final shape (b274bd5): consolidation is a noinline cold helper outside ITCM and only runs within 120 frames of a real
  drop. Inlined into the ITCM ntex_bind it cost 1.9 fps in the corridor even when never taken (A/B: 15.9 vs 17.8).
  Numbers (debug HUD builds, 60-340 s windows): corridor 17.6 -> 17.9; long route busy rooms 0-360 s overflow drops
  52777 -> 7790, and the 266-290 s busy window goes from 140-960 drops/s to 0. The 245-265 s window still has
  ~100-175 drops/s (needs more than 64 units). fps in that window is unchanged (12.0 -> 12.1).
- Not done yet: a filtered font for the 320->256 dialogue downscale (strokes lost to nearest sampling); hardware-only
  opaque dialogue box (looks translucent in melonDS); GX overflow flags in the HUD; the corridor texture warping.

## Part A follow-up (2026-12-16 evening)
- Dialogue font (d0caf73): small opaque textured sprites (<=16x16: glyphs, HUD digits) get a second 50% pass sampled
  half a texel to the right, own POLY_ID(5), depth EQUAL, so strokes skipped by the 320->256 nearest downscale come
  back at half intensity (counters of e/a, t crossbars). Before/after: /workspace/prints/mml1_dialogue_before_after.png.
  Switch: NDS_SPRITE_AA.
- Dialogue box opaque on hardware: not reproduced. melonDS (software renderer) draws it translucent; the box is an
  untextured semi rect (abr 2 -> black, alpha maxc>>3, POLY_ID 2), GL_BLEND is enabled at init and never cleared.
  Leading suspect is GX timing that melonDS does not model (line buffer underflow): the debug HUD now shows GX polygon
  /vertex RAM, RDLINES min and the sticky underflow/overflow bits (DISP3DCNT 12/13) on a "GX" line, for a hardware check.
- XA: perf column 12 = underruns per second. Long route 0-360 s after 623393f: 12 underruns, all at 23-25 s (stream
  start during the load); none during later dialogue. 0782f7e: XA sectors of other channels are read header-only (24 B
  instead of 2352 B) while a stream plays, cutting the SD reads of an 8-channel interleave by ~7/8 on slow flashcards.
- Still open: the 245-265 s room (needs more than 64 texture units, late-polygon priority not done).

## Part A wrap-up and part B step 1 (2026-12-16 18:00, melonDS headless, debug HUD + autopilot builds)

- Texture reserve for 2D sprites (5eacb5a): long route drops 0-360 s 7790 -> 37759, busy fps 11.2 -> 10.8. Off by default (NDS_TEX_RESERVE 0).
- CD read-ahead of the next PAK sectors on a cache miss (NDS_CD_READAHEAD): XA underruns 10 -> 10 (all at 23-25 s, the start of
  the first stream), busy fps 10.84 -> 10.93 (noise). Off by default.
- Skip rendering when behind (NDS_SKIP_BEHIND = 4 vblanks, on by default): when the previous game frame took more than 4 real
  vblanks, the next ordering table is walked for VRAM transfers and environment only; GX keeps the last scene; never two in a row.
  Same-tree A/B (build sM vs sN, 60-340 s): corridor 15.95 -> 16.33 shown fps (19.2 game frames/s), forest 14.93 -> 15.17
  (16.2), busy ruin 245-290 s 11.0 -> 12.2 (17.6), long route drops 7790 -> 4704 (the route drifts once the game runs faster).
  perf.txt column 10 holds the skip-adjusted game frame rate when frames were skipped.
- Open: the same-tree baseline (sM) measures corridor 15.95 / forest 14.93 against 17.89 / 15.70 for sEC/sEF; the cause is
  not found yet: not the GX HUD reads (NDS_GX_HUD=0 build sO: corridor 15.97). Next suspects: 5eacb5a (ntex_set_prio per rect), 59ed727.
- Clips: /workspace/prints/mml1_busy_room.mp4 (30 s, enemies room, audio) and mml1_dialogue_room.mp4 (30 s, dialogue box),
  recorded real time with audio from build sJ (debug HUD, autopilot, before the skip).

## Corridor baseline regression bisect (2026-12-16 18:45, corridor ctl.press 60-340 s, debug HUD + autopilot, skip off)

- Commits rebuilt in /workspace/mml1-bis: b274bd5 17.89 fps, d0caf73 15.91, 0782f7e 15.95; HEAD with NDS_SPRITE_AA=0 18.02.
  The sprite AA second pass (d0caf73) costs the 2 fps; CPU per frame 3.33 -> 3.80 vblanks; polygons per frame +1 only.
- What does not explain it: code layout (pass out of line 15.96; native face aligned to 2 KB 15.76, its control 17.78), the GX HUD
  reads (15.97). An early return in the pass gives 18.02 (same as AA off), but the count-only variant (no GX writes, the poly
  counter that sets the 2D depth step still advanced) gives 15.94, and the full pass without the counter gives 15.94. So either
  change to what is drawn (one extra translucent depth-equal quad, or every later 2D polygon one depth step further) costs it.
  Not understood yet; next: check which sprite triggers it in the corridor (HUD gauge?) and whether the early-flush mode drops.
- Forest is not affected by the pass (AA off 15.01 vs on 14.93); the forest gap to sEF (15.70) is still open.
- XA prefill: lead 7400 gives underruns 10 -> 8 but leaves 280 samples of ring headroom (bursts would drop audio); ring 16384 +
  lead 12000 gives 10. The 23-25 s underruns fall in the load after the title (black screen), where the game does not wait on
  vblanks, so the clock delivers no sectors; a bigger lead does not cover it.

## AA gate, XA load catch-up (2026-12-16 19:25)

- Sprite AA pass now only for small opaque sprites in a frame whose dialogue box (untextured subtractive rect 64-255 x 16-127)
  came before them. Dialogue text in the long route renders as with the ungated pass (shots s0120/s0130, "Do you see a door?").
  In the corridor the gated pass is never called (debug counter 0 over the run), yet the corridor stays at 15.8-15.9 (AA off
  in the old tree: 18.02). Moving the pass to ITCM put submit_polygon back at its old address: still 15.80. So the corridor
  gap is not the pass itself; the earlier "early return = 18.02" build let the compiler drop the code, which made the binary
  identical to the AA-off one. Current tree with AA off (build tH): 17.78. So the gated code costs 2 fps even when it never runs and sits in ITCM; suspect data layout (the new initialised s_dlg_frame shifts .data/.bss for the D-cache) or the gate in the ITCM rect path. Next: fold the flag into existing state, or test AA off vs on with a data pad.
- XA: underruns came from the virtual clock falling behind real time while the game loads after the title without a frame
  wait (lag 35 -> 85 vblanks in 2 s; the clock moves by the PS1 cost of the work only). While CD audio streams, the vblank
  observer now moves the clock on to real time (at most 10 vblanks at a time, not nested). Long route underruns 10 -> 0;
  loads and the route still work.
- Release defaults (skip 4, AA gate, XA catch-up), build tG: corridor 16.41 shown / 19.28 game fps, forest 15.45 / 16.45
  (8d2f970 equivalent sN: 16.33 / 19.17 and 15.17 / 16.19).

## Corridor gap = ITCM layout (2026-12-16 20:10, corridor 60-340 s, skip off)

- AA flag in DTCM (main RAM .data/.bss unchanged, .text unchanged): 15.79. Not data or main-RAM code layout.
- AA off plus a dead ITCM function in front of gpu_soft_gp0 (moves every ITCM function): 1844 bytes 15.94, 192 bytes 15.95,
  32 bytes 15.95, 8 bytes 17.95 (AA off, no pad: 17.78). The loss follows where the ITCM code sits, not what runs.
- A spin of 200-2000 loop iterations before glFlush (AA off) gives 19.2-19.3; with the gated AA 16.26. Early flush off:
  AA on 14.36, AA off 17.46. The corridor rate has states 2 fps apart that small timing or ITCM offset changes switch between.
- Next: find the ITCM offset sensitivity (pad the gated-AA build to the sizes that measured fast: shift mod 32 = 8?), or align
  the hot ITCM functions (gpu_soft_gp0, __wrap_gpu_walk_ot, ntex_bind, the GTE ops) explicitly, then check on hardware: melonDS
  timing of ITCM fetches may not match the DS.

## ITCM layout sweep (2026-12-16 20:52, corridor 60-340 s, skip off)

- gpu_soft_gp0 and the AA pass moved to a last-in-ITCM section (.zitcm_last, linker hook in the Makefile awk; NDS_GP0_LAST, now
  default 0): the other ITCM functions then keep their addresses when gp0 changes size. Result: AA off 15.82 (slow), AA on 15.79.
  So the old fast state (17.78) needs gp0 at the ITCM start, and gate-on gp0 (+188 bytes) loses it.
- ITCM pad sweep with the gate ON (pad 8-28 bytes in front, gp0 first or last): 15.79-16.25, never 17.8. Fast states seen: AA off
  without pad (17.78), AA off with an 8-byte pad (17.95), AA off with a busy-wait before the flush (19.2-19.3).
- GX stall counters (drain, FIFO wait, glFlush) stay under 1% of the time in both states: the 13% CPU difference is not a
  GX stall. Adding the counters alone flipped the AA-off build to the slow state (16.03). The corridor rate is chaotic in
  this emulator (any code change flips it between about 15.9 and 17.8); no layout rule found, so no robust fix.
- Decision pending: gated AA stays on (dialogue strokes kept); the real DS needs a measurement before spending more time here.

## Part B: SD I/O share (NDS_SD_DEBUG), async SD vs GX display lists

NDS_SD_DEBUG times CD image reads (pc_cd_image_read, which includes XA streaming) and SPU swap reads/writes, logged as
permille of wall time in perf cols 9/10 (t 60-340, build zS, melonDS):

| scene    | fps   | CD reads | SPU swap |
|----------|-------|----------|----------|
| corridor | 16.40 | 0.0 %    | 0.0 %    |
| forest   | 15.47 | 0.33 %   | 0.02 %   |

SPU swap over 340 s: corridor 200 in / 518 out, forest 80 in / 494 out, almost all during stage loads. SD time is
large only while loading (t < 60: ~10 % of wall time), when the game itself waits on the CD. Async SD on the ARM7
would therefore buy ~0 fps in gameplay (and needs a custom ARM7 binary plus DLDI ARM7 mode, which R4 drivers may not
support). GX per-part display lists only save FIFO submission, which the stall counters already put under 1 %; the
CPU cost is the software transform/GP0 translation, and caching it is blocked by per-frame animation and the
double-buffered texture cache. Neither prototype was kept.

## 2026-12-17: self-run decisions (melonDS, DS mode, JIT off, software renderer, LimitFPS)

### Gated sprite AA vs no AA (release config, skip-behind on; t 60-340, shown fps / game fps)

| route      | gated AA (aA)   | no AA (aN)      |
|------------|-----------------|-----------------|
| corridor   | 16.41 / 19.28 (x2, identical) | 16.40 / 19.18 (x2, identical) |
| forest     | 15.49 / 16.51   | 15.49 / 16.50   |
| long route | 16.84 / 19.54   | 16.84 / 19.56   |

Runs are deterministic (repeat runs give the same numbers). With the frame skip on, the AA gate costs nothing measurable
(the 2 fps corridor gap of 2026-12-16 was with skip off and is an ITCM-layout state, not AA work). Decision: gated AA stays
on in the release; NDS_SPRITE_AA=0 remains a build switch.

### Dialogue box ("black box" on hardware)

Not reproduced in melonDS. In the long route the box opens translucent at 135 s; GX line there: p596 v2303 rl46 uf0 ov0
(polygon RAM 596/2048, vertex RAM 2303/6144, all 46 line buffers free, no underflow/overflow). Corridor p313 v1172, forest
p727 v2835, all uf0 ov0. Polygon/vertex limits and line-buffer underflow are therefore not the cause in the scenes
measured; the box is an untextured subtractive rect drawn as black with alpha maxc>>3 (POLY_ID 2), which melonDS renders
translucent. Still open: a hardware-only difference (needs the busy-ruin save and a real DS to confirm).

### Lock-on

Lock-on (PS1 R2, hold) stays on the touch screen (right half = R2, left half = L2). A SELECT+R/L mapping exists behind
NDS_LOCK_SELECT (default 0, off: the owner did not want it); with it off SELECT behaves as before.

### Not done this session
CPU work on the software transform / draw translation (A/B runs take 7 min and the corridor rate jumps between layout
states, so no change could be judged in the time), Support Car heap vs the 40K floor, 245-265 s room flicker.

## 2026-12-17 late morning: black flashes, frame skip, frame pacing

- Black flashes in the clips (202 of 1800 captured frames fully black, top screen only): every frame the skip-behind
  logic skipped was still flushed. The game's full-screen clear happens outside the ordering table, so the skipped frame
  was "dirty" with no polygons and GX showed an empty (black) 3D scene for one flip. Fix e7ec003: a skipped frame is not
  flushed. Re-recorded clip: 0 black frames. The old "shown fps" counted those black flips as frames.
- With the black flips gone, frame skip measured worse on screen than no skip (a skipped frame holds the previous
  image for an extra frame). Frame skip is now off by default (NDS_SKIP_BEHIND 0).
- ft.txt (autopilot HUD builds): histogram of vblanks between swaps from 60 s, list of long frames (time, vblanks,
  polygons, texture uploads). Results (vb = vblanks between swaps; ">4vb" = frames missing a 15 fps cadence):

| build / route | mean vb (fps) | worst 1 % | frames > 4 vb |
|---|---|---|---|
| skip 4 (old default), corridor | 4.36 (13.8) | 13 vb | 23.5 % |
| skip off, corridor | 3.78 (15.9) | 10 vb | 19.2 % |
| skip 4, forest | 4.07 (14.7) | 8 vb | 10.3 % |
| skip off, forest | 3.88 (15.4) | 6 vb | 7.2 % |
| skip off, long route | 3.72 (16.1) | 11 vb | 21.0 % |

- NDS_PACE=N (wait at the flush until N vblanks since the last swap) made everything worse (pace 4 corridor: 13.4 fps,
  29 % of frames > 4 vb; long route 12.8 fps, 38 %): blocking the CPU at the flush delays the next frame's logic.
  Left in as a switch, default off. A real lock needs the wait moved off the CPU path.
- Corridor spikes: frames of exactly 10 or 16 vblanks in clusters every ~25 s (81-84 s, 105-108 s, 130-132 s) with
  ~427 polygons, each uploading 12 textures. Next: find why the texture cache re-uploads those 12 textures (the
  double-buffered cache or a pool eviction at that view) and spread or avoid the uploads.

## 2026-12-17 midday: IRQ swap cadence, spike sources, first CPU wins

- NDS_PACE_IRQ (default 3, adaptive 2-4): the frame's SWAP_BUFFERS is written from the vblank IRQ on the cadence; the CPU
  goes straight on with the next frame into the GX RAM queue (6144 words), and texture uploads into the half still on
  screen wait for the real swap. Cadence steps up when 2 of the last 8 frames were late (NDS_PACE_UP) and down after 45
  frames in a row a whole vblank early (NDS_PACE_DOWN). UP 3 / DOWN 20 was tried: long route better (14.0 fps, 16.1 %
  misses), corridor worse (11.3 % misses); kept 2/45.
- The "12 texture uploads" of the long corridor frames were palette uploads, and every frame had them: the game
  re-sends its CLUTs by LoadImage each frame, which bumped the region generation and re-uploaded the palettes. LoadImage
  now copies 32-bit and bumps the region only when a texel changed (3 palette uploads per frame left). The corridor's
  10/16-vblank frame clusters remain (not uploads, not CD, not swap waits); long-route spikes at ~133 s read 27-28 CD
  sectors in a frame (XA during speech).
- Profile (corridor, 6 s at 1 kHz, before these changes): nds_native_face 13.8 %, idle wait 10.1 %, ntex_bind 6.1 %,
  nds_native_mesh 6.1 %, mvmva_core 5.8 %, nds_native_entry 5.8 %, ntex_load_feed 4.0 %, OT walk 2.7 %, tile 2.5 %,
  __udivmoddi4 1.1 % (real_vblanks' 64-bit division, now incremental).

Frame-time log, t 60-340 s (vb = vblanks between swaps, miss = frame longer than the cadence target of 4 vb):

| route | build | mean | worst 1 % | > 4 vb |
|---|---|---|---|---|
| corridor | no pacing (11:20 release) | 3.75 vb (16.0 fps) | 10 | 19.7 % |
| corridor | adaptive IRQ cadence + LoadImage/vblank opts | 4.24 vb (14.1 fps) | 10 | 9.6 % |
| forest | no pacing | 3.88 vb (15.4 fps) | 6 | 6.9 % |
| forest | adaptive + opts | 3.94 vb (15.2 fps) | 4 | 0.1 % |
| long route | no pacing | 3.69 vb (16.2 fps) | 11 | 20.9 % |
| long route | adaptive + opts | 4.45 vb (13.5 fps) | 11 | 17.5 % |

The paced builds show fewer, even frames: the corridor sits at exactly 4 vb for 90 % of frames (24 % before). Captured
clip (fixed 4): images held 2 capture frames (4 vb) 519 times against 33 single ones (unpaced: 445 vs 242).

## Hot spots and spikes, round 2 (2026-12-17, 12:02-12:47 BRT)

Measured with NDS_PACE_IRQ=0 (continuous frame times, 60-340 s), autopilot HUD builds, melonDS.

| build | corridor fps / p99 / >4vb / <=3vb | long route fps / p99 / >4vb / <=3vb |
|---|---|---|
| h0 baseline | 16.5 / 10 / 16.0% / 61.8% | 16.6 / 11 / 19.8% / 62.9% |
| h1 NDS_FACE_SCALE=1 | 16.6 / 9 / 18.3% / 62.6% | 17.1 / 10 / 19.4% / 64.0% |
| h2 spu 32-bit divisions | 16.5 / 10 / 17.3% / 66.0% | 16.6 / 11 / 20.0% / 62.8% |
| h4 h2 + face in ITCM | 16.8 / 10 / 16.8% / 67.7% | 16.8 / 10 / 20.4% / 61.8% |
| h5 h4 + XA cap 4 | 16.9 / 10 / 16.8% / 67.0% | 16.9 / 10 / 20.8% / 61.8% |

- NDS_FACE_SCALE: more frames over 4 vb in corridor and forest (forest 3.6% -> 5.6%): left off.
- spu_tick did 64-bit divisions every tick (__udivmoddi4, 1% of the profile): now 32-bit when the values fit.
  Neutral in the frame log, kept (no behaviour change).
- nds_native_face in ITCM (NDS_FACE_ITCM, default 1): +0.2-0.3 fps on each route pair; misses within noise.
- XA catch-up cap 10 -> 4 vblanks (NDS_XA_CATCHUP_CAP): dialogue spike frames read 12-13 CD sectors instead of
  20-28; their mean length 9.3 -> 7.4 vb; 0 XA starves. Kept.
- Corridor spike clusters (10/16 vb at 80, 103, 126, 150 s): they repeat with the autopilot loop (~23 s) at the same
  poly count (418-427), with no uploads, CD reads or swap waits, and the profile of that window matches the normal one.
  So it is a place on the route, likely game-side work (map cell / AI) rather than a renderer path. Open: a profiler
  that samples only frames over 6 vb would name it.
- The forest ks_load timing broke in the h2b/h5 forest runs (corridor-like histograms): forest numbers of this round
  are not comparable with h0-F.

## Spike profiler and the sound key-on wait (2026-12-17, 12:44-13:29 BRT)

- MML1_PROF_SPIKE=<vb> (with MML1_PROF=<start vb>, MML1_PROF_END=<vb>): the 1 kHz PC sampler keeps only the samples
  of frames that took at least <vb> vblanks. ft.txt L lines now also carry per-frame virtual vblanks, idle wait (1/16
  vb), logic ticks and VSync calls.
- Corridor frames >= 9 vb: 57% CP15_WaitForInterrupt, plus pc_spu_key_on and cpsrEnableInterrupts, while the frame
  had only 2 virtual vblanks and no idle wait in the clock pacing. The wait was soundPlaySampleChannel, which blocks
  in fifoWaitValue32 until the ARM7 replies; at the route's sound events that took 10-16 vblanks.
- Fix (NDS_SND_ASYNC, default 1): key-on sends the same SOUND_PLAY_MESSAGE with fifoSendDatamsg and does not wait;
  stale replies are dropped before the next send. 0 XA starves.
- Player mesh eye-space vertex cache (NDS_MESH_VCACHE, default 1): neutral alone (h7: corridor -0.2, long +0.2 fps).

| build (NDS_PACE_IRQ=0) | corridor fps / p99 / >4vb / <=3vb | long route | forest |
|---|---|---|---|
| h5 (12:29 release) | 16.9 / 10 / 16.8% / 67.0% | 16.9 / 10 / 20.8% / 61.8% | 16.2 / 6 / 5.6% / 31.2% |
| h8 async key-on + vcache | 18.9 / 6 / 5.5% / 75.1% | 22.0 / 6 / 5.6% / 83.1% | 16.3 / 6 / 5.5% / 33.1% |

- Forest runs: the earlier 'broken' forest runs were launched with AP=ctl.press (the autopilot started a new game)
  or melonDS died at start (toml serialization error). ks_load.txt works unchanged when launched without AP and at
  most 3 instances.
- Follow-up A/B on top of h8: NDS_MESH_VCACHE=0 gives corridor 20.2 fps / p99 5 / 3.7% >4vb / 84.1% <=3vb, long route
  21.9 / 6 / 5.7% / 81.9% (equal). The cache is now off by default.
- Presented cadence with the adaptive IRQ pacing (p8, corridor): 17.4 fps, p99 5 vb, 2.6% >4vb, 57% of swaps at 3 vb.

## XA start, disc seeks, test-run robustness (2026-12-17, 13:29-14:14 BRT)

- XA channel start (NDS_XA_ASYNC, default 1): both channel messages go out back to back without waiting for the ARM7.
  Long route 21.9 fps either way, 0 XA starves.
- Long-route 10-13 vb frames (108-114 s, ~590 polys): spike profile (MML1_PROF_SPIKE=8, 95-125 s) was get_fat 12.5%,
  DLDI 12.1%, f_lseek 8.2%, move_window 2.7%: FatFs walking the disc image's cluster chain from the start on a
  backward seek (the frames with exactly 1 CD read, the XA stream start). Fix (NDS_CD_FASTSEEK, default 1):
  fatInitLookupCacheFile on the image (FatFs fast seek; 8 KB max, shrunk to fit). Frames >= 10 vb on the long route
  4 -> 2, no 11-13 vb frames left. What remains at 8-10 vb is XA streaming itself: 12-13 sectors read per frame (the
  drive reads every interleaved sector of an XA file, 7 of 8 of them other channels).
- nds_native_entry: hoisting the entry origin's scratchpad reads gave corridor 20.3 / long 20.8 fps (long -1.1):
  not kept.
- Corridor fps moves between about 18.8 and 20.3 between builds with no corridor-relevant change (h9 20.2, h10 18.8,
  h12 20.3): code layout. Corridor-only differences under ~1.5 fps are not evidence.
- Test scripts (mml1-work/run_mel3.sh, vrec.sh): unique display number via a lock dir, the config restored and melonDS
  restarted (up to 4 tries) when it dies at start (toml::serialization_error). Never edit them while runs are
  going: bash reads scripts as it runs, and an edit broke three runs.

## XA interleave prediction, clock lines (2026-12-17, 14:10-14:55 BRT)

- NDS_XA_PREDICT (default 1, cd_nds.c): once two sectors of the playing stream's (file, channel) were read exactly
  'stride' LBAs apart, the LBAs between the last one and the next are not read from the SD at all; only the header /
  subheader bytes the drive's filter looks at are written (same file, another channel, audio + real-time). Any LBA off
  the pattern (a seek) drops the stride and the next sectors are read and learned again. Verify build
  (NDS_XA_PREDICT_VERIFY, reads them anyway): 852 predictions on the long route, 0 wrong. 804 sectors skipped per long
  route run, 0 XA starves.
- pc_clock_lines (VSync(1), ~22 calls per frame) wrapped (src/nds/clock_lines_nds.c): the same floor(now * 263 / 150)
  carried incrementally with 32-bit arithmetic instead of a 64-bit division per call.
- mvmva_core / palette uploads: not changed. In the long route's >= 7 vb frames the profile is now render-bound
  (nds_native_entry 11.5%, nds_native_face 11.5%, ntex_bind 6.2%, memcpy 6.1%, mvmva_core 3.0%).
- Reused build dirs keep their old rules.mk (source list): a new src/nds/*.c is missing there and the link fails.
  Use a fresh BUILD dir after adding a source file.

| build (no pacing) | long route fps / p99 / >4vb / <=3vb / frames >= 8 vb | forest |
|---|---|---|
| h13 (= 13:59 release) | 21.9 / 6 / 5.7% / 82.8% / 13 | 16.2 / 6 / 5.7% / 31.7% |
| h14 XA prediction | 22.1 / 6 / 5.1% / 83.3% / 6 | 16.3 / 5 / 4.2% / 29.9% |
| h15 + clock lines | 22.0 / 6 / 5.3% / 82.6% / 6 | 16.3 / 5 / 3.0% / 28.1% |

Adaptive (release default): corridor 17.1 / 5 / 2.6% (p13), long 16.6 / 6 / 5.5%, forest 15.3 / 4 / 0.1% (p15).

## Round 2026-12-17 14:44 BRT: memcpy callers / render-bound frames

- MML1_MEMCPY_PROF (memcpy_nds.c) records each memcpy caller over vb 5700-7500 and prints M lines in ft.txt. Long route, by bytes: LoadImage 7728 calls / 7.9 MB, pc_cd_image_read 829 / 1.9 MB, f_read 0.5 MB. By call count: Mesh_draw_textured (4 call sites, ~27.5k calls each, 8 bytes per call), plus ScaleMatrix and MulMatrix0.
- NDS_LOADIMAGE_DIRECT (loadimage_nds.c, linked with --wrap=LoadImage): when the source is word-aligned, feeds the words straight to gpu_soft_gp0 with no staging copy.
- NDS_MEMCPY_SMALL: fast paths for 8- and 4-byte copies.
- A/B, no pacing (fps / p99 / >4 vb / frames >=8 vb):
  - long h15 22.0/6/5.3%/6; h17 22.2/6/5.0%/3.
  - Same pair with NDS_LAYOUT_PAD=48: h15p 22.0/6/5.3%/11; h17p 22.2/6/5.0%/3. The result holds across layouts.
  - forest h15 16.3/5/3.0%; h16 16.3/5/3.9%; h17 16.3/5/4.2%.
- Verdict: marginal. Long route +0.2 fps with fewer spikes; forest fps unchanged and slightly more 5 vb frames. Not a clear win over h15, so the release zip (rN15, 14:34) was NOT replaced. Both switches stay on in the branch (neutral to slightly positive).
- Still open: ntex_bind and nds_native_face/entry inner loops. ITCM has only ~1.1 KB free, so entry (3.2 KB) does not fit.

## Round 2026-12-17 15:09 BRT: ITCM audit, nds_native_entry

- ITCM (31644 / 32768 bytes) holds: gpu_soft_gp0 10.3 KB (only 0.4% of the slow-frame samples), nds_native_face 3.1 KB, ntex_bind 3.4 KB, rtpt_sf1 2.9 KB, rtps_vertex 2.0 KB, mvmva_core 1.9 KB, sprite_aa_pass 1.8 KB, pc_gte_cmd 1.7 KB, rtps_sf1 1.2 KB, small GTE helpers, walk_ot, ps1_to_host and the libnds IRQ/cothread code.
- New switches (defaults unchanged):
  - NDS_GP0_ITCM=0: gpu_soft_gp0 moves to main RAM.
  - NDS_AA_ITCM=0: sprite_aa_pass moves to main RAM.
  - NDS_ENTRY_ITCM=1: nds_native_entry goes into ITCM. It fits once gp0 is out (ITCM end 0x01ff5fb4).
  - NDS_ENTRY_CULL_FIRST=1: the 32-bit off-screen test runs before the 64-bit NCLIP determinant. Both tests only cull, so the drawn faces are the same.
- A/B, no pacing (fps / p99 / >4 vb / frames >=8 vb; forest without the last column):
  - h17 (baseline): long 22.2/6/5.0%/3; forest 16.3/5/4.2%.
  - i1 (gp0 out + entry in ITCM): long 22.3/6/4.6%/11 (same with NDS_LAYOUT_PAD=48); forest 16.4/5/3.6%.
  - i2 (i1 + cull first): long 21.4/6/5.4%/18; forest 16.3/5/4.0%.
  - c2 (h17 + cull first): long 22.3/6/5.0%/6.
- Verdict: no real win. i1 gains +0.1 fps but has more long-route spikes, and cull-first is noise. Defaults left unchanged; the release zip (rN15, 14:34) was not replaced.
- ntex_bind already returns early on a last-bind or per-frame bind-cache hit; nothing obvious left there.

## Round 2026-12-17 15:25 BRT: per-face work in nds_native_face / nds_native_entry

- Mapped the spike-profile samples (sp3-L) to individual instructions (tools on the box: /workspace/mml1-work/profasm.py and proflines.py).
  - nds_native_face: the largest single cluster (~30 of 158 samples) is the per-face 16-word MTX_LOAD_4x4 store loop. The samples land on the load right after each FIFO store, which looks like write-buffer stalls on the GX port. Another ~20 samples sit after the VTX_16 stores. The face's own ALU work (uv min/max, colours, ntex_bind cache hit) is small.
  - nds_native_entry: the hot spot is the 4-corner 3x3 transform (36 MLA per face, with register spills to the stack), which the culling and depth decisions need. The 64-bit NCLIP triple product is a smaller share.
- Diagnostic builds (do not draw correctly; switches NDS_DIAG_NOMTX / NDS_DIAG_NOGX, off by default), no pacing:
  - d1, no per-face matrix load: long 23.1 / 6 / 4.7% (h17 22.2 / 6 / 5.0%).
  - d2, no GX writes at all for native faces: long 23.0 / 6 / 4.7%; forest 18.4 / 5 / 3.4% (h17 16.3 / 5 / 4.2%; the 4 vb frames mostly become 3 vb).
  - These are upper bounds: the per-face GX submission (mostly the 4x4 matrix that carries the painter depth zp) is worth up to ~0.9 fps on the long route and ~2 fps in the forest.
- Why it is not a quick fix: the depth that gives painter order must be constant over the face (z/w = zp). That needs zp in a matrix for every face. Translation (MTX_TRANS) adds a constant, not a multiple of w. MTX_SCALE needs a restore (36 + 22 GE cycles, tried as NDS_FACE_SCALE: worse). Identity + scale on the projection matrix is about 43 GE cycles against 34 for the load. Sharing zp between faces would flip draw order inside an OT bucket (the DS has no LEQUAL test).
- No change kept this round; the release zip (rN15, 14:34) was not replaced.
- Realistic remaining >1 fps work (multi-round, visual-risk):
  - (a) Write all GX commands into the RAM queue and drain it by DMA in GXFIFO mode (CPU code in ITCM / DTCM keeps running), so the CPU no longer pays the I/O store stalls.
  - (b) Submit native faces front to back with one depth and the camera matrix loaded once per key, which drops the per-face matrix. This needs reordering the walk and separate handling of translucent polygons.

## Round 2026-12-18 00:03 BRT: Cutscene optimization (XA pipeline + Mesh_draw_textured)

- Audited cutscene paths: only the PS1 LOGO uses MDEC/STR (skipped on DS boot); all in-game cutscenes are 100% in-engine 3D + XA audio.
- Added reproducible opening-cutscene benchmark (/workspace/mml1-work/cutscene_intro.press: New Game without START skip at cd:12+90; plays the full ~2 min opening cutscene).
- Profiled the heavy opening cutscene shot (prcs1, t=27-33s, 17.6 fps no-pacing / 14.9 fps adaptive, 625 polys, 798 emulated GTE verts, 229 NCLIPs/frame):
  1. XA audio pipeline was ~18.5% of CPU (pc_xa_decode_sector 6.9%, xa_write 3.8%, pc_xa_mix 3.5%, dldi_data_end 2.6%, xa_out 1.7%). Root cause: xa_out chunked 37.8 kHz audio into 64-frame calls to xa_write (32 calls/sector), and each xa_write ran DC_FlushRange(s_xa, 32 KB) inside enterCriticalSection() (~1 MB flushed per sector), plus branchy asr() and temp buffers in pc_xa_decode_sector + separate pc_xa_mix.
  2. Mesh_draw_textured was un-accelerated emulated PS1 GTE (~10-13% of CPU: nds_gte_rtpt_sf1 4.7%, pc_gte_divide 2.5%, Mesh_draw_textured 1.9%, submit_polygon 2.8%, etc.).
- Changes (both default on, toggleable):
  - NDS_XA_FAST (src/nds/spu_nds.c): fused XA-ADPCM decode (register hist, single-shift 4/8-bit expand, no raw28 temp) + inline CdMix (identity fast path) + single-pass 37.8 kHz halving directly into the ring + range-only DC_FlushRange once per sector.
  - NDS_NATIVE_TEXTURED (src/nds/native/native_model_game.inc + src/nds/patches/game_800203A8.patch): native DS GX kind-3 packet path for Mesh_draw_textured with a generation-tagged 256-vertex eye-space cache. Drops NCLIP from 229 -> 0 and emulated GTE verts from 798 -> 39 in the opening cutscene.
- A/B results (0 XA starves across all runs):
  - Heavy opening cutscene shot (t=22-49s):
    - No pacing: cs0 17.61 fps (3.38 vb/f) -> cs1 (+XA_FAST) 19.61 fps (3.05 vb/f) -> cs2 (+NATIVE_TEXTURED) 23.03 fps (2.59 vb/f, +5.42 fps / -23% CPU).
    - Adaptive: cs0 15.39 fps (3.97 vb/f) -> cs1 17.34 fps (3.56 vb/f) -> cs2 18.89 fps (3.26 vb/f, +3.50 fps).
  - Full opening cutscene (t=22-145s):
    - No pacing: 24.96 -> 26.48 fps (+1.52 fps); Adaptive: 18.10 -> 19.67 fps (+1.57 fps, p99 5 -> 4 vb, >4vb 1.3% -> 1.0%).
  - Forest (no pacing): h17 16.3 fps / 4.2% >4vb -> cs2 16.4 fps / 3.4% >4vb (improved).
  - Long route (no pacing): h17 22.2 -> cs2 20.9 fps (known ~1.5 fps main-RAM code layout swing).
- Release packaged from fresh build/rCS2 into /workspace/mml1-nds-builds/release/mml1_nds_release.zip (previous backed up as mml1_nds_release_2026-12-17_1434.zip). Boot-tested on forest save card (rCS2-F/s0120.png clean). Recorded 100 s opening cutscene clip /workspace/prints/mml1_cutscene_2026-12-18.mp4 (0 mid-cutscene black frames; only initial 6-frame fade-in; AAC stereo audio verified at -18.9 dB mean / -1.4 dB peak).

## Round 2026-12-18 03:30-04:15 BRT: Real-Hardware Overhaul (Flicker/Black-Flash, Cutscene Sync, R4 Stutters, FPS)

Real-hardware feedback on Nintendo DSi XL via R4 (DS mode 67 MHz / 4 MB) reported: frequent freezes/stutters, cutscene lag & audio desync, bogging down in heavy areas, flickering/disappearing objects/characters/HUD, and black-flashing scenery.

Root causes found & structural fixes applied (all toggleable, default on):
1. **Atomic VBlank/Swap Handoff & Empty-Frame Black-Flash Guard (`src/nds/gpu_nds.c`):**
   - `nds_gpu_end_frame()` previously set `s_pace_req = 1` before `g_flush_deferred = 1` and `ntex_after_flush()` without a critical section: a VBlank IRQ between those writes could leave `g_flush_deferred` stuck at `1` (freeze) or race the VRAM bank double-buffer. Now wrapped in `enterCriticalSection()` / `leaveCriticalSection()` in strict order.
   - `nds_gpu_present()` now refuses to flush an empty 0-polygon frame when a full-screen clear (`GP0 02h`) runs after `NDS_EARLY_FLUSH` (eliminating periodic 1-frame black flashes).
   - Default `NDS_PACE_IRQ` changed from `3` (adaptive 2-4, which throttled 20-28 fps scenes down to 15 fps and compounded cutscene desync) to `0` (direct `glFlush(0)`, unlocking full 20-29 fps and removing deferred-IRQ swap races).
2. **Texture/Palette Pool Overflows & HUD/Character Disappearance (`src/nds/gpu_tex_nds.c`, `src/nds/gpu_nds.c`):**
   - `odump.txt` proved the opening cutscene had 1,354 texture pool overflows (up to 10 overlapping band fragments of a single 8-unit 4bpp page consuming 32/64 VRAM units!).
   - `NDS_TEX_BUDDY` (default 1): binary-buddy band alignment (`[0..1],[2..3],[4..5],[6..7],[0..3],[4..7],[0..7]`) for 4bpp and A3I5 textures right in `ntex_bind()` before bind-cache hashing. Drops heavy-cutscene overflows from **419 -> 0** (`smax 64 -> 56`) and keeps Forest at **0 overflows** (`smax = 50/64`, 14 units free).
   - `NDS_TEX_RESERVE` (default 1, `TEX_RESERVE = 4`): reserves 16 KiB of texture VRAM for 2D/HUD/UI sprites under pressure without re-arming `s_last_over_frame` in a loop.
   - Rebalanced palette pool: `PAL4_ENTRIES` 448 -> 384 (12 KiB), `PAL8_ENTRIES` 4 -> 8 (4 KiB, **2x 8bpp palette capacity**).
   - `NDS_HUD_RESERVE` (default 1): caps 3D polygons/vertices at 1750 / 5200, reserving 200 polys / 600 verts for 2D HUD/dialogue up to 1950 / 5800 so HUDs never disappear in heavy scenes.
3. **256-Slot Native Matrix Ring & Direct GX Matrix Emit (`src/nds/gpu_nds.c`, `src/nds/native/*.inc`):**
   - `NMTX_RING` expanded from **64 -> 256** using unused header bits 19-20 of `w0`. Eliminates native matrix refusals (`g_nmtx_refused`: **13,632 -> 0** in Forest, **1,515 -> 0** in Cutscene).
   - Eliminated 16-word stack bounce `m16[16]` and replaced 3 of 4 64-bit multiplies with exact 32-bit `((s_nbase[i][3] >> 8) * zp) >> 4` in `nds_native_face_z()`.
4. **Cutscene XA Audio Sync (`src/nds/gpu_nds.c`, `NDS_XA_SYNC_SKIP=1`):**
   - During XA audio streaming (`nds_spu_cd_streaming()`), tracks a clamped sliding frame-time debt against the 30 Hz (2 vb/tick) cutscene clock and skips at most 1-in-2 renders (without flushing a black frame) only when behind, decaying debt on fast frames so 28-30 fps shots run at full 28.9-29.9 fps with 0% audio drift.
5. **Real-R4 Flashcard I/O Buffering (`src/nds/cd_nds.c`, `NDS_CD_IOBUF=8192`):**
   - Sets an 8 KiB stdio buffer (`setvbuf`) on the disc image `FILE*` to avoid 3+ unaligned 1 KiB FatFs/DLDI transactions per 2352-byte XA sector on real flashcards.

Verified A/B results (melonDS, DS mode 4 MB / 67 MHz, 0 GX overflows, 0 line-buffer underflows, 0 XA starves):
- Opening cutscene heavy shot (22-49s): **22.76 -> 23.81 fps** (+1.05 fps vs no-pacing; **+4.9 fps** vs old adaptive 18.89 fps), texture overflows **419 -> 0**, dropped polys **419 -> 0**, `smax` **64 -> 56**, `g_nmtx_refused` **1,515 -> 0**.
- Opening cutscene full (22-138s): **28.9 fps** on dialogue/closeup shots (vs old adaptive 19.67 fps), `LOGIC: 28.9/s` locked to XA clock, 0 black frames.
- Forest (`slot_final.mcd`): **16.3 fps** (vs old adaptive 15.3 fps), **0 texture overflows**, **0 dropped polys**, `smax = 50/64`, `g_nmtx_refused` **13,632 -> 0**, `Heap: 120K`.
- Note: Equal-`zp` front-to-back native batching (`NDS_FTB_BATCH`) was tested (+1.0 fps) but disabled by default (`0`) after screenshot inspection revealed ±1 LSB DS GX fixed-point Z rounding errors on overlapping faces. `NDS_GXQ_DMA` was also A/B tested (-0.26 fps vs CPU loop due to `DC_FlushRange` + blocking wait) and left off (`0`).
