/* Host test: render the console into memory and write a raw dump; tools/raw2png.py makes it a PNG (make test-host). */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
uint32_t *host_fb;
static int render(const char *out);
void usbnet_poll(void) {}
#include "../platform/fb.h"
int main(int argc, char **argv)
{
	(void)argc;
	return render(argv[1]);
}

static int render(const char *out)
{
	host_fb = calloc((size_t)FB_W * FB_H, 4);
	fb_clear(C_BLACK);
	fb_color(C_GREEN);
	kprintf("SWEETONE3K BOOTDIAG (M3)  BUILD %s\n\n", "test");
	fb_color(C_WHITE);
	fb_puts(" !\"#%'()*+,-./0123456789:<=>?\nABCDEFGHIJKLMNOPQRSTUVWXYZ[]_\nthe quick brown fox jumps over the lazy dog\n");
	kprintf("MIDR %lx  %d %u %5u|%05x|\n", 0x51df804eUL, -42, 7u, 12u, 0xabcu);
	fb_color(C_YELLOW);
	kprintf("REBOOT TO FASTBOOT IN %3u S (OR HOLD POWER+VOL-DOWN)", 120u);
	FILE *f = fopen(out, "wb");
	fwrite(host_fb, 4, (size_t)FB_W * 400, f); /* top 400 rows */
	fclose(f);
	return 0;
}
