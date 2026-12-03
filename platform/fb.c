/*
 * Framebuffer text console: a hand-drawn 5x7 font (this project's own), scaled x4, on ABL's splash buffer.
 * Lower-case letters print as upper case. No pointer tables: everything stays PC-relative.
 */
#include <stdarg.h>
#include "fb.h"

#define SCALE	4
#define CW	(6 * SCALE)
#define CH	(9 * SCALE)
#define COLS	(FB_W / CW)
#define ROWS	(FB_H / CH)

static const char font_chars[] = " 0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ:.,-_=/()[]+<>!?*%#'\"@";
static const char font[][7][6] = {
	{ ".....", ".....", ".....", ".....", ".....", ".....", "....." }, /* space */
	{ ".###.", "#...#", "#..##", "#.#.#", "##..#", "#...#", ".###." }, /* 0 */
	{ "..#..", ".##..", "..#..", "..#..", "..#..", "..#..", ".###." }, /* 1 */
	{ ".###.", "#...#", "....#", "...#.", "..#..", ".#...", "#####" }, /* 2 */
	{ "#####", "...#.", "..#..", "...#.", "....#", "#...#", ".###." }, /* 3 */
	{ "...#.", "..##.", ".#.#.", "#..#.", "#####", "...#.", "...#." }, /* 4 */
	{ "#####", "#....", "####.", "....#", "....#", "#...#", ".###." }, /* 5 */
	{ "..##.", ".#...", "#....", "####.", "#...#", "#...#", ".###." }, /* 6 */
	{ "#####", "....#", "...#.", "..#..", ".#...", ".#...", ".#..." }, /* 7 */
	{ ".###.", "#...#", "#...#", ".###.", "#...#", "#...#", ".###." }, /* 8 */
	{ ".###.", "#...#", "#...#", ".####", "....#", "...#.", ".##.." }, /* 9 */
	{ ".###.", "#...#", "#...#", "#####", "#...#", "#...#", "#...#" }, /* A */
	{ "####.", "#...#", "#...#", "####.", "#...#", "#...#", "####." }, /* B */
	{ ".###.", "#...#", "#....", "#....", "#....", "#...#", ".###." }, /* C */
	{ "###..", "#..#.", "#...#", "#...#", "#...#", "#..#.", "###.." }, /* D */
	{ "#####", "#....", "#....", "####.", "#....", "#....", "#####" }, /* E */
	{ "#####", "#....", "#....", "####.", "#....", "#....", "#...." }, /* F */
	{ ".###.", "#...#", "#....", "#.###", "#...#", "#...#", ".####" }, /* G */
	{ "#...#", "#...#", "#...#", "#####", "#...#", "#...#", "#...#" }, /* H */
	{ ".###.", "..#..", "..#..", "..#..", "..#..", "..#..", ".###." }, /* I */
	{ "..###", "...#.", "...#.", "...#.", "...#.", "#..#.", ".##.." }, /* J */
	{ "#...#", "#..#.", "#.#..", "##...", "#.#..", "#..#.", "#...#" }, /* K */
	{ "#....", "#....", "#....", "#....", "#....", "#....", "#####" }, /* L */
	{ "#...#", "##.##", "#.#.#", "#.#.#", "#...#", "#...#", "#...#" }, /* M */
	{ "#...#", "#...#", "##..#", "#.#.#", "#..##", "#...#", "#...#" }, /* N */
	{ ".###.", "#...#", "#...#", "#...#", "#...#", "#...#", ".###." }, /* O */
	{ "####.", "#...#", "#...#", "####.", "#....", "#....", "#...." }, /* P */
	{ ".###.", "#...#", "#...#", "#...#", "#.#.#", "#..#.", ".##.#" }, /* Q */
	{ "####.", "#...#", "#...#", "####.", "#.#..", "#..#.", "#...#" }, /* R */
	{ ".####", "#....", "#....", ".###.", "....#", "....#", "####." }, /* S */
	{ "#####", "..#..", "..#..", "..#..", "..#..", "..#..", "..#.." }, /* T */
	{ "#...#", "#...#", "#...#", "#...#", "#...#", "#...#", ".###." }, /* U */
	{ "#...#", "#...#", "#...#", "#...#", "#...#", ".#.#.", "..#.." }, /* V */
	{ "#...#", "#...#", "#...#", "#.#.#", "#.#.#", "#.#.#", ".#.#." }, /* W */
	{ "#...#", "#...#", ".#.#.", "..#..", ".#.#.", "#...#", "#...#" }, /* X */
	{ "#...#", "#...#", ".#.#.", "..#..", "..#..", "..#..", "..#.." }, /* Y */
	{ "#####", "....#", "...#.", "..#..", ".#...", "#....", "#####" }, /* Z */
	{ ".....", "..#..", "..#..", ".....", "..#..", "..#..", "....." }, /* : */
	{ ".....", ".....", ".....", ".....", ".....", ".##..", ".##.." }, /* . */
	{ ".....", ".....", ".....", ".....", ".##..", "..#..", ".#..." }, /* , */
	{ ".....", ".....", ".....", "#####", ".....", ".....", "....." }, /* - */
	{ ".....", ".....", ".....", ".....", ".....", ".....", "#####" }, /* _ */
	{ ".....", ".....", "#####", ".....", "#####", ".....", "....." }, /* = */
	{ ".....", "....#", "...#.", "..#..", ".#...", "#....", "....." }, /* / */
	{ "...#.", "..#..", ".#...", ".#...", ".#...", "..#..", "...#." }, /* ( */
	{ ".#...", "..#..", "...#.", "...#.", "...#.", "..#..", ".#..." }, /* ) */
	{ ".###.", ".#...", ".#...", ".#...", ".#...", ".#...", ".###." }, /* [ */
	{ ".###.", "...#.", "...#.", "...#.", "...#.", "...#.", ".###." }, /* ] */
	{ ".....", "..#..", "..#..", "#####", "..#..", "..#..", "....." }, /* + */
	{ "...#.", "..#..", ".#...", "#....", ".#...", "..#..", "...#." }, /* < */
	{ ".#...", "..#..", "...#.", "....#", "...#.", "..#..", ".#..." }, /* > */
	{ "..#..", "..#..", "..#..", "..#..", "..#..", ".....", "..#.." }, /* ! */
	{ ".###.", "#...#", "....#", "...#.", "..#..", ".....", "..#.." }, /* ? */
	{ ".....", "..#..", "#.#.#", ".###.", "#.#.#", "..#..", "....." }, /* * */
	{ "##...", "##..#", "...#.", "..#..", ".#...", "#..##", "...##" }, /* % */
	{ ".#.#.", ".#.#.", "#####", ".#.#.", "#####", ".#.#.", ".#.#." }, /* # */
	{ "..#..", "..#..", ".#...", ".....", ".....", ".....", "....." }, /* ' */
	{ ".#.#.", ".#.#.", ".....", ".....", ".....", ".....", "....." }, /* " */
	{ ".###.", "#...#", "#.###", "#.#.#", "#.###", "#....", ".###." }, /* @ */
};

