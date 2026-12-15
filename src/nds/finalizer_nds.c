#include "finalizer.h"

#include <stddef.h>

typedef void (*PcSignalFinalizer)(void);

static PcSignalFinalizer g_finalizer;
static PcSignalFinalizer g_signal_finalizers[PC_SIGNAL_FINALIZERS];

void pc_runtime_set_finalizer(void (*fn)(void)) {
    g_finalizer = fn;
}

void pc_runtime_finalize(void) {
    if (g_finalizer != NULL) {
        g_finalizer();
    }
    pc_runtime_signal_finalize();
}

int pc_runtime_add_signal_finalizer(void (*fn)(void)) {
    size_t i;

    for (i = 0; i < PC_SIGNAL_FINALIZERS; i++) {
        if (g_signal_finalizers[i] == fn) {
            return 0;
        }
        if (g_signal_finalizers[i] == NULL) {
            g_signal_finalizers[i] = fn;
            return 0;
        }
    }
    return -1;
}

void pc_runtime_signal_finalize(void) {
    size_t i;

    for (i = 0; i < PC_SIGNAL_FINALIZERS; i++) {
        if (g_signal_finalizers[i] != NULL) {
            g_signal_finalizers[i]();
        }
    }
}
