// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2013, The Linux Foundation. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kexec.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/module.h>
#include <linux/reboot.h>
#include <linux/pm.h>
#include <linux/slab.h>
#include <linux/syscore_ops.h>

static void __iomem *msm_ps_hold;

/*
 * The S6 PMIC selects shutdown or warm reset in the reboot notifier,
 * while SPMI is available. Wait for USB boost and storage shutdown before
 * releasing PS_HOLD. ARM64 halt has no sys-off chain, and EFI may precede
 * restart handlers, so use the common point before machine_*().
 */
static void msm_ps_hold_shutdown(void *data)
{
	if (kexec_is_in_progress())
		return;

	switch (system_state) {
	case SYSTEM_POWER_OFF:
	case SYSTEM_RESTART:
	case SYSTEM_HALT:
		writel(0, msm_ps_hold);
		mdelay(5000);
		pr_emerg("msm-poweroff: PS_HOLD did not cut power; falling back\n");
		break;
	default:
		break;
	}
}

static const struct syscore_ops msm_ps_hold_ops = {
	.shutdown = msm_ps_hold_shutdown,
};

static void msm_ps_hold_unregister(void *data)
{
	unregister_syscore(data);
}

static int do_msm_poweroff(struct sys_off_data *data)
{
	/*
	 * pr_emerg because by this point the journal is gone and the console is
	 * the only place left to report anything. These two lines are how we
	 * tell, from a photograph of the screen, whether PS_HOLD was reached at
	 * all and whether releasing it did anything.
	 */
	pr_emerg("msm-poweroff: releasing PS_HOLD (sys-off mode %d)\n",
		 data ? data->mode : -1);

	writel(0, msm_ps_hold);
	mdelay(10000);

	pr_emerg("msm-poweroff: PS_HOLD released but power was not cut\n");

	return NOTIFY_DONE;
}

static int msm_restart_probe(struct platform_device *pdev)
{
	int ret;

	msm_ps_hold = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(msm_ps_hold))
		return PTR_ERR(msm_ps_hold);

	if (IS_ENABLED(CONFIG_GTS6LWIFI)) {
		struct syscore *sc;

		sc = devm_kzalloc(&pdev->dev, sizeof(*sc), GFP_KERNEL);
		if (!sc)
			return -ENOMEM;
		sc->ops = &msm_ps_hold_ops;
		register_syscore(sc);
		ret = devm_add_action_or_reset(&pdev->dev, msm_ps_hold_unregister, sc);
		if (ret)
			return ret;
	}

	devm_register_sys_off_handler(&pdev->dev, SYS_OFF_MODE_RESTART,
				      128, do_msm_poweroff, NULL);

	/*
	 * Registered at HIGH rather than DEFAULT so that releasing PS_HOLD runs
	 * BEFORE PSCI gets a chance.
	 *
	 * PSCI installs its power-off through the legacy pm_power_off pointer,
	 * which kernel/reboot.c wraps in a handler at SYS_OFF_PRIO_DEFAULT - the
	 * same priority this used to use. On this board PSCI SYSTEM_OFF goes
	 * into Samsung secure firmware and never returns, so whenever it won the
	 * tie the machine printed "Powering off." and then hung with the console
	 * frozen, and PS_HOLD was never released at all.
	 *
	 * Dropping PS_HOLD is the mechanism that actually cuts power on this
	 * SoC, so it should be tried first and the firmware call left as the
	 * fallback it deserves to be.
	 */
	devm_register_sys_off_handler(&pdev->dev, SYS_OFF_MODE_POWER_OFF,
				      IS_ENABLED(CONFIG_GTS6LWIFI) ?
				      SYS_OFF_PRIO_HIGH : SYS_OFF_PRIO_DEFAULT,
				      do_msm_poweroff,
				      NULL);

	return 0;
}

static const struct of_device_id of_msm_restart_match[] = {
	{ .compatible = "qcom,pshold", },
	{},
};
MODULE_DEVICE_TABLE(of, of_msm_restart_match);

static struct platform_driver msm_restart_driver = {
	.probe = msm_restart_probe,
	.driver = {
		.name = "msm-restart",
		.of_match_table = of_match_ptr(of_msm_restart_match),
	},
};
builtin_platform_driver(msm_restart_driver);
