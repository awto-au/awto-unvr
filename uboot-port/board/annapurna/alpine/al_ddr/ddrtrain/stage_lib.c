// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Freestanding runtime for the DDR retrain SRAM stage (#393).
 * Copyright (C) 2026 Awto / Daniel Tyrrell
 */

#include "stage_lib.h"

/* UART0: ns16550, reg-shift 2, on the SB clock (unaffected by the NB relock). */
#define UART_BASE	0xfd883000UL
#define UART_THR	0x00
#define UART_LSR	0x14
#define UART_LSR_THRE	0x20

/* SP805 wdt0 (docs/reboot-driver-handover.md): Load, Value, Control, IntClr, Lock. */
#define WDT_BASE	0xfd88c000UL
#define WDT_LOAD	0x000
#define WDT_CONTROL	0x008
#define WDT_INTCLR	0x00c
#define WDT_LOCK	0xc00
#define WDT_UNLOCK_KEY	0x1acce551U
#define WDT_INTEN_RESEN	0x3

uint64_t st_tick_hz;

static inline void w32(uintptr_t a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
}

static inline uint32_t r32(uintptr_t a)
{
	return *(volatile uint32_t *)a;
}

/* ---- watchdog ---- */

static int wdt_armed;

/* SP805 resets on the 2nd expiry without IntClr, so LOAD is half the stall. */
void st_wdt_setup(unsigned int hz, unsigned int stall_ms)
{
	uint64_t load = (uint64_t)hz / 1000 * stall_ms / 2;

	if (load > 0xffffffffULL)
		load = 0xffffffffULL;
	w32(WDT_BASE + WDT_LOCK, WDT_UNLOCK_KEY);
	w32(WDT_BASE + WDT_LOAD, (uint32_t)load);
	w32(WDT_BASE + WDT_INTCLR, 1);
	w32(WDT_BASE + WDT_CONTROL, WDT_INTEN_RESEN);
	wdt_armed = 1;
}

void st_wdt_pet(void)
{
	if (wdt_armed)
		w32(WDT_BASE + WDT_INTCLR, 1);
}

void st_wdt_stop(void)
{
	w32(WDT_BASE + WDT_LOCK, WDT_UNLOCK_KEY);
	w32(WDT_BASE + WDT_CONTROL, 0);
	wdt_armed = 0;
}

void st_wdt_reset_now(void)
{
	w32(WDT_BASE + WDT_LOCK, WDT_UNLOCK_KEY);
	w32(WDT_BASE + WDT_LOAD, 0x100);	/* = U-Boot reset_cpu() */
	w32(WDT_BASE + WDT_INTCLR, 1);
	w32(WDT_BASE + WDT_CONTROL, WDT_INTEN_RESEN);
	for (;;)
		asm volatile("wfi");
}

/* No pet: the armed watchdog resets the box. */
void st_hang(void)
{
	for (;;)
		asm volatile("wfi");
}

/* ---- arch counter ---- */

uint64_t st_ticks(void)
{
	uint64_t v;

	asm volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

uint64_t st_ticks_to_us(uint64_t t)
{
	return t * 1000000ULL / st_tick_hz;
}

void st_udelay(unsigned int us)
{
	uint64_t t0 = st_ticks(), n = (uint64_t)us * st_tick_hz / 1000000ULL + 1;

	while (st_ticks() - t0 < n)
		;
}

/* ---- console ---- */

static void uart_tx(char c)
{
	while (!(r32(UART_BASE + UART_LSR) & UART_LSR_THRE))
		;
	w32(UART_BASE + UART_THR, (uint8_t)c);
}

void st_putc(char c)
{
	if (c == '\n')
		uart_tx('\r');
	uart_tx(c);
	st_wdt_pet();
}

struct sink {
	char *buf;	/* NULL = UART */
	int n;
};

static void out(struct sink *s, char c)
{
	if (s->buf)
		s->buf[s->n] = c;
	else
		st_putc(c);
	s->n++;
}

static void out_num(struct sink *s, unsigned long long v, unsigned int base,
		    int upper, int width, char pad, int neg)
{
	const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	char tmp[24];
	int i = 0;

	do {
		tmp[i++] = dig[v % base];
		v /= base;
	} while (v);
	if (neg && pad == '0')
		out(s, '-');
	for (width -= i + neg; width > 0; width--)
		out(s, pad);
	if (neg && pad != '0')
		out(s, '-');
	while (i)
		out(s, tmp[--i]);
}

/* %[-0][width][l|ll|z]{d,i,u,x,X,p,s,c,%}; '-' left-justifies %s only. */
static int vfmt(struct sink *s, const char *f, va_list ap)
{
	for (; *f; f++) {
		int width = 0, lng = 0, left = 0;
		char pad = ' ';

		if (*f != '%') {
			out(s, *f);
			continue;
		}
		f++;
		if (*f == '-') {
			left = 1;
			f++;
		}
		if (*f == '0') {
			pad = '0';
			f++;
		}
		while (*f >= '0' && *f <= '9')
			width = width * 10 + (*f++ - '0');
		while (*f == 'l' || *f == 'z') {
			lng++;
			f++;
		}
		switch (*f) {
		case 'd':
		case 'i': {
			long long v = lng ? va_arg(ap, long long) : va_arg(ap, int);

			out_num(s, v < 0 ? -(unsigned long long)v : (unsigned long long)v,
				10, 0, width, pad, v < 0);
			break;
		}
		case 'u':
			out_num(s, lng ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned int),
				10, 0, width, pad, 0);
			break;
		case 'x':
		case 'X':
			out_num(s, lng ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned int),
				16, *f == 'X', width, pad, 0);
			break;
		case 'p':
			out(s, '0');
			out(s, 'x');
			out_num(s, (uintptr_t)va_arg(ap, void *), 16, 0, 0, ' ', 0);
			break;
		case 'c':
			out(s, (char)va_arg(ap, int));
			break;
		case 's': {
			const char *p = va_arg(ap, const char *);
			int len = 0;

			if (!p)
				p = "(null)";
			while (p[len])
				len++;
			for (; !left && width > len; width--)
				out(s, ' ');
			while (*p)
				out(s, *p++);
			for (; left && width > len; width--)
				out(s, ' ');
			break;
		}
		case '%':
			out(s, '%');
			break;
		default:
			out(s, '%');
			out(s, *f);
			if (!*f)
				return s->n;
		}
	}
	return s->n;
}

int st_printf(const char *fmt, ...)
{
	struct sink s = { 0 };
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vfmt(&s, fmt, ap);
	va_end(ap);
	return n;
}

int st_sprintf(char *buf, const char *fmt, ...)
{
	struct sink s = { buf, 0 };
	va_list ap;

	va_start(ap, fmt);
	vfmt(&s, fmt, ap);
	va_end(ap);
	buf[s.n] = 0;
	return s.n;
}

/* ---- libc subset (byte loops: MMU off = Device memory, no unaligned access) ---- */

void *memset(void *d, int c, size_t n)
{
	volatile unsigned char *p = d;

	while (n--)
		*p++ = (unsigned char)c;
	return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
	volatile unsigned char *dp = d;
	const unsigned char *sp = s;

	while (n--)
		*dp++ = *sp++;
	return d;
}

int memcmp(const void *a, const void *b, size_t n)
{
	const unsigned char *x = a, *y = b;

	for (; n; n--, x++, y++)
		if (*x != *y)
			return *x - *y;
	return 0;
}

int strcmp(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return (unsigned char)*a - (unsigned char)*b;
}
