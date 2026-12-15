/* Compile upstream gte.c with pc_gte* symbols renamed to ref_gte* so host tests
 * can directly compare src/nds/gte_nds.c against upstream gte.c bit-for-bit. */
#define pc_gte            ref_gte
#define pc_gte_decode     ref_gte_decode
#define pc_gte_reset      ref_gte_reset
#define pc_gte_mfc2       ref_gte_mfc2
#define pc_gte_mtc2       ref_gte_mtc2
#define pc_gte_cfc2       ref_gte_cfc2
#define pc_gte_ctc2       ref_gte_ctc2
#define pc_gte_lwc2       ref_gte_lwc2
#define pc_gte_swc2       ref_gte_swc2
#define pc_gte_cmd        ref_gte_cmd
#define pc_gte_rtpt_count ref_gte_rtpt_count
#define pc_gte_get_regs   ref_gte_get_regs
#define pc_gte_set_regs   ref_gte_set_regs
#define pc_gte_unr_table  ref_gte_unr_table
#define pc_gte_divide     ref_gte_divide

#include "../upstream/mml1/src/pc/gte/gte.c"
