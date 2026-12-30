/*
 * mx6ullevk_siklu_rtc.c
 *
 * The PCF8523 RTC at the start of the board: makes it answer before the PLL is
 * burned over the same bus, turns its clock output off, and decides whether it
 * may switch over to its backup battery.
 *
 * With the switch-over on and a battery that is too weak to run the part and
 * not empty enough to let it reset, the RTC stops answering after a reboot and
 * stays silent until the next one. In such a boot the PLL burn and the eth3
 * SFP cage, which share i2c-0 with it, fail too.
 *
 * SPDX-License-Identifier:	GPL-2.0+
 */

#include <common.h>
#include <i2c.h>
#include <asm/mach-imx/mxc_i2c.h>

#include "siklu_def.h"
#include "siklu_api.h"

#define RTC_CONTROL1                0x00
#define RTC_CONTROL1_SW_RESET       0x58

#define RTC_CONTROL3                0x02
#define RTC_CONTROL3_NO_DETECTION   0x80  /* battery low detection off */
#define RTC_CONTROL3_NO_SWITCHOVER  0x40  /* battery switch-over off */
#define RTC_CONTROL3_PM_MASK        0xe0
#define RTC_CONTROL3_LOW            0x04  /* battery low, read-only */

#define RTC_CLKOUT                  0x0f
#define RTC_CLKOUT_OFF              0x38  /* CLKOUT off, timers off */

/*
 * NXP gives 200 ms to 2 s for the crystal to start after power-on. A healthy
 * part answers the first read, so only a silent one costs this time. Calling a
 * part silent too early would cost a healthy one its time: the software reset
 * sets the flag that marks the time as invalid.
 */
#define RTC_ANSWER_TIMEOUT_MS       2000
#define RTC_POLL_US                 20000

#define RTC_BLIND_RESETS            3
#define RTC_BLIND_RESET_SETTLE_MS   100
#define RTC_BLIND_RESET_ANSWER_MS   200

/* Budget for one register access; the bus rejects transfers transiently. */
#define RTC_ACCESS_TIMEOUT_MS       200

/*
 * How long to watch the low flag after detection was turned on. The datasheet
 * names no time. A depleted battery showed it within 0.3 s. If the flag comes
 * later than this, the Linux driver of EH-769 turns the switch-over off; an
 * older one turns it on at every boot, for any battery.
 */
#define RTC_LOW_WATCH_MS            1000

/* What rtc_watch_low() returns when the flag did not show. */
#define RTC_LOW_CLEAR               (-1)
#define RTC_LOW_UNKNOWN             (-2)  /* not readable, or detection is off */

static const struct siklu_recovery rtc_recovery = {
	.name = "RTC",
	.attempts_env = "rtc_recovery_attempts",
	.last_env = "rtc_recovery_last",
	.fault = "the RTC silent",
	.works = "the RTC answers",
};

static int rtc_answers;
static int rtc_low;

/* What siklu_rtc_boot_arg() hands to Linux. */
static char rtc_boot_arg[96] = "";

static int rtc_read(u8 reg, u8 *val)
{
	int old_bus = i2c_get_bus_num();
	int rc;

	i2c_set_bus_num(CONFIG_SYS_RTC_BUS_NUM);
	rc = i2c_read(CONFIG_SYS_I2C_RTC_ADDR, reg, 1, val, 1);
	i2c_set_bus_num(old_bus);

	return rc;
}

static int rtc_write(u8 reg, u8 val)
{
	int old_bus = i2c_get_bus_num();
	int rc;

	i2c_set_bus_num(CONFIG_SYS_RTC_BUS_NUM);
	rc = i2c_write(CONFIG_SYS_I2C_RTC_ADDR, reg, 1, &val, 1);
	i2c_set_bus_num(old_bus);

	return rc;
}

static int rtc_wait_for_answer(ulong timeout_ms, u8 *control3)
{
	ulong start = get_timer(0);

	while (rtc_read(RTC_CONTROL3, control3) != 0)
	{
		if (get_timer(start) >= timeout_ms)
			return -1;
		udelay(RTC_POLL_US);
	}

	return 0;
}

