/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Freestanding runtime for the DDR retrain SRAM stage (#393): UART, printf,
 * delays on the arch counter, SP805 watchdog. No DRAM, no U-Boot.
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */
#ifndef DDRTRAIN_STAGE_LIB_H
#define DDRTRAIN_STAGE_LIB_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

int st_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int st_sprintf(char *buf, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void st_putc(char c);
void st_hang(void) __attribute__((noreturn));

/* Arch counter. st_tick_hz is the counter rate in force (changes with the NB PLL). */
extern uint64_t st_tick_hz;
uint64_t st_ticks(void);
uint64_t st_ticks_to_us(uint64_t t);
void st_udelay(unsigned int us);

/* SP805: every UART char and every st_wdt_pet() reloads it. */
void st_wdt_setup(unsigned int hz, unsigned int stall_ms);
void st_wdt_pet(void);
void st_wdt_stop(void);
void st_wdt_reset_now(void) __attribute__((noreturn));

void *memset(void *s, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);
int memcmp(const void *a, const void *b, size_t n);
int strcmp(const char *a, const char *b);

#endif
