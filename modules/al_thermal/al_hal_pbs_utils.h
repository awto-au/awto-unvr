/*******************************************************************************
Copyright (C) 2015 Annapurna Labs Ltd.

This file may be licensed under the terms of the Annapurna Labs Commercial
License Agreement.

Alternatively, this file can be distributed under the terms of the GNU General
Public License V2 as published by the Free Software Foundation and can be
found at http://www.gnu.org/licenses/gpl-2.0.html

Alternatively, redistribution and use in source and binary forms, with or
without modification, are permitted provided that the following conditions are
met:

    *     Redistributions of source code must retain the above copyright notice,
this list of conditions and the following disclaimer.

    *     Redistributions in binary form must reproduce the above copyright
notice, this list of conditions and the following disclaimer in
the documentation and/or other materials provided with the
distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

*******************************************************************************/

/**
 * @defgroup group_pbs_utils PBS Utils
 * @ingroup group_pbs_api
 *  PBS UTILS API
 *  @{
 * @file   al_hal_pbs_utils.h
 *
 * @brief C Header file for PBS miscelaneous utils
 */

#ifndef __AL_HAL_PBS_UTILS_H__
#define __AL_HAL_PBS_UTILS_H__

#include "al_hal_pbs_regs.h"
#include "al_hal_types.h"

/* *INDENT-OFF* */
#ifdef __cplusplus
extern "C" {
#endif
/* *INDENT-ON* */

/**
 * Get Device ID
 *
 * @param	pbs_regs
 *		PBS register file base
 *
 * @returns	Device ID:
 *		PBS_UNIT_CHIP_ID_DEV_ID_ALPINE_V1 - Alpine V1
 *		PBS_UNIT_CHIP_ID_DEV_ID_ALPINE_V2 - Alpine V2
 *		PBS_UNIT_CHIP_ID_DEV_ID_ALPINE_V3 - Alpine V3
 *		...
 */
unsigned int al_pbs_dev_id_get(
	void __iomem *pbs_regs);

#endif
/** @} end of PBS group */