/*
 * Sends the software reset without waiting for an acknowledge, for a part that
 * hears the bus and cannot answer. Returns the number of the attempt after
 * which the RTC answered, or 0 when it stayed silent. *rc is the result of the
 * last attempt: other than 0 the reset did not go out, and an RTC that answers
 * then was helped by the freed bus.
 */
static int rtc_blind_resets(u8 *control3, int *rc)
{
	const u8 reset = RTC_CONTROL1_SW_RESET;
	int attempt;

	for (attempt = 1 ; attempt <= RTC_BLIND_RESETS ; attempt++)
	{
		*rc = i2c_write_blind(CONFIG_SYS_RTC_BUS_NUM, CONFIG_SYS_I2C_RTC_ADDR,
				RTC_CONTROL1, 1, &reset, 1);
		mdelay(RTC_BLIND_RESET_SETTLE_MS);
		siklu_i2c0_force_idle();

		if (rtc_wait_for_answer(RTC_BLIND_RESET_ANSWER_MS, control3) == 0)
		{
			printf("RTC: stage 2 succeeded, the RTC answers after blind software reset %d, rc %d\n", attempt, *rc);
			return attempt;
		}

		printf("RTC: stage 2, blind software reset %d, rc %d, no answer\n", attempt, *rc);
	}

	return 0;
}

/*
 * Sets the switch-over with battery low detection on. Writes only a register
 * that holds something else.
 *
 * "On" is the standard mode: the part goes to the battery when VDD is below
 * both VBAT and 2.5 V. The direct switching mode (bit 5) compares VDD with VBAT
 * only, so an overcharged battery (above 3.5 V, seen in 2018) would take over
 * from a live supply, and the part does not answer on i2c while it runs from
 * the battery.
 */
static int rtc_set_switchover(int on)
{
	const u8 pm = on ? 0 : RTC_CONTROL3_NO_SWITCHOVER;
	ulong start = get_timer(0);
	u8 control3;

	for (;;)
	{
		if (rtc_read(RTC_CONTROL3, &control3) == 0 &&
			((control3 & RTC_CONTROL3_PM_MASK) == pm ||
			rtc_write(RTC_CONTROL3, (control3 & ~RTC_CONTROL3_PM_MASK) | pm) == 0))
			return 0;
		if (get_timer(start) >= RTC_ACCESS_TIMEOUT_MS)
			return -1;
		udelay(RTC_POLL_US);
	}
}

/*
 * Returns the time in ms after which the low flag showed, RTC_LOW_CLEAR when it
 * stayed clear, or RTC_LOW_UNKNOWN when a read failed. The flag stays clear for
 * any battery while detection is off, so that is unknown too.
 */
static int rtc_watch_low(ulong timeout_ms)
{
	ulong start = get_timer(0);
	u8 control3;

	for (;;)
	{
		if (rtc_wait_for_answer(RTC_ACCESS_TIMEOUT_MS, &control3) != 0)
			return RTC_LOW_UNKNOWN;
		if (control3 & RTC_CONTROL3_LOW)
			return get_timer(start);
		if (control3 & RTC_CONTROL3_NO_DETECTION)
			return RTC_LOW_UNKNOWN;
		if (get_timer(start) >= timeout_ms)
			return RTC_LOW_CLEAR;
		udelay(RTC_POLL_US);
	}
}

/*
 * Makes the RTC answer, before anything else uses i2c-0. Stage 1 frees the bus
 * and asks, stage 2 sends the software reset blind, stage 3 resets the board
 * and does not return. A part that stays silent through all of it leaves the
 * boot running.
 *
 * Then turns CLKOUT off, which nothing on the board uses and which drains the
 * battery, and starts to watch the battery. A battery that reads low here loses
 * the switch-over at once, before a board reset by the PLL recovery.
 */
