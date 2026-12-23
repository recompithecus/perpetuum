// SPDX-License-Identifier: GPL-2.0
/*
 * Unisoc UD710 ("roc1") PCIe2 host, with the power sequence of the Marlin3
 * Wi-Fi and Bluetooth chip that is soldered to it. The IPA power domain is
 * shared with USB and must already be on (dwc3-roc1.c turns it on).
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include "pcie-designware.h"

static void rail_off(void *r) { regulator_disable(r); }
static void clock_off(void *c) { clk_disable_unprepare(c); }
static void line_low(void *g) { gpiod_set_raw_value_cansleep(g, 0); }

static int rail_on(struct device *dev, struct regulator *r, int uv)
{
	int ret = regulator_set_voltage(r, uv, uv);

	if (!ret)
		ret = regulator_enable(r);
	if (!ret)
		ret = devm_add_action_or_reset(dev, rail_off, r);
	if (!ret && (regulator_is_enabled(r) != 1 || regulator_get_voltage(r) != uv))
		ret = -EIO;
	return ret;
}

static int clock_on(struct device *dev, struct clk *clk)
{
	int ret = clk_prepare_enable(clk);

	return ret ?: devm_add_action_or_reset(dev, clock_off, clk);
}

/*
 * The vendor cold start sequence of the radio (wcn_boot.c), every step read
 * back. It uses physical GPIO levels despite the active-low flags in the DT,
 * and refuses a radio that something else has already powered.
 */
static int roc1_marlin3_power_on(struct device *dev)
{
	struct regulator *xo, *pa;
	struct clk *aux, *source, *gate;
	struct gpio_desc *en, *rst;
	bool rest;
	int ret;

	xo = devm_regulator_get_optional(dev, "dcxo18");
	pa = devm_regulator_get_optional(dev, "avdd33");
	aux = devm_clk_get(dev, "clk_32k");
	source = devm_clk_get(dev, "source");
	gate = devm_clk_get(dev, "enable");
	en = devm_gpiod_get(dev, "enable", GPIOD_ASIS);
	rst = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(xo))
		return dev_err_probe(dev, PTR_ERR(xo), "xo unavailable\n");
	if (IS_ERR(pa))
		return dev_err_probe(dev, PTR_ERR(pa), "pa unavailable\n");
	if (IS_ERR(aux))
		return dev_err_probe(dev, PTR_ERR(aux), "aux unavailable\n");
	if (IS_ERR(source))
		return dev_err_probe(dev, PTR_ERR(source), "source unavailable\n");
	if (IS_ERR(gate))
		return dev_err_probe(dev, PTR_ERR(gate), "gate unavailable\n");
	if (IS_ERR(en))
		return dev_err_probe(dev, PTR_ERR(en), "en unavailable\n");
	if (IS_ERR(rst))
		return dev_err_probe(dev, PTR_ERR(rst), "rst unavailable\n");
	dev_info(dev, "entry xo=%d pa=%d aux=%lu gate=%d en=%d rst=%d\n",
		 regulator_is_enabled(xo), regulator_is_enabled(pa), clk_get_rate(aux),
		 __clk_is_enabled(gate), gpiod_get_raw_value_cansleep(en),
		 gpiod_get_raw_value_cansleep(rst));
	if (regulator_is_enabled(xo) != 0 || regulator_is_enabled(pa) != 0 ||
	    __clk_is_enabled(gate) || clk_get_rate(source) != 32768 ||
	    gpiod_get_raw_value_cansleep(en) != 0)
		return -EINVAL;
	/*
	 * The chip off, before any supply, as the vendor's driver holds it from its
	 * probe on. The bootloader leaves both lines as inputs, and reset reads high.
	 * Then 100 ms, the vendor's only explicit time with the enable low.
	 */
	rest = gpiod_get_raw_value_cansleep(rst) || gpiod_get_direction(en) || gpiod_get_direction(rst);
	ret = gpiod_direction_output_raw(en, 0);
	if (!ret)
		ret = gpiod_direction_output_raw(rst, 0);
	if (ret || gpiod_get_raw_value_cansleep(rst) != 0 || gpiod_get_raw_value_cansleep(en) != 0)
		return ret ?: -EIO;
	ret = devm_add_action_or_reset(dev, line_low, rst);
	if (!ret)
		ret = devm_add_action_or_reset(dev, line_low, en);
	if (ret)
		return ret;
	if (rest) {
		dev_info(dev, "chip enable and reset driven low\n");
		msleep(100);
	}
	ret = rail_on(dev, xo, 1800000);
	if (!ret)
		ret = clk_set_parent(aux, source);
	if (!ret)
		ret = clk_set_rate(aux, 32768);
	if (!ret)
		ret = clock_on(dev, aux);
	if (!ret)
		ret = clock_on(dev, gate);
	if (ret || !__clk_is_enabled(gate) || clk_get_rate(aux) != 32768)
		return dev_err_probe(dev, ret ?: -EIO, "rail/aux setup\n");
	dev_info(dev, "pre-pulse xo=%d aux=%lu gate=1\n", regulator_get_voltage(xo), clk_get_rate(aux));
	mdelay(1);
	gpiod_set_raw_value_cansleep(en, 1);
	mdelay(1);
	usleep_range(4000, 5000);
	if (gpiod_get_raw_value_cansleep(en) != 1 || gpiod_get_raw_value_cansleep(rst) != 0)
		return -EIO;
	gpiod_set_raw_value_cansleep(rst, 1);
	usleep_range(4000, 5000);
	if (gpiod_get_raw_value_cansleep(rst) != 1)
		return -EIO;
	/* Shared GEN1 already at 1.35 V (checked by init); never cycle it. */
	usleep_range(50, 60);
	usleep_range(4000, 5000);
	ret = rail_on(dev, pa, 3300000);
	if (!ret)
		dev_info(dev, "en=1 rst=1 pa=%d\n", regulator_get_voltage(pa));
	return ret;
}

