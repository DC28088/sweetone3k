/* Host preview of the passthru UI (make test-host): renders ui_draw_all + one ui_update with example levels. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
uint32_t *host_fb;
void usbnet_poll(void) {}
#include "../platform/fb.h"
#include "../apps/audiodiag/ui.h"
int main(int argc, char **argv)
{
	(void)argc;
	host_fb = calloc((size_t)FB_W * FB_H, 4);
	static struct ui_shared u;
	strcpy(u.model_name[0], "A2-FULL EXAMPLE"); strcpy(u.model_name[1], "A2-LITE EXAMPLE"); strcpy(u.model_name[2], "VOX-AC30-EDGE-FULL"); u.nmodels = 3; u.model_idx = 2;
	u.eng_ok = 1, u.touch_ok = 1, u.in_pk = 3000, u.out_pk = 26000, u.limited = 1;
	u.elapsed_ms = 83000, u.dsp_lat_us = 8000, u.eng_load_pm = 441, u.glitches = 2;
	u.gain_db = 6, u.gate_db = -46, u.vol_db = 0, u.trk_db = -6, u.gate_open = 1;
	u.bt_state = 3, u.bt_rate = 44100;
	ui_draw_all(&u);
	ui_update(&u, 5000);
	FILE *f = fopen(argv[1], "wb");
	fwrite(host_fb, 4, (size_t)FB_W * FB_H, f);
	fclose(f);
	return 0;
}