void siklu_rtc_bring_up(void)
{
	const int resets = siklu_recovery_resets(&rtc_recovery);
	int blind = 0, blind_rc = 0, low_ms, switchover;
	u8 control3, clkout;

	rtc_answers = 0;
	rtc_low = 0;

	siklu_i2c0_force_idle();

	if (rtc_wait_for_answer(RTC_ANSWER_TIMEOUT_MS, &control3) != 0)
	{
		printf("RTC: no answer on 0x%02x within %d ms\n",
				CONFIG_SYS_I2C_RTC_ADDR, RTC_ANSWER_TIMEOUT_MS);

		blind = rtc_blind_resets(&control3, &blind_rc);
		if (blind == 0)
		{
			/* Resets the board when it can, so it usually does not return. */
			siklu_recovery_board_reset(&rtc_recovery);
			snprintf(rtc_boot_arg, sizeof(rtc_boot_arg), "rtc_uboot=silent,resets:%d", resets);
			return;
		}
	}

	rtc_answers = 1;
	siklu_recovery_clear(&rtc_recovery);

	if (rtc_read(RTC_CLKOUT, &clkout) != 0 ||
		(clkout != RTC_CLKOUT_OFF && rtc_write(RTC_CLKOUT, RTC_CLKOUT_OFF) != 0))
		printf("Warning: RTC: CLKOUT could not be turned off\n");

	/* The flag is valid already when detection ran on the battery. */
	switchover = !(control3 & RTC_CONTROL3_NO_SWITCHOVER);
	if (rtc_set_switchover(switchover) != 0)
		printf("Warning: RTC: battery low detection could not be turned on\n");
	low_ms = rtc_watch_low((control3 & RTC_CONTROL3_NO_DETECTION) ? RTC_LOW_WATCH_MS : 0);

	if (low_ms >= 0)
	{
		rtc_low = 1;
		if (rtc_set_switchover(0) != 0)
			printf("Warning: RTC: battery switch-over could not be turned off\n");
	}

	if (rtc_low)
		printf("RTC: Control_3 was 0x%02x, battery low (flag after %d ms)\n", control3, low_ms);
	else
		printf("RTC: Control_3 was 0x%02x, battery %s\n", control3,
				low_ms == RTC_LOW_CLEAR ? "good" : "unknown, the flag could not be read");

	snprintf(rtc_boot_arg, sizeof(rtc_boot_arg), "rtc_uboot=ctrl3:%02x,blind:%d,resets:%d,low_ms:%d",
			control3, blind, resets, low_ms);
	if (blind_rc != 0)
	{
		const int len = strlen(rtc_boot_arg);

		snprintf(rtc_boot_arg + len, sizeof(rtc_boot_arg) - len, ",blind_rc:%d", blind_rc);
	}
}

/*
 * Decides once per boot whether the RTC may switch over to the battery. Runs
 * after the PLL burn, which gives the low flag more time to show. One low
 * reading since siklu_rtc_bring_up() is enough to keep the switch-over off. A
 * battery whose flag cannot be read leaves the setting as it is.
 */
void siklu_rtc_decide_switchover(void)
{
	const int len = strlen(rtc_boot_arg);
	int low_ms = RTC_LOW_CLEAR;

	if (!rtc_answers)
		return;

	if (!rtc_low)
	{
		low_ms = rtc_watch_low(0);
		rtc_low = low_ms >= 0;
	}

	if (low_ms == RTC_LOW_UNKNOWN || rtc_set_switchover(!rtc_low) != 0)
	{
		printf("Warning: RTC: battery switch-over could not be set\n");
		snprintf(rtc_boot_arg + len, sizeof(rtc_boot_arg) - len, ",switchover:error");
		return;
	}

	printf("RTC: battery switch-over %s\n", rtc_low ? "off, the battery is low" : "on");
	snprintf(rtc_boot_arg + len, sizeof(rtc_boot_arg) - len, ",switchover:%d", !rtc_low);
}

/*
 * What this start found, for the kernel command line, which reaches the tech
 * file through kern.log. Example:
 *   rtc_uboot=ctrl3:e0,blind:0,resets:0,low_ms:160,switchover:0
 */
const char *siklu_rtc_boot_arg(void)
{
	return rtc_boot_arg;
}
