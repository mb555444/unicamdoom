	.arch armv4t
	.syntax unified
	.section .text._start, "ax", %progbits
	.arm

	.global _start
	.type _start, %function
_start:
	/* Ensure SVC mode with IRQ and FIQ masked */
	mrs	r0, cpsr
	orr	r0, r0, #0xC0
	bic	r0, r0, #0x1F
	orr	r0, r0, #0x13
	msr	cpsr_c, r0

	/* Stack just below WAD at 0x003D0000 */
	ldr	sp, =0x003CFFF0

	/* Copy hot loops and LUTs into verified fast internal SRAM windows */
	ldr	r0, =__sram0_lma_start
	ldr	r1, =__sram0_vma_start
	ldr	r2, =__sram0_vma_end
3:
	cmp	r1, r2
	ldrlo	r3, [r0], #4
	strlo	r3, [r1], #4
	blo	3b

	ldr	r0, =__sram1_lma_start
	ldr	r1, =__sram1_vma_start
	ldr	r2, =__sram1_vma_end
4:
	cmp	r1, r2
	ldrlo	r3, [r0], #4
	strlo	r3, [r1], #4
	blo	4b

	/* Clear .bss */
	ldr	r0, =__bss_start
	ldr	r1, =__bss_end
	mov	r2, #0
1:
	cmp	r0, r1
	strlo	r2, [r0], #4
	blo	1b

	/* Install ARM exception handlers at 0x00000004..0x00000034 (RAM) */
	mov	r0, #0
	ldr	r1, =0xE59FF018		/* ldr pc, [pc, #0x18] -> +0x20 */
	str	r1, [r0, #0x04]		/* Undef -> [0x24] */
	str	r1, [r0, #0x08]		/* SWI   -> [0x28] */
	str	r1, [r0, #0x0C]		/* PAbt  -> [0x2C] */
	str	r1, [r0, #0x10]		/* DAbt  -> [0x30] */
	ldr	r2, =exc_undef
	str	r2, [r0, #0x24]
	ldr	r2, =exc_swi
	str	r2, [r0, #0x28]
	ldr	r2, =exc_pabt
	str	r2, [r0, #0x2C]
	ldr	r2, =exc_dabt
	str	r2, [r0, #0x30]

	ldr	r0, =main
	mov	lr, pc
	bx	r0

2:	b	2b

/* Safe CP15 probe: returns ID or 0xDEAD0001 if Undef fires. */
	.global cp15_read_id
cp15_read_id:
	mov	r3, #0
	mrc	p15, 0, r0, c0, c0, 0
	bx	lr

	.data
	.global cp15_probe_active
cp15_probe_active:
	.word 0
	.text

exc_undef:
	/* If cp15_probe_active != 0, return 0xDEAD0001 from Undef safely */
	ldr	r0, =cp15_probe_active
	ldr	r1, [r0]
	cmp	r1, #0
	beq	1f
	ldr	r0, =0xDEAD0001
	movs	pc, lr
1:
	mov	r0, #1
	b	exc_common
exc_swi:
	mov	r0, #2
	b	exc_common
exc_pabt:
	mov	r0, #3
	b	exc_common
exc_dabt:
	mov	r0, #4
exc_common:
	mov	r1, lr
	mov	r2, sp
	ldr	sp, =0x003CFFF0
	ldr	r3, =unicam_report_abort
	bx	r3