struct roc1 {
	struct dw_pcie pci;
	struct regmap *pmu, *phy, *ipa, *pcie_phy;
	struct clk *core;
};

/*
 * What the vendor's PCIe driver leaves after its own probe: the tables startup,
 * aspml1p2 and shutdown of its device tree for this board, in their order, without
 * the steps that start the PLL and the link. roc1_init() is the vendor's resume
 * table, which relies on them. After a kexec from that kernel they are all set.
 * The bootloader leaves pmu 800=ffff0000 3d8=001a041a 068=00000808 35c=00000018
 * 0b8=00002000 and phy 000=083dde03 (read on the tablet), and with these values
 * set the link came up.
 */
static const struct { bool phy; u32 reg, mask, value; } roc1_vendor_state[] = {
	{ false, 0x800, BIT(16), 0 },
	{ true,  0x000, BIT(0), 0 },
	{ true,  0x000, 0x3e00, 0x3e00 },
	{ false, 0x3d8, 0xff0000, 0x4e0000 },	/* PCIEPLL_H_RST_CTRL_CFG */
	{ false, 0x3d8, 0xff, 0x4e },
	{ false, 0x068, 0xff, 0x05 },		/* PLL_WAIT_CNT3 */
	{ false, 0x800, BIT(0), BIT(0) },
	{ false, 0x4bc, BIT(2), 0 },		/* ANALOG_PHY_PWRON_CFG */
	{ false, 0x35c, BIT(2), BIT(2) },	/* ANALOG_PHY_PD_CFG */
	{ false, 0x0b8, BIT(13), 0 },		/* PCIEPLL_H_REL_CFG */
	{ false, 0x0b8, BIT(8), 0 },
};

static int roc1_set_vendor_state(struct device *dev, struct roc1 *r)
{
	u32 before, after;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(roc1_vendor_state); i++) {
		struct regmap *map = roc1_vendor_state[i].phy ? r->phy : r->pmu;
		u32 reg = roc1_vendor_state[i].reg, mask = roc1_vendor_state[i].mask;

		ret = regmap_read(map, reg, &before);
		if (ret)
			return ret;
		if ((before & mask) == roc1_vendor_state[i].value)
			continue;
		ret = regmap_update_bits(map, reg, mask, roc1_vendor_state[i].value);
		if (!ret)
			ret = regmap_read(map, reg, &after);
		if (ret)
			return ret;
		dev_info(dev, "bootloader's %s %03x: %08x -> %08x\n",
			 roc1_vendor_state[i].phy ? "phy" : "pmu", reg, before, after);
		if ((after & mask) != roc1_vendor_state[i].value)
			return -EIO;
	}
	return 0;
}

static void roc1_power_down(void *data)
{
	struct roc1 *r = data;

	regmap_set_bits(r->pmu, 0x3cc, BIT(1)); /* PERST */
	regmap_clear_bits(r->phy, 0, BIT(0));
	clk_disable_unprepare(r->core);
	regmap_clear_bits(r->pmu, 0x4bc, BIT(2));
	regmap_clear_bits(r->pmu, 0xb8, BIT(8));
}

