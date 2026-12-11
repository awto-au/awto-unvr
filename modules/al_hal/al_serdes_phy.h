/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 Awto / Daniel Tyrrell */
/*
 * Consumer API of the Alpine SerDes PHY provider (al_serdes_phy.ko, #409).
 *
 * DT: phys = <&serdes GROUP LANE>; phy-names = "serdes";
 * Generic PHY API does the mode switch (phy_set_mode_ext, PHY_MODE_ETHERNET);
 * the helpers below expose what the generic API has no verb for: the HAL group
 * object (lane tuning, eq metrics) and the group lock shared with the KR PCS.
 */
#ifndef __AL_SERDES_PHY_H__
#define __AL_SERDES_PHY_H__

#include <linux/phy/phy.h>

#include "al_serdes.h"

#define AL_SERDES_PHY_GROUPS	AL_SRDS_NUM_GROUPS
#define AL_SERDES_PHY_LANES	4

struct al_serdes_grp_obj *al_serdes_phy_obj(struct phy *phy);
unsigned int al_serdes_phy_group(struct phy *phy);
unsigned int al_serdes_phy_lane(struct phy *phy);

/* Group lock: lane params + KR PCS window are shared per group (#310). */
void al_serdes_phy_group_lock(struct phy *phy);
void al_serdes_phy_group_unlock(struct phy *phy);

#endif /* __AL_SERDES_PHY_H__ */
