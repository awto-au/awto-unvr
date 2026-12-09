/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Board table + lookup for the ubnthal shim; pure, host-testable (tests/test_ubnt_shim.py). */
#ifndef UBNT_BOARDS_H
#define UBNT_BOARDS_H

#include <linux/types.h>

#define UBNT_DEFAULT_SYSID 0xea16 /* this box (DT compatible "ubnt,unvr") */

struct ubnt_board {
	u16 boardid;
	const char *name, *shortname;
};

static const struct ubnt_board ubnt_boards[] = {
	{ 0xea16, "UniFi-NVR-4", "UNVR4" },
	{ 0xea1a, "UniFi-NVR-4", "UNVR4" },
	{ 0xea20, "Unifi-NVR-PRO", "UNVRPRO" },
};

#define UBNT_NBOARDS (sizeof(ubnt_boards) / sizeof(ubnt_boards[0]))

/* Never NULL: an id not in the table gets the default board, so sfpd always sees shortname=. */
static inline const struct ubnt_board *ubnt_board_for(u16 boardid, u16 dflt)
{
	const struct ubnt_board *def = &ubnt_boards[0];
	unsigned int n;

	for (n = 0; n < UBNT_NBOARDS; n++) {
		if (ubnt_boards[n].boardid == boardid)
			return &ubnt_boards[n];
		if (ubnt_boards[n].boardid == dflt)
			def = &ubnt_boards[n];
	}
	return def;
}

#endif
