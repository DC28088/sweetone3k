/*
 * Minimal SPMI (PMIC arbiter v5) access for the bare-metal runtime, MMU off or Device-mapped.
 * Layout as Linux drivers/spmi/spmi-pmic-arb.c (v5) and ios-sweet's sweet_spmi.c (OBSERVED working on sweet):
 *   core 0x0c440000 (+0 version, +4 APID count, +0x900 + 4*apid = PPID map), cfg 0x0c40a000 (+0x700 + 4*apid owner EE),
 *   observer 0x0e600000 + 0x80*apid (reads), channels 0x0c600000 + 0x10000*apid (writes):
 *   CMD +0x00 (opcode << 27 | addr[7:0] << 4 | len-1), STATUS +0x08, WDATA0 +0x10, RDATA0 +0x18.
 * Reads are allowed for any register; WRITES ONLY to the whitelist below (one register, plus the four SMB5 OTG/Type-C
 * registers in images built with SPMI_ALLOW_OTG).
 */
#include "spmi.h"
#include "sys.h"

#define CORE	0x0c440000UL
#define CFG	0x0c40a000UL
#define OBS	0x0e600000UL
#define CHNL	0x0c600000UL
#define NO_APID	0xffffu

static unsigned count;

int spmi_init(void)
{
	uint32_t ver = rd32(CORE);
	count = rd32(CORE + 4) & 0x7ff;
	if (ver < 0x50000000u || ver >= 0x70000000u || !count || count > 512) {
		count = 0;
		return -1;
	}
	return 0;
}

static uint16_t find_apid(unsigned ppid, unsigned *owner)
{
	uint16_t found = NO_APID;
	for (unsigned i = 0; i < count; i++) {
		uint32_t map = rd32(CORE + 0x900 + 4 * i);
		if (!map || ((map >> 8) & 0xfff) != ppid)
			continue;
		unsigned o = rd32(CFG + 0x700 + 4 * i) & 7;
		if (found == NO_APID || o == 0) {
			found = (uint16_t)i;
			*owner = o;
		}
	}
	return found;
}

static int wait_done(uint64_t status_reg)
{
	uint64_t t0 = ticks();
	while (ms_since(t0) < 5) {
		uint32_t st = rd32(status_reg);
		if (st & 1)
			return (st & 0x0e) ? -2 : 0;
	}
	return -3;
}

int spmi_read(unsigned sid, unsigned addr, uint8_t *out)
{
	unsigned owner = 0;
	uint16_t apid = count ? find_apid((sid << 8) | (addr >> 8), &owner) : NO_APID;
	if (apid == NO_APID)
		return -1;
	uint64_t o = OBS + 0x80UL * apid;
	dsb();
	wr32(o, (1u << 27) | ((addr & 0xff) << 4));	/* EXT_READL, 1 byte */
	dsb();
	int r = wait_done(o + 8);
	if (r)
		return r;
	*out = (uint8_t)rd32(o + 0x18);
	return 0;
}

static int write_allowed(unsigned sid, unsigned addr)
{
	if (sid != 0)
		return 0;
	if (addr == SPMI_PON_SOFT_RB_SPARE)		/* PM6150 PON reboot reason (Linux qcom-pon.c) */
		return 1;
#ifdef SPMI_ALLOW_OTG
	/* usbvbus only: SMB5 switching frequency, OTG current limit, OTG enable source, OTG enable, Type-C power role
	 * (smb5-reg.h) */
	if (addr == 0x1150 || addr == 0x1152 || addr == 0x1153 || addr == 0x1140 || addr == 0x1544)
		return 1;
#endif
#ifdef SPMI_ALLOW_FSW
	/* noise test only: SMB5 DCDC_FSW_SEL (switching frequency; Linux smb5-lib.c chg_freq_list: 7, 8, 11, 15) */
	if (addr == 0x1150)
		return 1;
#endif
	return 0;
}

int spmi_write(unsigned sid, unsigned addr, uint8_t val)
{
	if (!write_allowed(sid, addr))
		return -10;
	unsigned owner = 9;
	uint16_t apid = count ? find_apid((sid << 8) | (addr >> 8), &owner) : NO_APID;
	if (apid == NO_APID)
		return -1;
	if (owner != 0)
		return -4;					/* not ours (EE 0): the arbiter would deny it */
	uint64_t ch = CHNL + 0x10000UL * apid;
	dsb();
	wr32(ch + 0x10, val);
	dsb();
	wr32(ch, (0u << 27) | ((addr & 0xff) << 4));	/* EXT_WRITEL, 1 byte */
	dsb();
	return wait_done(ch + 8);
}