static int roc1_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct device *dev = pci->dev;
	struct roc1 *r = dev_get_drvdata(dev);
	struct regulator *analog;
	u32 v;
	int ret;

	/*
	 * Read only the always-on PMU until the shared domain is powered. The
	 * vendor kernel leaves it on for a kexec. After a cold start the USB
	 * glue turns it on, possibly later than this.
	 */
	if (regmap_read(r->pmu, 0x580, &v))
		return -EIO;
	if (v >> 24)
		return -EPROBE_DEFER;
	if (regmap_read(r->pmu, 0x3cc, &v) || !(v & BIT(1)) ||
	    regmap_read(r->ipa, 4, &v) || (v & BIT(8)))
		return -EBUSY;
	analog = devm_regulator_get_optional(dev, "analog");
	if (IS_ERR(analog))
		return PTR_ERR(analog);
	if (regulator_is_enabled(analog) != 1 || regulator_get_voltage(analog) != 1350000)
		return -EINVAL;
	ret = roc1_set_vendor_state(dev, r);
	if (ret)
		return ret;
	ret = roc1_marlin3_power_on(dev);
	if (ret)
		return ret;
	ret = regmap_set_bits(r->pmu, 0xb8, BIT(8));
	if (ret)
		return ret;
	usleep_range(200, 210);
	ret = regmap_set_bits(r->pmu, 0x4bc, BIT(2));
	if (!ret)
		ret = regmap_read_poll_timeout(r->pmu, 0xd4, v, (v & 0xf000000) == 0x6000000, 10, 10000);
	if (!ret)
		ret = clk_prepare_enable(r->core);
	if (ret) {
		regmap_clear_bits(r->pmu, 0x4bc, BIT(2));
		regmap_clear_bits(r->pmu, 0xb8, BIT(8));
		return ret;
	}
	ret = devm_add_action_or_reset(dev, roc1_power_down, r);
	if (ret)
		return ret;
	usleep_range(200, 210);
	if (regmap_read(r->ipa, 4, &v) || !(v & BIT(8)))
		return -EIO;
	ret = regmap_write_bits(r->phy, 0, 0x3e00, 0x3e00);
	if (!ret)
		ret = regmap_set_bits(r->phy, 0, BIT(0));
	if (ret)
		return ret;
	usleep_range(150, 160);
	ret = regmap_clear_bits(r->pmu, 0x3cc, BIT(1));
	if (ret)
		return ret;
	usleep_range(2000, 2100);
	v = dw_pcie_readl_dbi(pci, 0xe04);
	dw_pcie_writel_dbi(pci, 0xe04, v | 0x119a);
	return dw_pcie_readl_dbi(pci, 0) == 0xabcd16c3 ? 0 : -EIO;
}

/*
 * Two bits that the vendor sets with every link, for its sleep. Not earlier: the
 * vendor never touches this block without the clock of the controller.
 */
static void roc1_post_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct roc1 *r = dev_get_drvdata(pci->dev);

	if (r->pcie_phy && dw_pcie_link_up(pci)) {
		regmap_set_bits(r->pcie_phy, 0xb4, BIT(23));
		regmap_set_bits(r->pcie_phy, 0xb4, BIT(28));
	}
}

static int roc1_start(struct dw_pcie *pci)
{
	dw_pcie_writel_dbi(pci, 0xe58, dw_pcie_readl_dbi(pci, 0xe58) | BIT(0));
	return 0;
}

static void roc1_stop(struct dw_pcie *pci)
{
	dw_pcie_writel_dbi(pci, 0xe58, dw_pcie_readl_dbi(pci, 0xe58) & ~BIT(0));
}

static const struct dw_pcie_ops ops = { .start_link = roc1_start, .stop_link = roc1_stop };
static const struct dw_pcie_host_ops host_ops = { .init = roc1_init, .post_init = roc1_post_init };

static int roc1_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct roc1 *r = devm_kzalloc(dev, sizeof(*r), GFP_KERNEL);
	int ret;

	if (!r)
		return -ENOMEM;
	r->pmu = syscon_regmap_lookup_by_phandle(dev->of_node, "sprd,pmu");
	r->phy = syscon_regmap_lookup_by_phandle(dev->of_node, "sprd,phy");
	r->ipa = syscon_regmap_lookup_by_phandle(dev->of_node, "sprd,ipa");
	if (IS_ERR(r->pmu) || IS_ERR(r->phy) || IS_ERR(r->ipa))
		return -ENODEV;
	/* Not in every device tree. Without it only those two bits stay as they are. */
	r->pcie_phy = syscon_regmap_lookup_by_phandle(dev->of_node, "sprd,pcie-phy");
	if (IS_ERR(r->pcie_phy))
		r->pcie_phy = NULL;
	r->core = devm_clk_get(dev, "core");
	if (IS_ERR(r->core))
		return dev_err_probe(dev, PTR_ERR(r->core), "core clock\n");
	r->pci.dev = dev;
	r->pci.ops = &ops;
	r->pci.pp.ops = &host_ops;
	platform_set_drvdata(pdev, r);
	ret = dw_pcie_host_init(&r->pci.pp);
	return ret ? dev_err_probe(dev, ret, "host init\n") : 0;
}

static void roc1_remove(struct platform_device *pdev)
{
	struct roc1 *r = platform_get_drvdata(pdev);

	dw_pcie_host_deinit(&r->pci.pp);
}

static const struct of_device_id roc1_match[] = { { .compatible = "sprd,roc1-pcie2" }, {} };
static struct platform_driver roc1_driver = {
	.probe = roc1_probe,
	.remove = roc1_remove,
	.driver = { .name = "roc1-pcie2", .of_match_table = roc1_match },
};
builtin_platform_driver(roc1_driver);
