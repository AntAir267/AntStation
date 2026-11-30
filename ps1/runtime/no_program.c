/* PS1 layer: an empty program table, for runs with no translated program (--interp, the ps1-tests programs run
   interpreted): everything goes to the interpreter. Our own code (audit: not generated). */
#include "cpu.h"
const u32 guest_text_start = 0, guest_text_end = 0;
const guest_fn_t guest_table[1] = { 0 };
const u64 guest_image_hash = 0;
const u32 guest_entry = 0;
