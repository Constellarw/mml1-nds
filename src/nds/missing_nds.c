#include "finalizer.h"
#include "kernel.h"
#include "missing.h"
#include "pc_hooks.h"
#include "r4.h"
#include "runtime.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

PC_MISSING_SECTION unsigned long pc_missing_func(u32 index) {
    const PcMissing *m;
    const void *lr = __builtin_return_address(0);
    u32 off = 0;
    const char *caller;

    if (index >= pc_missing_func_count) {
        ps1_fatal("pc_missing_func: index %u out of range", (unsigned)index);
    }
    m = &pc_missing_funcs[index];
    pc_runtime_finalize();
    caller = pc_r4_host_name(lr, &off);
    ps1_fatal("missing func %s (0x%08X) from %s+0x%x", m->name, m->addr, caller ? caller : "?", (unsigned)off);
}

PC_MISSING_SECTION unsigned long pc_missing_lib(u32 index) {
    const void *lr = __builtin_return_address(0);
    u32 off = 0;
    const char *caller;

    if (index >= pc_missing_lib_count) {
        ps1_fatal("pc_missing_lib: index %u out of range", (unsigned)index);
    }
    pc_runtime_finalize();
    caller = pc_r4_host_name(lr, &off);
    ps1_fatal("missing lib %s (0x%08X) from %s+0x%x", pc_missing_libs[index].name, pc_missing_libs[index].addr,
              caller ? caller : "?", (unsigned)off);
}

PC_MISSING_SECTION void pc_missing_stop(const char *name, const char *why) {
    static const char prefix[] = "func_";
    const char *hex = strstr(name, prefix);
    u32 addr = hex != NULL ? (u32)strtoul(hex + strlen(prefix), NULL, 16) : 0;

    pc_runtime_finalize();
    ps1_fatal("missing stop %s (0x%08X): %s", name, addr, why);
}

PC_MISSING_SECTION void pc_hook_stale_tail(const char *sym) {
    pc_missing_stop(sym, "tail entered from stale st0e copy");
}

PC_MISSING_SECTION void pc_hook_stale_tail_entry(const char *file, const char *name) {
    char sym[160];
    const char *end = strrchr(file, '/');
    const char *unit = end;

    if (end == NULL) {
        snprintf(sym, sizeof(sym), "%s", name);
    } else {
        while (unit > file && unit[-1] != '/') {
            unit--;
        }
        snprintf(sym, sizeof(sym), "%.*s:%s", (int)(end - unit), unit, name);
    }
    pc_hook_stale_tail(sym);
}
