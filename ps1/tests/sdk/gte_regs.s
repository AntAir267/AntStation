# GTE register access and command helpers for ps1-tests' gte/test-all (its tests.c calls these four). Our own code
# (the test's own gte.s does the same with psn00bsdk macros). _GTE_OP writes the cop2 word into its own code and
# runs it, as the original does: it needs the interpreter (ps1run --interp). The COP2 moves are .word encodings
# (LLVM's assembler has no COP2 mnemonics for MIPS I).
	.set noreorder
	.text
	.global GTE_INIT
GTE_INIT:
	mfc0	$v0, $12
	lui	$v1, 0x4000
	or	$v0, $v0, $v1
	mtc0	$v0, $12
	jr	$ra
	nop

	.global GTE_READ
GTE_READ:
	andi	$a0, $a0, 63
	sll	$a0, $a0, 4
	la	$t0, read_table
	addu	$t0, $t0, $a0
	jr	$t0
	nop
read_table:
	.irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	.word	0x48000000 | (2 << 16) | (\r << 11)	# mfc2
	nop
	jr	$ra
	nop
	.endr
	.irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	.word	0x48400000 | (2 << 16) | (\r << 11)	# cfc2
	nop
	jr	$ra
	nop
	.endr

	.global GTE_WRITE
GTE_WRITE:
	andi	$a0, $a0, 63
	sll	$a0, $a0, 4
	la	$t0, write_table
	addu	$t0, $t0, $a0
	jr	$t0
	nop
write_table:
	.irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	.word	0x48800000 | (5 << 16) | (\r << 11)	# mtc2
	nop
	jr	$ra
	nop
	.endr
	.irp r, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	.word	0x48c00000 | (5 << 16) | (\r << 11)	# ctc2
	nop
	jr	$ra
	nop
	.endr

	.global _GTE_OP
_GTE_OP:
	addiu	$sp, $sp, -8
	sw	$ra, 4($sp)
	lui	$t0, 0x01ff
	ori	$t0, $t0, 0xffff
	and	$a0, $a0, $t0
	lui	$t0, 0x4a00
	or	$a0, $a0, $t0
	la	$t0, op_slot
	sw	$a0, 0($t0)
	jal	FlushCache
	nop
op_slot:
	.word	0x4a000000
	nop
	nop
	lw	$ra, 4($sp)
	addiu	$sp, $sp, 8
	jr	$ra
	nop
