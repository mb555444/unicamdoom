/*
 * Stage-2 bare-metal RAM loader for UniCam (8 MiB SDRAM: 0x00000000..0x007FFFFF).
 *
 * Uploaded by host via firmware RAM hook into temporary BSS (0x00400000),
 * or relocated to STAGE2_ADDR (0x007FF000), and entered via jump command.
 *
 * On entry:
 *   1. Immediately disables IRQ + FIQ and enters SVC mode (stops firmware RTOS).
 *   2. Relocates itself to 0x007FF000 if not already running there, resets SP.
 *   3. Masks INTC (0x0C800000), clears EN50221 IRQ flags (0x0D400008).
 *   4. Sends 4-byte "DOOM" banner over 0x0D400000 TX FIFO.
 *   5. Loops accepting 12-byte commands [cmd:4][addr:4][len:4]:
 *        cmd=1: receive `len` bytes to `addr`, return [xor32:4][len:4]
 *        cmd=2: jump to `addr`
 *        cmd=3: send `len` bytes from `addr`
 */
	.arch armv4t
	.syntax unified
	.arm
	.text
	.global _start
_start:
	/* Mask IRQ + FIQ immediately */
	mrs	r0, cpsr
	orr	r0, r0, #0xC0
	bic	r0, r0, #0x1F
	orr	r0, r0, #0x13		/* SVC mode, IRQ/FIQ disabled */
	msr	cpsr_c, r0

	/* Set stack at top of 8 MiB minus 4 KiB loader slot */
	ldr	sp, =0x007FEFF0

	/* Check if already running at 0x007FF000 */
	adr	r0, _start
	ldr	r1, =0x007FF000
	cmp	r0, r1
	beq	relocated

	/* Copy 1024 bytes from current PC (_start) to 0x007FF000 and jump there */
	mov	r2, r1
	mov	r3, #1024
1:
	ldr	r4, [r0], #4
	str	r4, [r2], #4
	subs	r3, r3, #4
	bne	1b
	bx	r1

relocated:
	/* Mask all interrupts in INTC (0x0C800000) */
	mov	r0, #0x0C800000
	mov	r1, #0
	strb	r1, [r0, #0]
	mov	r1, #0x3F
	strb	r1, [r0, #4]

	/* Disable timer IRQs and ack pending in 0x0C400000 */
	mov	r0, #0x0C400000
	mov	r1, #0
	str	r1, [r0, #8]
	mov	r1, #7
	str	r1, [r0, #4]

	/* r4 = 0x0D400000 EN50221 FIFO controller */
	ldr	r4, =0x0D400000
	mov	r1, #0x3F
	str	r1, [r4, #8]

	/* Send 4-byte "DOOM" ready banner */
1:
	ldr	r2, [r4, #0x18]
	tst	r2, #2
	beq	1b
	mov	r1, #4
	str	r1, [r4, #0x0C]
	mov	r3, #'D'
	str	r3, [r4, #0x20]
	mov	r3, #'O'
	str	r3, [r4, #0x20]
	str	r3, [r4, #0x20]
	mov	r3, #'M'
	str	r3, [r4, #0x20]

cmd_loop:
	/* Read 12-byte command header from RX FIFO into stack [sp..sp+11] */
	mov	r6, sp
	mov	r7, #12
	bl	rx_exact

	ldr	r5, [sp, #0]		/* cmd */
	ldr	r6, [sp, #4]		/* addr */
	ldr	r7, [sp, #8]		/* len */

	cmp	r5, #1			/* CMD_LOAD */
	beq	do_load
	cmp	r5, #2			/* CMD_EXEC */
	beq	do_exec
	cmp	r5, #3			/* CMD_PEEK */
	beq	do_peek
	b	cmd_loop

do_load:
	mov	r8, r6			/* save base addr */
	mov	r9, r7			/* save len */
	bl	rx_exact

	/* Compute word-wise/byte-wise additive+xor checksum over loaded region */
	mov	r0, r8
	mov	r1, r9
	mov	r2, #0			/* checksum */
chk_loop:
	cmp	r1, #0
	beq	chk_done
	ldrb	r3, [r0], #1
	eor	r2, r2, r3
	add	r2, r2, r2, lsl #3
	ror	r2, r2, #27
	subs	r1, r1, #1
	bne	chk_loop
chk_done:
	str	r2, [sp, #0]
	str	r9, [sp, #4]
	mov	r6, sp
	mov	r7, #8
	bl	tx_exact
	b	cmd_loop

do_exec:
	mov	r0, #0x3F
	str	r0, [r4, #8]
	bx	r6

do_peek:
	bl	tx_exact
	b	cmd_loop

/* rx_exact(r4=0x0D400000, r6=dst, r7=len) -- clobbers r0, r1, r2, r3, r6, r7 */
rx_exact:
	cmp	r7, #0
	bxeq	lr
1:
	ldr	r2, [r4, #0x18]
	tst	r2, #1			/* RX_READY */
	beq	1b
	ldr	r1, [r4, #0x10]		/* RX_LEN */
	cmp	r1, #0
	beq	1b
	cmp	r1, r7
	movhi	r1, r7
	sub	r7, r7, r1
2:
	ldr	r3, [r4, #0x20]
	strb	r3, [r6], #1
	subs	r1, r1, #1
	bne	2b
	b	rx_exact

/* tx_exact(r4=0x0D400000, r6=src, r7=len) -- clobbers r0, r1, r2, r3, r6, r7 */
tx_exact:
	cmp	r7, #0
	beq	tx_wait_idle
	mov	r1, r7
	cmp	r1, #255
	movhi	r1, #255
1:
	ldr	r2, [r4, #0x18]
	tst	r2, #2			/* TX_FREE */
	beq	1b
	str	r1, [r4, #0x0C]
	sub	r7, r7, r1
2:
	ldrb	r3, [r6], #1
	str	r3, [r4, #0x20]
	subs	r1, r1, #1
	bne	2b
	b	tx_exact
tx_wait_idle:
	ldr	r2, [r4, #0x18]
	tst	r2, #2
	beq	tx_wait_idle
	bx	lr
