#pragma once
#include <stdint.h>

/* ABL's continuous-splash framebuffer on sweet: 1080x2400, 32 bpp, scanned out continuously (video mode). */
#ifndef FB_BASE
#define FB_BASE		0x9c000000UL
#endif
#define FB_W		1080
#define FB_H		2400
#define FB_STRIDE	(FB_W * 4)

#define C_BLACK		0xff000000U
#define C_WHITE		0xffffffffU
#define C_GREEN		0xff00ff00U
#define C_YELLOW	0xffffff00U
#define C_RED		0xffff0000U
#define C_GREY		0xff909090U

void fb_clear(uint32_t color);
void fb_color(uint32_t fg);
void fb_goto(unsigned row, unsigned col);
unsigned fb_row(void);
void fb_putc(char c);
void fb_puts(const char *s);
void kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void fb_mute(int on);		/* 1: console output to the log ring only (a UI owns the screen) */
void fb_fill(unsigned x, unsigned y, unsigned w, unsigned h, uint32_t color);
unsigned fb_text(unsigned x, unsigned y, unsigned scale, uint32_t fg, uint32_t bg, const char *str);
