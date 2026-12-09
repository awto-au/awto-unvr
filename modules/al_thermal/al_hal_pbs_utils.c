/*
 * Copyright 2016, Amazon.com, Inc. or its affiliates. All Rights Reserved
 */

#include "al_hal_pbs_utils.h"
#include "al_hal_reg_utils.h"

/**************************************************************************************************/
/**************************************************************************************************/
unsigned int al_pbs_dev_id_get(
	void __iomem *pbs_regs)
{
	struct al_pbs_regs __iomem *regs = (struct al_pbs_regs __iomem *)pbs_regs;

	return (al_reg_read32(&regs->unit.chip_id) & PBS_UNIT_CHIP_ID_DEV_ID_MASK) >>
		PBS_UNIT_CHIP_ID_DEV_ID_SHIFT;
}

