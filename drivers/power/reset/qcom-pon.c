// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2017-18 Linaro Limited

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/reboot-mode.h>
#include <linux/regmap.h>
#include <linux/spmi.h>

#define PON_SOFT_RB_SPARE		0x8f

/*
 * PS_HOLD reset control: what the PMIC does when PS_HOLD is released.
 * Releasing PS_HOLD is what actually cuts power, but the PMIC decides what that
 * MEANS from these registers, and the bootloader leaves the type set to warm
 * reset - so asking for a power off rebooted the device instead.
 */
#define PON_PS_HOLD_RST_CTL		0x5a
#define PON_PS_HOLD_RST_CTL2		0x5b
#define PON_PS_HOLD_ENABLE		BIT(7)
#define PON_PS_HOLD_TYPE_MASK		GENMASK(3, 0)
#define PON_PS_HOLD_TYPE_WARM_RESET	0x01
#define PON_PS_HOLD_TYPE_SHUTDOWN	0x04

/*
 * SMPL - Sudden Momentary Power Loss - makes the PMIC power the machine back up
 * by itself after a brief loss of supply. The bootloader leaves it armed, and
 * releasing PS_HOLD looks exactly like the event it is watching for, so the
 * tablet powered off and then immediately came back.
 *
 * Offsets confirmed against the live PMIC rather than assumed: 0x70 reads back
 * as pull-up control and 0x71 as debounce, matching the Qualcomm PON layout,
 * and 0x7f reads 0x80 - SMPL_EN set.
 */
#define PON_SMPL_CTL			0x7f
#define PON_SMPL_EN			BIT(7)

#define GEN1_REASON_SHIFT		2
#define GEN2_REASON_SHIFT		1

#define NO_REASON_SHIFT			0

struct qcom_pon {
	struct device *dev;
	struct regmap *regmap;
	struct reboot_mode_driver reboot_mode;
	struct notifier_block reboot_nb;
	long reason_shift;
};

static int qcom_pon_reboot_mode_write(struct reboot_mode_driver *reboot,
				    unsigned int magic)
{
	struct qcom_pon *pon = container_of
			(reboot, struct qcom_pon, reboot_mode);
	int ret;

	ret = regmap_update_bits(pon->regmap,
				 PON_SOFT_RB_SPARE,
				 GENMASK(7, pon->reason_shift),
				 magic << pon->reason_shift);
	if (ret < 0)
		dev_err(pon->dev, "update reboot mode bits failed\n");

	return ret;
}

/*
 * Tell the PMIC that the next PS_HOLD release means "shut down", not "reset".
 *
 * The bootloader on this board leaves PS_HOLD_RST_CTL set to warm reset (0x01),
 * and nothing in mainline ever changes it - qcom-pon only writes the reboot
 * REASON, never the reset TYPE. So a power-off request reached
 * drivers/power/reset/msm-poweroff.c, PS_HOLD was released as intended, and the
 * PMIC dutifully warm-reset the machine. From userspace that looked like a
 * shutdown that rebooted instead of powering off.
 *
 * Run as a POWER_OFF_PREPARE handler so it happens before whichever handler
 * actually drops PS_HOLD, and only on power off - reboot is left alone, since
 * it already works through PSCI and should keep the reset type it has.
 *
 * The enable bit is cleared around the change, as the vendor driver does, so
 * the PMIC never latches a half-written type.
 */
static int qcom_pon_set_ps_hold_type(struct qcom_pon *pon, unsigned int type)
{
	unsigned int val = 0;
	int ret;

	ret = regmap_update_bits(pon->regmap,
				 PON_PS_HOLD_RST_CTL2,
				 PON_PS_HOLD_ENABLE, 0);
	if (ret)
		goto err;

	/* The PMIC needs a moment before it will accept the new type. */
	udelay(100);

	ret = regmap_update_bits(pon->regmap,
				 PON_PS_HOLD_RST_CTL,
				 PON_PS_HOLD_TYPE_MASK, type);
	if (ret)
		goto err;

	ret = regmap_update_bits(pon->regmap,
				 PON_PS_HOLD_RST_CTL2,
				 PON_PS_HOLD_ENABLE, PON_PS_HOLD_ENABLE);
	if (ret)
		goto err;

	/*
	 * Read back and shout about it on the console. By the time a sys-off
	 * handler runs the journal is already gone, so this line on screen is
	 * the only evidence of whether the PMIC actually took the setting.
	 */
	regmap_read(pon->regmap, PON_PS_HOLD_RST_CTL, &val);
	pr_emerg("qcom-pon: PS_HOLD type wanted 0x%02x, reads back 0x%02x\n",
		 type, (unsigned int)(val & PON_PS_HOLD_TYPE_MASK));

	return 0;

err:
	/*
	 * Not fatal: report it and let the shutdown continue, which leaves the
	 * behaviour exactly as it was before this handler existed.
	 */
	pr_emerg("qcom-pon: failed to set PS_HOLD type 0x%02x: %d\n", type, ret);
	return ret;
}