/* Console log ring: everything printed is kept here too, for platform/usbnet.c to send. */
#define LOG_RING (256u * 1024u)
static char log_ring[LOG_RING];
static uint64_t log_pos;
extern void usbnet_poll(void);

uint32_t log_read(uint64_t *pos, char *out, uint32_t max)
{
	if (log_pos - *pos > LOG_RING)
		*pos = log_pos - LOG_RING;	/* overrun: skip to the oldest byte still held */
	uint32_t n = 0;
	while (*pos < log_pos && n < max)
		out[n++] = log_ring[(*pos)++ % LOG_RING];
	return n;
}

int log_pending(uint64_t pos) { return pos < log_pos; }

/* Bulk data for the USB log only (not drawn): the caller paces it with usbnet_flush so the ring does not overrun. */
void log_write(const char *p, uint32_t n)
{
	while (n--)
		log_ring[log_pos++ % LOG_RING] = *p++;
}

static unsigned cur_row, cur_col;
static uint32_t cur_fg = C_WHITE;

static inline volatile uint32_t *px(unsigned x, unsigned y)
{
	return (volatile uint32_t *)(FB_BASE + (uintptr_t)y * FB_STRIDE + (uintptr_t)x * 4);
}

void fb_clear(uint32_t color)
{
	volatile uint64_t *p = (volatile uint64_t *)FB_BASE;
	uint64_t v = ((uint64_t)color << 32) | color;
	for (uintptr_t i = 0; i < (uintptr_t)FB_H * FB_STRIDE / 8; i++)
		p[i] = v;
	cur_row = cur_col = 0;
}

void fb_color(uint32_t fg) { cur_fg = fg; }
void fb_goto(unsigned row, unsigned col) { cur_row = row % ROWS; cur_col = col % COLS; }
unsigned fb_row(void) { return cur_row; }

static int glyph_index(char c)
{
	if (c >= 'a' && c <= 'z')
		c = (char)(c - 'a' + 'A');
	for (int i = 0; font_chars[i]; i++)
		if (font_chars[i] == c)
			return i;
	return 52; /* index of "?" in font_chars */
}

