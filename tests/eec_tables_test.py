"""eec.py's one-register switch tables and PATCH_TABLES, on hand-made code: python3 -I tests/eec_tables_test.py"""
import os, struct, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tools'))
import eec

BASE, TAB = 0x100000, 0x101000


class Im:
    def __init__(self, code, table):
        self.m = {BASE + 4 * k: w for k, w in enumerate(code)}
        self.end = BASE + 4 * len(code)
        self.m.update({TAB + 4 * k: w for k, w in enumerate(table)})

    def w(self, a): return self.m[a]
    def loaded(self, a): return a & ~3 in self.m
    def in_text(self, a): return BASE <= a < self.end
    def text_range(self, a): return BASE, self.end


def I(op, rs, rt, imm): return op << 26 | rs << 21 | rt << 16 | imm & 0xffff
def S(rs, rt, rd, sa, f): return rs << 21 | rt << 16 | rd << 11 | sa << 6 | f


SLTIU, BEQ, SLL, LUI, NOP = I(0xb, 4, 2, 3), I(4, 2, 0, 8), S(0, 4, 3, 2, 0), I(0xf, 0, 2, TAB >> 16), 0
ADDU, LW, JR = S(2, 3, 2, 0, 0x21), I(0x23, 2, 2, TAB), S(2, 0, 0, 0, 8)
good = [SLTIU, BEQ, SLL, LUI, ADDU, LW, JR, NOP, NOP, NOP]
targets = [BASE, BASE + 4, BASE + 32]
jr = BASE + 4 * good.index(JR)
fails = checks = 0


def check(name, got, want):
    global fails, checks
    checks += 1
    if got != want:
        fails += 1
        print('FAIL', name, got, want)


check('plain', eec.one_register_table(Im(good, targets), jr), (TAB, targets))
check('operands swapped', eec.one_register_table(Im([S(3, 2, 2, 0, 0x21) if w == ADDU else w for w in good], targets), jr), (TAB, targets))
check('no bound', eec.one_register_table(Im([NOP] + good[1:], targets), jr), None)
check('an entry outside the code', eec.one_register_table(Im(good, targets[:2] + [0x5000000]), jr), None)
check('table cut short', eec.one_register_table(Im(good, targets[:2]), jr), None)
check('index changed in between', eec.one_register_table(Im([SLTIU, BEQ, I(9, 4, 4, 1)] + good[2:], targets), jr + 4), None)
left, tables = [jr], {}
eec.PATCH_TABLES[jr] = (TAB, 3)
check('PATCH_TABLES', (eec.more_tables(Im([NOP] + good[1:], targets), tables, left), left, tables), (1, [], {jr: (TAB, targets)}))
print('eec tables: %d checks, %d failed' % (checks, fails))
sys.exit(fails != 0)
