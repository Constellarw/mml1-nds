    .ps1arena (NOLOAD) :
    {
        . = ALIGN(4096);
        /* Guard gap so no BSS object ends immediately at g_arena */
        . += 4096;
        g_arena = .;
        *(.ps1ram)
        *(.psxprim)
        g_arena_end = .;
    } >ewram :NONE
