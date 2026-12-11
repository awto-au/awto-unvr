/*
 * linux/drivers/soc/alpine/alpine_serdes.c
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/thermal.h>

#include "al_serdes.h"
#include "alpine_serdes.h"

#include <linux/netdevice.h>

static void __iomem *serdes_base;

//#define SERDES_GROUP_SIZE	0x400
static uint32_t serdes_grp_offset[] = {0, 0x400, 0x800, 0xc00};

static struct al_serdes_grp_obj serdes_grp_obj[AL_SRDS_NUM_GROUPS];

static int al_serdes_resource_init(void)
{
	struct device_node *np;

	/* Find the serdes node and make sure it is not disabled */
	np = of_find_compatible_node(NULL, NULL, "annapurna-labs,al-serdes");

	if (np && of_device_is_available(np)) {
		serdes_base = of_iomap(np, 0);
		BUG_ON(!serdes_base);
	} else {
		pr_err("%s: init serdes regs base failed!\n", __func__);
		serdes_base = NULL;
	}
	return 0;
}

static int alpine_serdes_thermal_get(void)
{
	struct thermal_zone_device *thermal;
	int temp;

	/* Returns degrees C. Both paths must divide: the core reports
	 * millidegrees and the fallback used to return them raw, so a fallback
	 * reading came out 1000x high (#283). */
	thermal = thermal_zone_get_zone_by_name("cpu-thermal");
	if (IS_ERR(thermal)) {
		pr_info("%s: falling back to the al_thermal zone\n", __func__);
		thermal = thermal_zone_get_zone_by_name("al_thermal");
	}
	/* No zone or a failed read: report 25 C rather than BUG(). The sensor is
	 * optional and the only consumer is the 25G HAL's eye-tuning
	 * compensation, so a nominal value degrades accuracy, not function. */
	if (IS_ERR(thermal) ||
	    thermal_zone_get_temp(thermal, &temp)) {
		pr_warn_once("%s: no usable thermal zone; assuming 25 C\n",
			     __func__);
		return 25;
	}

	return (int)(temp / 1000);
}

void __iomem *alpine_serdes_resource_get(u32 group)
{
	void __iomem *base = NULL;

	if (group >= AL_SRDS_NUM_GROUPS)
		return NULL;

	if (serdes_base)
		base = serdes_base + serdes_grp_offset[group];

	return base;
}

static struct alpine_serdes_eth_group_mode {
	struct mutex			lock;
	enum alpine_serdes_eth_mode	mode;
	bool				mode_set;
} alpine_serdes_eth_group_mode[AL_SRDS_NUM_GROUPS] = {
	{
		.lock = __MUTEX_INITIALIZER(alpine_serdes_eth_group_mode[0].lock),
		.mode_set = false,
	},
	{
		.lock = __MUTEX_INITIALIZER(alpine_serdes_eth_group_mode[1].lock),
		.mode_set = false,
	},
	{
		.lock = __MUTEX_INITIALIZER(alpine_serdes_eth_group_mode[2].lock),
		.mode_set = false,
	},
	{
		.lock = __MUTEX_INITIALIZER(alpine_serdes_eth_group_mode[3].lock),
		.mode_set = false,
	}};

int alpine_serdes_eth_mode_set(
	u32				group,
	enum alpine_serdes_eth_mode	mode)
{
	struct alpine_serdes_eth_group_mode *group_mode;

	if (!serdes_base || group >= AL_SRDS_NUM_GROUPS)
		return -EINVAL;

	group_mode = &alpine_serdes_eth_group_mode[group];

	mutex_lock(&group_mode->lock);

	if (!group_mode->mode_set || (group_mode->mode != mode)) {
		struct al_serdes_grp_obj *obj = &serdes_grp_obj[group];

		if (mode == ALPINE_SERDES_ETH_MODE_SGMII)
			obj->mode_set_sgmii(obj);
		else
			obj->mode_set_kr(obj);

		group_mode->mode = mode;
		group_mode->mode_set = true;
	}

	mutex_unlock(&group_mode->lock);

	return 0;
}

void alpine_serdes_eth_group_lock(u32 group)
{
	if (WARN_ON(group >= AL_SRDS_NUM_GROUPS))
		return;

	mutex_lock(&alpine_serdes_eth_group_mode[group].lock);
}

int alpine_serdes_eth_group_trylock(u32 group)
{
	if (WARN_ON(group >= AL_SRDS_NUM_GROUPS))
		return 0;

	return mutex_trylock(&alpine_serdes_eth_group_mode[group].lock);
}

void alpine_serdes_eth_group_unlock(u32 group)
{
	if (WARN_ON(group >= AL_SRDS_NUM_GROUPS))
		return;

	mutex_unlock(&alpine_serdes_eth_group_mode[group].lock);
}

struct al_serdes_grp_obj *alpine_serdes_grp_obj_get(u32 group)
{
	/* No DT base: the objs hold ops with a NULL regs_base, never hand them out. */
	if (group >= AL_SRDS_NUM_GROUPS || !serdes_base)
		return NULL;

	return &serdes_grp_obj[group];
}

void alpine_serdes_grp_objs_exit(void)
{
	if (serdes_base)
		iounmap(serdes_base);
	serdes_base = NULL;
}

int alpine_serdes_grp_objs_init(void)
{
	u32 group;

	al_serdes_resource_init();

	for (group = 0; group < AL_SRDS_NUM_GROUPS; group++) {
		al_serdes_handle_grp_init(
			alpine_serdes_resource_get(group), group, &serdes_grp_obj[group]);

		al_serdes_temperature_get_cb_set(&serdes_grp_obj[group],
						 &alpine_serdes_thermal_get);
	}

	return 0;
}