/*
 * Done from a reboot notifier rather than a sys-off handler, deliberately.
 *
 * Reboot notifiers run at the very top of kernel_shutdown_prepare(), BEFORE
 * device_shutdown(). sys-off handlers run after it. That matters twice over on
 * this device: device_shutdown() tears down simpledrm, so the console freezes
 * on its last frame and nothing printed afterwards is ever visible - which is
 * why "Powering off." is the last line on screen and even the kernel's own
 * "reboot: Power down" never appears - and it also shuts down the SPMI
 * controller this write has to go through.
 *
 * Running here means the PMIC is definitely still reachable and the readback
 * below is actually readable on screen.
 *
 * Restart re-asserts warm reset on purpose: the type is a sticky PMIC setting,
 * so once a power-off has selected shutdown it stays selected, and a later
 * reboot that released PS_HOLD would silently power the machine off instead of
 * restarting it. Setting it explicitly on each path makes the outcome depend on
 * what was asked for, not on what happened last time.
 */
static int qcom_pon_reboot_notify(struct notifier_block *nb,
				    unsigned long action, void *data)
{
	struct qcom_pon *pon = container_of(nb, struct qcom_pon, reboot_nb);

	switch (action) {
	case SYS_POWER_OFF: {
		unsigned int smpl = 0;
		int ret;

		qcom_pon_set_ps_hold_type(pon, PON_PS_HOLD_TYPE_SHUTDOWN);

		/*
		 * Disarm SMPL, or the PMIC treats the PS_HOLD release as a
		 * momentary supply glitch and powers the machine straight back
		 * up. Only done for power off - a restart WANTS to come back.
		 */
		ret = regmap_update_bits(pon->regmap,
					 PON_SMPL_CTL,
					 PON_SMPL_EN, 0);
		regmap_read(pon->regmap, PON_SMPL_CTL, &smpl);
		pr_emerg("qcom-pon: SMPL disable ret %d, SMPL_CTL now 0x%02x (want bit7 clear)\n",
			 ret, smpl);
		break;
	}
	case SYS_RESTART:
	case SYS_HALT:
	default:
		qcom_pon_set_ps_hold_type(pon, PON_PS_HOLD_TYPE_WARM_RESET);
		break;
	}

	return NOTIFY_DONE;
}

static int qcom_pon_probe(struct platform_device *pdev)
{
	struct regmap_config qcom_pon_regmap_config = {
		.reg_bits = 16,
		.val_bits = 8,
		.max_register = 0xff,
		.fast_io = true,
	};
	struct device *dev = &pdev->dev;
	struct spmi_subdevice *sub_sdev;
	struct spmi_device *sparent;
	struct qcom_pon *pon;
	long reason_shift;
	int error;

	pon = devm_kzalloc_obj(&pdev->dev, *pon);
	if (!pon)
		return -ENOMEM;

	pon->dev = &pdev->dev;

	sparent = spmi_get_parent_spmi_device(dev);
	if (!sparent)
		return -ENODEV;

	sub_sdev = devm_spmi_subdevice_alloc_and_add(dev, sparent);
	if (IS_ERR(sub_sdev))
		return PTR_ERR(sub_sdev);

	error = device_property_read_u32(dev, "reg", &qcom_pon_regmap_config.reg_base);
	if (error)
		return error;

	pon->regmap = devm_regmap_init_spmi_ext(&sub_sdev->sdev, &qcom_pon_regmap_config);
	if (IS_ERR(pon->regmap))
		return PTR_ERR(pon->regmap);

	reason_shift = (long)of_device_get_match_data(&pdev->dev);

	if (reason_shift != NO_REASON_SHIFT) {
		pon->reboot_mode.dev = &pdev->dev;
		pon->reason_shift = reason_shift;
		pon->reboot_mode.write = qcom_pon_reboot_mode_write;
		error = devm_reboot_mode_register(&pdev->dev, &pon->reboot_mode);
		if (error) {
			dev_err(&pdev->dev, "can't register reboot mode\n");
			return error;
		}
	}

	if (IS_ENABLED(CONFIG_GTS6LWIFI)) {
		/* Priority 1 so this runs before msm-poweroff's notifier, which may be
		 * asked to release PS_HOLD and needs the type already selected. */
		pon->reboot_nb.notifier_call = qcom_pon_reboot_notify;
		pon->reboot_nb.priority = 1;
		error = devm_register_reboot_notifier(&pdev->dev, &pon->reboot_nb);
		if (error)
			return dev_err_probe(&pdev->dev, error,
					     "can't register reboot notifier\n");
	}

	platform_set_drvdata(pdev, pon);

	return devm_of_platform_populate(&pdev->dev);
}

static const struct of_device_id qcom_pon_id_table[] = {
	{ .compatible = "qcom,pm8916-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8941-pon", .data = (void *)NO_REASON_SHIFT },
	{ .compatible = "qcom,pms405-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8998-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ .compatible = "qcom,pmk8350-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_pon_id_table);

static struct platform_driver qcom_pon_driver = {
	.probe = qcom_pon_probe,
	.driver = {
		.name = "qcom-pon",
		.of_match_table = qcom_pon_id_table,
	},
};
module_platform_driver(qcom_pon_driver);

MODULE_DESCRIPTION("Qualcomm Power On driver");
MODULE_LICENSE("GPL v2");
MODULE_IMPORT_NS("SPMI");
