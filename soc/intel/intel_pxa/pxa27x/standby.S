/*
 * Copyright (c) 2026 Takayuki Goto
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief PXA27x standby mode entry
 *
 * Standby stops the core and peripheral clocks, keeps SDRAM in self-refresh
 * and returns to the next instruction when a source enabled in PWER or
 * PKWR fires. As for idle (see arch/arm/core/arm9/xscale_idle.S), the
 * PWRMODE write must not start a cache line, so it is the second word of
 * one, and the instructions after it share that line. Otherwise this
 * follows Linux's pxa_cpu_standby, which also clears the peripheral
 * control hold and the standby status that the wake-up leaves in PSSR.
 *
 * Writes still in the write buffer are drained first, so that none is
 * pending for SDRAM when it goes into self-refresh. Linux gets the same
 * from an uncached read before the PWRMODE write.
 */

#include <zephyr/toolchain.h>

#define PSSR             0x40f00004
#define PSSR_STS         (1 << 3)
#define PSSR_PH          (1 << 4)
#define PWRMODE_STANDBY  2

_ASM_FILE_PROLOGUE

	.section .text.pxa27x_standby, "ax", %progbits
	.balign	32
	.global	pxa27x_standby
	.type	pxa27x_standby, %function
pxa27x_standby:
	ldr	r0, =PSSR
	mov	r1, #(PSSR_PH | PSSR_STS)
	mov	r2, #PWRMODE_STANDBY
	mov	r3, #0
	mcr	p15, 0, r3, c7, c10, 4		/* drain the write buffer */
	b	1f

	.balign	32
1:	mov	r3, r3
	mcr	p14, 0, r2, c7, c0, 0		/* PWRMODE = STANDBY */
	str	r1, [r0]			/* release the pins, clear STS */
	bx	lr
	.ltorg
	.size	pxa27x_standby, . - pxa27x_standby
