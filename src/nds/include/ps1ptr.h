#ifndef NDS_PS1PTR_SHIM_H
#define NDS_PS1PTR_SHIM_H

#include_next "ps1ptr.h"

/* Upstream include/ps1ptr.h emits `@nobits#` for x86-64 ELF, which breaks ARM GAS
 * (`@` begins a line comment and `#` is an immediate prefix). Use `%nobits //` on ARM. */
#ifdef VERSION_PC
#undef PC_NOBITS_SECTION
#define PC_NOBITS_SECTION(name) section(name ",\"aw\",%nobits //")
#endif

#endif /* NDS_PS1PTR_SHIM_H */
