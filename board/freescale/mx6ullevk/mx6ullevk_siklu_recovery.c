/*
 * mx6ullevk_siklu_recovery.c
 *
 * Board reset as the last step of a device recovery, with a limit that holds
 * across boots. The RTC and the PLL each bring their own counter.
 *
 * SPDX-License-Identifier:	GPL-2.0+
 */

#include <common.h>
#include <environment.h>

#include "siklu_def.h"
#include "siklu_api.h"

/*
 * Board resets attempted for one fault, counted across boots in the
 * environment: 1 to RECOVERY_MAX_ATTEMPTS while stage 3 is trying, and
 * RECOVERY_SPENT once the last of those resets did not help and the boot went
 * on with the fault. The counter is cleared when the device works again, so a
 * unit that heals never carries its history forward, and the ladder stops
 * rather than looping when the resets do not help.
 */
#define RECOVERY_MAX_ATTEMPTS  3
#define RECOVERY_SPENT         (RECOVERY_MAX_ATTEMPTS + 1)

/* What last_env gets when stage 3 had given up before the device worked again. */
#define RECOVERY_LAST_SPENT    "spent"

int siklu_recovery_attempts(const struct siklu_recovery *r)
{
	const char *stored = env_get(r->attempts_env);

	return stored ? simple_strtoul(stored, NULL, 10) : 0;
}

/* Board resets made for the fault so far. RECOVERY_SPENT marks the end, it is no reset. */
int siklu_recovery_resets(const struct siklu_recovery *r)
{
	return min(siklu_recovery_attempts(r), RECOVERY_MAX_ATTEMPTS);
}

/*
 * Records and clears the board-reset counter of a device that works. Returns
 * at once when no counter is stored. Otherwise sets last_env to "spent" when
 * the counter holds RECOVERY_SPENT or more and to the counter as it reads
 * otherwise, deletes the counter and saves the environment. The counter is
 * deleted even when the record cannot be set, so a lost record never costs the
 * next fault a reset.
 *
 * Example, on the boot after the second reset healed the PLL:
 *   PLL: healed after 2 board resets, kept as pll_recovery_last=2; cleared the recovery attempt counter
 */
void siklu_recovery_clear(const struct siklu_recovery *r)
{
	const char *stored = env_get(r->attempts_env);
	char last[16];
	char kept[64] = "";
	int spent;

	if (stored == NULL)
		return;

	spent = siklu_recovery_attempts(r) >= RECOVERY_SPENT;
	strlcpy(last, spent ? RECOVERY_LAST_SPENT : stored, sizeof(last));

	if (env_set(r->last_env, last) == 0)
		snprintf(kept, sizeof(kept), ", kept as %s=%s", r->last_env, last);
	else
		printf("Warning: %s: %s=%s could not be set\n", r->name, r->last_env, last);

	if (env_set(r->attempts_env, NULL) != 0)
	{
		printf("Warning: %s: %s could not be deleted, the next fault gets fewer board resets\n",
				r->name, r->attempts_env);
		return;
	}

	if (env_save() != 0)
	{
		printf("Warning: %s: the environment could not be saved; %s stays on flash until the next save\n",
				r->name, r->attempts_env);
		return;
	}

	if (spent)
		printf("%s: %s again after stage 3 was spent%s; cleared the recovery attempt counter\n",
				r->name, r->works, kept);
	else
		printf("%s: healed after %s board resets%s; cleared the recovery attempt counter\n",
				r->name, last, kept);
}

/*
 * Stage 3: reset the whole board through the CPLD, which drops cfg_pll_rst_n
 * along with the rest of register 0x02 and gives the PLL a genuine power-on.
 * This is what S99reboot does in Linux, and both a PLL and an RTC observably
 * come back from it; the PLL driver's own cpld_unconditional_reset_board()
 * clears cfg_sw_rst only and leaves the PLL running, which is why the whole
 * register goes to zero here.
 *
 * Every path that cannot count the attempt returns instead of resetting. A unit
 * that cannot record how many times it has tried would reset for ever, and an
 * endless reboot is worse than a board running with the fault.
 */
void siklu_recovery_board_reset(const struct siklu_recovery *r)
{
	int attempts = siklu_recovery_attempts(r);

	if (attempts >= RECOVERY_MAX_ATTEMPTS)
	{
		printf("%s: stage 3 spent, %d board resets in a row left %s; continuing the boot\n",
				r->name, RECOVERY_MAX_ATTEMPTS, r->fault);
		printf("%s: clear %s in the environment to let the ladder try again\n",
				r->name, r->attempts_env);

		/*
		 * Marks the counter once, so that the start which later finds the
		 * device working records "spent" rather than the number of the last
		 * reset.
		 */
		if (attempts == RECOVERY_MAX_ATTEMPTS &&
			(env_set_ulong(r->attempts_env, RECOVERY_SPENT) != 0 || env_save() != 0))
			printf("Warning: %s: %s could not be marked spent\n", r->name, r->attempts_env);
		return;
	}

	if (env_set_ulong(r->attempts_env, attempts + 1) != 0)
	{
		printf("%s: stage 3 skipped, the attempt counter could not be set; continuing the boot\n",
				r->name);
		return;
	}

	if (env_save() != 0)
	{
		printf("%s: stage 3 skipped, the attempt counter could not be stored; continuing the boot\n",
				r->name);
		return;
	}

	printf("%s: stage 3, rebooting the board through the CPLD, attempt %d of %d\n",
			r->name, attempts + 1, RECOVERY_MAX_ATTEMPTS);

	/*
	 * siklu_board_hw_reboot() is this tree's production reboot, the one the
	 * reboot command uses and the one S99reboot mirrors in Linux: it writes the
	 * LED register and then the reset control register, and keeps writing the
	 * pair until the board goes down. It does not return.
	 *
	 * Writing the reset register once and then carrying on would be worse than
	 * staying in that loop. Zero in R_CPLD_LOGIC_RESET_CONTROL holds
	 * cfg_ten_g_rst_n and cfg_mdm_rst_n low along with cfg_pll_rst_n, so a boot
	 * that continued past the write would reach Linux with the 10G PHY and the
	 * modem held in reset - a worse unit than the fault this ladder exists to
	 * repair.
	 *
	 * The attempt counter is already stored at this point, so even a board
	 * whose CPLD never carries the reset out advances its count on every power
	 * cycle and boots normally once the three attempts are spent.
	 */
	siklu_board_hw_reboot();
}
