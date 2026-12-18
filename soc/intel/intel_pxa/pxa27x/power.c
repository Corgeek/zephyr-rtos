/*
 * Copyright (c) 2026 Takayuki Goto
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief PXA27x power states
 *
 * PM_STATE_STANDBY is the PXA27x standby mode. The OS timer stops in it, so
 * the kernel cannot wake itself up from there: the state is locked for the
 * policy at boot and only entered through pm_state_force(), until one of
 * the wake-up sources set with pxa_pm_set_wakeup() fires. The uptime does
 * not advance while in standby; the RTC does.
 *
 * The OS timer comes out of standby reset (seen on an SL-C3200: OSCR
 * counting again from 0, OSMR0 and OIER cleared; QEMU keeps them). As
 * Linux's pxa_timer_suspend() and pxa_timer_resume() do, the count, match 0
 * and interrupt enables are put back on the way out: the kernel tick then
 * carries on from where it stopped. The interrupt controller and the clocks
 * come out as they went in. The frequency/voltage change bit is cleared
 * first, as in Linux's pxa27x_cpu_pm_enter().
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/sys_io.h>
#include <soc.h>

#define PWER 0x40f0000cU
#define PRER 0x40f00010U
#define PFER 0x40f00014U
#define PEDR 0x40f00018U
#define PKWR 0x40f00050U
#define PKSR 0x40f00054U
#define PCFR 0x40f0001cU

#define PCFR_FVC BIT(10)

#define OSMR0 0x40a00000U
#define OSCR  0x40a00010U
#define OIER  0x40a0001cU

/* As Linux's MIN_OSCR_DELTA */
#define MIN_MATCH_CYCLES 16U

/*
 * Writes to the RTC reach its 32.768 kHz domain a few of its cycles later,
 * about 100 us; entering standby before then can lose them, so an alarm
 * set just before does not wake the machine. On an SL-C3200 that happened
 * about every other time, and never with this wait.
 */
#define RTC_SETTLE_US 1000U

void pxa27x_standby(void);

static struct pxa_pm_wakeup wake_cause;

void pxa_pm_set_wakeup(const struct pxa_pm_wakeup *wakeup)
{
	sys_write32(wakeup->pwer, PWER);
	sys_write32(wakeup->prer, PRER);
	sys_write32(wakeup->pfer, PFER);
	sys_write32(wakeup->pkwr, PKWR);
}

void pxa_pm_get_wake_cause(struct pxa_pm_wakeup *cause)
{
	*cause = wake_cause;
}

void pm_state_set(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(substate_id);

	if (state != PM_STATE_STANDBY) {
		return;
	}

	/* The voltage change sequencer hangs the chip if set off now */
	sys_write32(sys_read32(PCFR) & ~PCFR_FVC, PCFR);

	/* Start from a clean status, so that it then tells what woke us */
	sys_write32(UINT32_MAX, PEDR);
	sys_write32(UINT32_MAX, PKSR);

	k_busy_wait(RTC_SETTLE_US);

	uint32_t oier = sys_read32(OIER);
	uint32_t osmr0 = sys_read32(OSMR0);
	uint32_t oscr = sys_read32(OSCR);

	pxa27x_standby();

	/*
	 * Interrupts are off, so match 0 may have passed already, and the
	 * pending match does not survive standby: move it just ahead.
	 */
	if ((int32_t)(osmr0 - oscr) < (int32_t)MIN_MATCH_CYCLES) {
		osmr0 = oscr + MIN_MATCH_CYCLES;
	}
	sys_write32(osmr0, OSMR0);
	sys_write32(oier, OIER);
	sys_write32(oscr, OSCR);

	wake_cause.pwer = sys_read32(PEDR) & sys_read32(PWER);
	wake_cause.pkwr = sys_read32(PKSR) & sys_read32(PKWR);
	wake_cause.prer = 0U;
	wake_cause.pfer = 0U;
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);
}

static int pxa27x_pm_init(void)
{
	pm_policy_state_lock_get(PM_STATE_STANDBY, PM_ALL_SUBSTATES);

	return 0;
}

SYS_INIT(pxa27x_pm_init, PRE_KERNEL_2, 0);