static void draw(unsigned row, unsigned col, char c)
{
	int g = glyph_index(c);
	unsigned x0 = col * CW + SCALE, y0 = row * CH + SCALE;
	for (unsigned gy = 0; gy < 7; gy++)
		for (unsigned gx = 0; gx < 5; gx++) {
			uint32_t v = font[g][gy][gx] == '#' ? cur_fg : C_BLACK;
			for (unsigned sy = 0; sy < SCALE; sy++)
				for (unsigned sx = 0; sx < SCALE; sx++)
					*px(x0 + gx * SCALE + sx, y0 + gy * SCALE + sy) = v;
		}
}

static void newline(void)
{
	cur_col = 0;
	if (++cur_row >= ROWS)
		cur_row = 0;
	for (unsigned c = 0; c < COLS; c++)
		draw(cur_row, c, ' ');
}

/* While muted (a UI owns the screen), console output goes to the log ring only. */
static volatile int muted;
void fb_mute(int on) { muted = on; }

void fb_fill(unsigned x, unsigned y, unsigned w, unsigned h, uint32_t color)
{
	if (x >= FB_W || y >= FB_H)
		return;
	if (x + w > FB_W)
		w = FB_W - x;
	if (y + h > FB_H)
		h = FB_H - y;
	uint64_t v2 = ((uint64_t)color << 32) | color;
	for (unsigned r = 0; r < h; r++) {
		volatile uint32_t *p = px(x, y + r);
		unsigned n = w;
		if (n && ((uintptr_t)p & 4)) {
			*p++ = color;
			n--;
		}
		volatile uint64_t *q = (volatile uint64_t *)p;
		for (; n >= 2; n -= 2)
			*q++ = v2;
		if (n)
			*(volatile uint32_t *)q = color;
	}
}

/* Text at a pixel position, each glyph cell 6 x 9 font pixels of scale x scale; bg filled behind it. Independent
 * of the console (any core may call it, one at a time). Returns the x after the last glyph. */
unsigned fb_text(unsigned x, unsigned y, unsigned scale, uint32_t fg, uint32_t bg, const char *str)
{
	for (; *str; str++, x += 6 * scale) {
		if (x + 6 * scale > FB_W)
			break;
		fb_fill(x, y, 6 * scale, 9 * scale, bg);
		int g = glyph_index(*str);
		for (unsigned gy = 0; gy < 7; gy++) {
			unsigned run = 0, start = 0;
			for (unsigned gx = 0; gx <= 5; gx++) {	/* draw runs of set pixels as rectangles */
				int on = gx < 5 && font[g][gy][gx] == '#';
				if (on && !run)
					start = gx;
				if (on)
					run++;
				else if (run) {
					fb_fill(x + (start + 1) * scale, y + (gy + 1) * scale, run * scale, scale, fg);
					run = 0;
				}
			}
		}
	}
	return x;
}

void fb_putc(char c)
{
	log_ring[log_pos++ % LOG_RING] = c;
	if (muted) {
		if (c == '\n')
			usbnet_poll();
		return;
	}
	if (c == '\n') {
		newline();
		usbnet_poll();
		return;
	}
	if (cur_col >= COLS)
		newline();
	draw(cur_row, cur_col++, c);
}

void fb_puts(const char *s)
{
	while (*s)
		fb_putc(*s++);
}

static void put_num(uint64_t v, unsigned base, int width, char pad, int neg)
{
	char buf[24];
	int n = 0;
	do {
		unsigned d = (unsigned)(v % base);
		buf[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v /= base;
	} while (v);
	if (neg)
		buf[n++] = '-';
	while (n < width)
		buf[n++] = pad;
	while (n)
		fb_putc(buf[--n]);
}

void kprintf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	for (; *fmt; fmt++) {
		if (*fmt != '%') {
			fb_putc(*fmt);
			continue;
		}
		fmt++;
		char pad = ' ';
		int width = 0, lng = 0;
		if (*fmt == '0')
			pad = '0', fmt++;
		while (*fmt >= '0' && *fmt <= '9')
			width = width * 10 + (*fmt++ - '0');
		while (*fmt == 'l')
			lng++, fmt++;
		switch (*fmt) {
		case 'c':
			fb_putc((char)va_arg(ap, int));
			break;
		case 's': {
			const char *s = va_arg(ap, const char *);
			fb_puts(s ? s : "(null)");
			break;
		}
		case 'd': {
			int64_t v = lng ? va_arg(ap, int64_t) : va_arg(ap, int);
			put_num(v < 0 ? (uint64_t)-v : (uint64_t)v, 10, width, pad, v < 0);
			break;
		}
		case 'u':
			put_num(lng ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 10, width, pad, 0);
			break;
		case 'x':
			put_num(lng ? va_arg(ap, uint64_t) : va_arg(ap, unsigned), 16, width, pad, 0);
			break;
		case '%':
			fb_putc('%');
			break;
		default:
			fb_putc('?');
			break;
		}
	}
	va_end(ap);
}
