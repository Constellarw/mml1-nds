#ifndef NDS_SDK_H
#define NDS_SDK_H

/* Isolate libnds <nds/ndstypes.h> 32-bit integer typedefs (`long unsigned int`)
 * from upstream/mml1's `common.h` (`unsigned int`) when both are included in
 * the same translation unit on ARM9. */
#define uint8  nds_sdk_uint8
#define uint16 nds_sdk_uint16
#define uint32 nds_sdk_uint32
#define u8     nds_sdk_u8
#define u16    nds_sdk_u16
#define u32    nds_sdk_u32
#define s8     nds_sdk_s8
#define s16    nds_sdk_s16
#define s32    nds_sdk_s32

#include <nds.h>
#include <fat.h>
#include <filesystem.h>

#undef uint8
#undef uint16
#undef uint32
#undef u8
#undef u16
#undef u32
#undef s8
#undef s16
#undef s32

#endif /* NDS_SDK_H */
