#include "coro.h"
#include "runtime.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Compact NDS stack default (12 KiB instead of desktop 256 KiB) to fit 4 MB EWRAM. */
#define NDS_CORO_DEFAULT_STACK (12 * 1024)

extern void nds_coro_swap(void **old_sp, void *new_sp);
extern void nds_coro_trampoline(void);

struct PcCoro {
    PcCoro *prev, *next;
    int is_main;
    int doomed;
    void (*entry)(void);
    u8 *stack;
    size_t stack_size;
    void *sp;
};

static PcCoro main_coro = {.is_main = 1};
static PcCoro *current = &main_coro;
static PcCoro *live;
static PcCoro *reap_pending;
static PcCoroFreeHook free_hook;

static void free_coro(PcCoro *c) {
    if (c == NULL || c->is_main) {
        return;
    }
    if (free_hook != NULL) {
        free_hook(c);
    }
    if (c->prev != NULL) {
        c->prev->next = c->next;
    } else if (live == c) {
        live = c->next;
    }
    if (c->next != NULL) {
        c->next->prev = c->prev;
    }
    free(c->stack);
    free(c);
}

static void reap_if_needed(void) {
    if (reap_pending != NULL) {
        PcCoro *d = reap_pending;
        reap_pending = NULL;
        free_coro(d);
    }
}

void nds_coro_run(PcCoro *c) {
    reap_if_needed();
    c->entry();
    ps1_fatal("coro: thread entry returned (PS1 kernel threads must not return)");
}

PcCoro *pc_coro_main(void) {
    return &main_coro;
}

PcCoro *pc_coro_current(void) {
    return current;
}

const u8 *pc_coro_stack_low(const PcCoro *c) {
    if (c == NULL || c->is_main) {
        return NULL;
    }
    return c->stack;
}

void pc_coro_set_free_hook(PcCoroFreeHook hook) {
    free_hook = hook;
}

PcCoro *pc_coro_new(void (*entry)(void), size_t stack) {
    PcCoro *c;
    size_t sz;
    uintptr_t top;
    u32 *frame;

    if (entry == NULL) {
        ps1_fatal("pc_coro_new: NULL entry");
    }
    sz = stack != 0 ? ((stack + 15u) & ~(size_t)15u) : NDS_CORO_DEFAULT_STACK;
    if (sz < 2048u) {
        sz = 2048u;
    }
    c = (PcCoro *)calloc(1, sizeof(*c));
    if (c == NULL) {
        ps1_fatal("pc_coro_new: out of memory for PcCoro");
    }
    c->stack = (u8 *)malloc(sz);
    if (c->stack == NULL) {
        free(c);
        ps1_fatal("pc_coro_new: out of memory for %u-byte stack", (unsigned)sz);
    }
    c->entry = entry;
    c->stack_size = sz;

    /* Align stack top to 16 bytes, then push 9 words (r4..r11, lr).
     * Notice 9 words means after popping 9 words, sp at nds_coro_trampoline is 8-byte aligned
     * if frame starts at (top - 36) and (top % 8 == 0)? Wait:
     * (top) is 16-aligned -> (top - 36) is 4-aligned, and after ldmia 9 words (36 bytes),
     * sp returns to `top` which IS 8-byte (and 16-byte) aligned! */
    top = ((uintptr_t)(c->stack + sz)) & ~(uintptr_t)15u;
    frame = (u32 *)(top - 9u * sizeof(u32));
    memset(frame, 0, 9u * sizeof(u32));
    frame[0] = (u32)(uintptr_t)c;                      /* r4 */
    frame[8] = (u32)(uintptr_t)nds_coro_trampoline;    /* lr */
    c->sp = (void *)frame;

    c->next = live;
    if (live != NULL) {
        live->prev = c;
    }
    live = c;
    return c;
}

void pc_coro_switch(PcCoro *from, PcCoro *to) {
    if (from == NULL || to == NULL) {
        ps1_fatal("pc_coro_switch: NULL coroutine");
    }
    if (from != current) {
        ps1_fatal("pc_coro_switch: `from` is not the active coroutine");
    }
    if (to->doomed) {
        ps1_fatal("pc_coro_switch: cannot switch to doomed coroutine");
    }
    if (from == to) {
        return;
    }
    if (from->doomed) {
        reap_pending = from;
    }
    current = to;
    nds_coro_swap(&from->sp, to->sp);
    reap_if_needed();
}

void pc_coro_destroy(PcCoro *c) {
    if (c == NULL) {
        return;
    }
    if (c->is_main) {
        ps1_fatal("pc_coro_destroy: cannot destroy main coroutine");
    }
    if (c->doomed) {
        ps1_fatal("pc_coro_destroy: coroutine already doomed");
    }
    if (c == current) {
        c->doomed = 1;
        return;
    }
    free_coro(c);
}

void pc_coro_release_all(void) {
    PcCoro *c = live;
    while (c != NULL) {
        PcCoro *next = c->next;
        if (c != current) {
            free_coro(c);
        }
        c = next;
    }
}
