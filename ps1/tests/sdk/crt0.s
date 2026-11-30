# crt0 for ps1-tests programs on the PS1 layer: heap, main, exit. Our own code.
	.set noreorder
	.weak	main
	.weak	_Z4mainv
	.section .text.start, "ax"
	.global _start
_start:
	addiu	$sp, $sp, -24
	sw	$ra, 20($sp)
	la	$a0, __heap_start
	lui	$a1, 0x801c
	jal	InitHeap
	subu	$a1, $a1, $a0
	la	$t0, main		# C main, or C++'s (clang -ffreestanding doesn't treat main as special)
	bnez	$t0, 2f
	nop
	la	$t0, _Z4mainv
2:	jalr	$t0
	nop
	jal	exit
	move	$a0, $v0
1:	b	1b
	nop

# BIOS calls: li t2, table; jr t2; li t1, function (in the delay slot)
	.macro bios table, n, name
	.global \name
\name:
	li	$t2, \table
	jr	$t2
	li	$t1, \n
	.endm
	.text
	bios 0xa0, 0x3f, printf
	bios 0xa0, 0x33, malloc
	bios 0xa0, 0x34, free
	bios 0xa0, 0x39, InitHeap
	bios 0xa0, 0x44, FlushCache
	bios 0xb0, 0x38, exit
	bios 0xb0, 0x3d, putchar

	.global EnterCriticalSection
EnterCriticalSection:
	li	$a0, 1
	syscall
	jr	$ra
	nop
	.global ExitCriticalSection
ExitCriticalSection:
	li	$a0, 2
	syscall
	jr	$ra
	nop
