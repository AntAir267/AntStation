/* PS1 instruction check: what insn_check.c (translated side) and insn_oracle.c (the IOP core's interpreter with
   the R3000 load delay around it) share. Plain types only: the two files include different runtimes. */
#pragma once
#include <stdint.h>

enum { F_MEM = 1, F_EQ = 2, F_ALIGN4 = 4, F_ALIGN2 = 8, F_ANY = 16 };
#define BUF_ADDR 0x80100000u
#define BUF_SIZE 0x1000u

typedef struct TestCase {
    uint32_t entry;
    const char *name;
    int flags, base, imm, eqa, eqb;   /* F_MEM: register `base` is set so base + imm lands in the buffer */
} TestCase;

typedef struct TestState {
    uint32_t r[32], hi, lo;
    uint32_t cop0[32], gd[32], gc[32];
    uint8_t buf[BUF_SIZE];
} TestState;

/* insn_oracle.c */
void oracle_load_image(const uint32_t *words, int n, uint32_t base);
/* runs from entry until pc reaches sentinel; 0 = done, -1 = step limit or an unknown instruction */
int oracle_run(TestState *s, uint32_t entry, uint32_t sentinel);
