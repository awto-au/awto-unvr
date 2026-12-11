// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright (C) 2026 Awto / Daniel Tyrrell */
/*
 * Alpine SerDes as a generic PHY provider (#409).
 *
 * - One platform device (annapurna-labs,al-serdes), 4 groups x 4 lanes = 16 PHYs.
 * - #phy-cells = <2>: group (0..3), lane (0..3).
 * - phy_set_mode_ext(PHY_MODE_ETHERNET, SGMII|10GBASER|25GBASER) switches the
 *   whole group (HAL mode_set_sgmii / mode_set_kr), once per distinct mode.
 * - Lane tuning and eq metrics stay on the HAL vtable: the generic PHY API has
 *   no verb for them (see al_serdes_phy.h).
 * Docs: docs/dt-serdes-phy.md.
 */
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>

#include "al_serdes_phy.h"
#include "alpine_serdes.h"

struct al_serdes_phy_lane {
	struct phy		*phy;
	unsigned int		group;
	unsigned int		lane;
};

struct al_serdes_prov {
	struct al_serdes_phy_lane	lanes[AL_SERDES_PHY_GROUPS][AL_SERDES_PHY_LANES];
};

static struct al_serdes_phy_lane *lane_of(struct phy *phy)
{
	return phy_get_drvdata(phy);
}

struct al_serdes_grp_obj *al_serdes_phy_obj(struct phy *phy)
{
	return alpine_serdes_grp_obj_get(lane_of(phy)->group);
}
EXPORT_SYMBOL_GPL(al_serdes_phy_obj);

unsigned int al_serdes_phy_group(struct phy *phy)
{
	return lane_of(phy)->group;
}
EXPORT_SYMBOL_GPL(al_serdes_phy_group);

unsigned int al_serdes_phy_lane(struct phy *phy)
{
	return lane_of(phy)->lane;
}
EXPORT_SYMBOL_GPL(al_serdes_phy_lane);

void al_serdes_phy_group_lock(struct phy *phy)
{
	alpine_serdes_eth_group_lock(lane_of(phy)->group);
}
EXPORT_SYMBOL_GPL(al_serdes_phy_group_lock);

void al_serdes_phy_group_unlock(struct phy *phy)
{
	alpine_serdes_eth_group_unlock(lane_of(phy)->group);
}
EXPORT_SYMBOL_GPL(al_serdes_phy_group_unlock);

static int al_serdes_phy_init(struct phy *phy)
{
	return alpine_serdes_grp_obj_get(lane_of(phy)->group) ? 0 : -ENODEV;
}

static int al_serdes_phy_set_mode(struct phy *phy, enum phy_mode mode,
				  int submode)
{
	enum alpine_serdes_eth_mode m;

	if (mode != PHY_MODE_ETHERNET)
		return -EINVAL;

	switch (submode) {
	case PHY_INTERFACE_MODE_SGMII:
	case PHY_INTERFACE_MODE_1000BASEX:
		m = ALPINE_SERDES_ETH_MODE_SGMII;
		break;
	case PHY_INTERFACE_MODE_10GBASER:
	case PHY_INTERFACE_MODE_25GBASER:
		m = ALPINE_SERDES_ETH_MODE_KR;
		break;
	default:
		return -EINVAL;
	}

	return alpine_serdes_eth_mode_set(lane_of(phy)->group, m);
}

static int al_serdes_phy_validate(struct phy *phy, enum phy_mode mode,
				  int submode, union phy_configure_opts *opts)
{
	if (mode != PHY_MODE_ETHERNET)
		return -EINVAL;

	switch (submode) {
	case PHY_INTERFACE_MODE_SGMII:
	case PHY_INTERFACE_MODE_1000BASEX:
	case PHY_INTERFACE_MODE_10GBASER:
	case PHY_INTERFACE_MODE_25GBASER:
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct phy_ops al_serdes_phy_ops = {
	.init		= al_serdes_phy_init,
	.set_mode	= al_serdes_phy_set_mode,
	.validate	= al_serdes_phy_validate,
	.owner		= THIS_MODULE,
};

static struct phy *al_serdes_phy_xlate(struct device *dev,
				       const struct of_phandle_args *args)
{
	struct al_serdes_prov *prov = dev_get_drvdata(dev);

	if (args->args_count != 2 || args->args[0] >= AL_SERDES_PHY_GROUPS ||
	    args->args[1] >= AL_SERDES_PHY_LANES)
		return ERR_PTR(-EINVAL);

	return prov->lanes[args->args[0]][args->args[1]].phy;
}

static void al_serdes_phy_teardown(void *unused)
{
	alpine_serdes_grp_objs_exit();
}

static int al_serdes_phy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct al_serdes_prov *prov;
	struct phy_provider *pp;
	unsigned int g, l;
	int rc;

	prov = devm_kzalloc(dev, sizeof(*prov), GFP_KERNEL);
	if (!prov)
		return -ENOMEM;
	platform_set_drvdata(pdev, prov);

	rc = alpine_serdes_grp_objs_init();
	if (rc)
		return dev_err_probe(dev, rc, "group objects\n");
	rc = devm_add_action_or_reset(dev, al_serdes_phy_teardown, NULL);
	if (rc)
		return rc;
	if (!alpine_serdes_grp_obj_get(0))
		return dev_err_probe(dev, -ENODEV, "no register base\n");

	for (g = 0; g < AL_SERDES_PHY_GROUPS; g++) {
		for (l = 0; l < AL_SERDES_PHY_LANES; l++) {
			struct al_serdes_phy_lane *ln = &prov->lanes[g][l];

			ln->group = g;
			ln->lane = l;
			ln->phy = devm_phy_create(dev, NULL, &al_serdes_phy_ops);
			if (IS_ERR(ln->phy))
				return PTR_ERR(ln->phy);
			phy_set_drvdata(ln->phy, ln);
		}
	}

	pp = devm_of_phy_provider_register(dev, al_serdes_phy_xlate);
	if (IS_ERR(pp))
		return PTR_ERR(pp);

	dev_info(dev, "%u groups x %u lanes registered as PHYs\n",
		 AL_SERDES_PHY_GROUPS, AL_SERDES_PHY_LANES);
	return 0;
}

static const struct of_device_id al_serdes_phy_of_match[] = {
	{ .compatible = "annapurna-labs,al-serdes" },
	{ }
};
MODULE_DEVICE_TABLE(of, al_serdes_phy_of_match);

static struct platform_driver al_serdes_phy_driver = {
	.probe	= al_serdes_phy_probe,
	.driver	= {
		.name			= "al_serdes_phy",
		.of_match_table		= al_serdes_phy_of_match,
		.suppress_bind_attrs	= true,
	},
};
module_platform_driver(al_serdes_phy_driver);

MODULE_DESCRIPTION("Annapurna Labs Alpine SerDes PHY provider");
MODULE_LICENSE("GPL");
