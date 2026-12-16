#include "finalizer.h"
#include "nds_port.h"
#include "ps1ptr.h"
#include "runtime.h"

#include "nds_sdk.h"
#include <malloc.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

u8 ps1ram[PS1_RAM_SIZE] __attribute__((PC_NOBITS_SECTION(".ps1ram"), aligned(4096)));
u8 g_scratch[PS1_SCRATCH_SIZE] __attribute__((aligned(64)));

static Ps1FatalHook fatal_hook;

Ps1FatalHook ps1_set_fatal_hook(Ps1FatalHook hook) {
    Ps1FatalHook old = fatal_hook;
    fatal_hook = hook;
    return old;
}

Ps1FatalHook ps1_fatal_hook(void) {
    return fatal_hook;
}

void ps1_fatal(const char *fmt, ...) {
    char msg[320];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    if (fatal_hook != NULL) {
        fatal_hook(msg);
    }

    pc_runtime_signal_finalize();
    nds_console_init();
    nocashMessage(msg);
    printf("\n\x1b[31m[MML1-NDS FATAL]\x1b[39m\n%s\n\nSystem halted. Power off DS.\n", msg);
    fflush(stdout);

    for (;;) {
        swiWaitForVBlank();
        scanKeys();
    }
}

ITCM_CODE void *ps1_to_host(u32 addr) {
    if (addr == 0) {
        return NULL;
    }
    if (addr - PS1_KSEG0_BASE < PS1_RAM_MIRROR_SIZE) {
        return ps1ram + (addr & PS1_RAM_MASK);
    }
    if (addr - PS1_KSEG1_BASE < PS1_RAM_MIRROR_SIZE) {
        return ps1ram + (addr & PS1_RAM_MASK);
    }
    if (addr - PS1_SCRATCH_BASE < PS1_SCRATCH_SIZE) {
        return g_scratch + (addr - PS1_SCRATCH_BASE);
    }
    ps1_fatal("ps1_to_host: bad addr 0x%08x (from %p)", (unsigned)addr, __builtin_return_address(0));
}

void *ps1_to_host_low(u32 addr) {
    return addr < PS1_RAM_SIZE ? (void *)(ps1ram + addr) : ps1_to_host(addr);
}

u32 ps1_from_host_low(const void *p) {
    return p == (const void *)ps1ram ? 0 : ps1_from_host(p);
}

u32 ps1_from_host(const void *p) {
    uintptr_t a = (uintptr_t)p;

    if (a == 0) {
        return 0;
    }
    if (a - (uintptr_t)ps1ram < PS1_RAM_SIZE) {
        return PS1_KSEG0_BASE + (u32)(a - (uintptr_t)ps1ram);
    }
    if (a - (uintptr_t)g_scratch < PS1_SCRATCH_SIZE) {
        return PS1_SCRATCH_BASE + (u32)(a - (uintptr_t)g_scratch);
    }
    ps1_fatal("ps1_from_host: bad ptr 0x%08x", (unsigned)a);
}

u32 ps1_arena_off(const void *p) {
    uintptr_t off = (uintptr_t)p - (uintptr_t)g_arena;

    if (off >= (uintptr_t)(g_arena_end - g_arena) || off >= PS1_ARENA_LIMIT) {
        ps1_fatal("ps1_arena_off: ptr 0x%08x outside arena", (unsigned)(uintptr_t)p);
    }
    return (u32)off;
}

extern u8 *fake_heap_start;
extern u8 *fake_heap_end;

void nds_get_ram_stats(u32 *arena_start, u32 *arena_end, u32 *heap_start, u32 *heap_end, u32 *heap_used, u32 *heap_free) {
    struct mallinfo mi = mallinfo();
    u32 hs = (u32)(uintptr_t)fake_heap_start;
    u32 he = (u32)(uintptr_t)fake_heap_end;

    if (arena_start) *arena_start = (u32)(uintptr_t)g_arena;
    if (arena_end) *arena_end = (u32)(uintptr_t)g_arena_end;
    if (heap_start) *heap_start = hs;
    if (heap_end) *heap_end = he;
    if (heap_used) *heap_used = (u32)mi.uordblks;
    if (heap_free) {
        u32 total = (he > hs) ? (he - hs) : 0u;
        *heap_free = (total > (u32)mi.uordblks) ? (total - (u32)mi.uordblks) : 0u;
    }
}

extern const void *g_mml1_dsl_exports[];
extern const u32 g_mml1_dsl_exports_count;

void nds_keep_dsl_exports(void) {
    volatile u32 idx = 0u;
    const void *volatile p = g_mml1_dsl_exports[idx];
    volatile u32 c = g_mml1_dsl_exports_count;
    (void)p;
    (void)c;
}

/* the out-of-line case of the game build's inline translation (src/nds/include/nds_game_prelude.h) */
void *nds_ps1_to_host_slow(unsigned int addr) {
    return ps1_to_host(addr);
}
