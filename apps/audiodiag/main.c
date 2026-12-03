/*
 * M5b audiodiag, stages 1+2+3a: boot the ADSP (LPASS Q6) from bare metal, open its GLINK edge, answer QRTR and
 * pd-mapper, ask APR (apr_audio_svc) for the ADSP state (AVCS GET_STATE; 1 = running), then (3a) bring the
 * digital codec up far enough to find the WCD9375 on SoundWire and read its chip ID. 3a enables clocks, the
 * codec's 1.8 V supply (L10A), its reset line and the SoundWire buses only: no amplifier, no analog output.
 * 3b: codec DMA port, headphone path (class AB, quiet), apps-SMMU stream for the ADSP, and a 3 s 1 kHz tone
 * through ASM/ADM (ios-sweet's sequencer): -26 dBFS samples at -20 dB digital volume.
 * Sequence as ios-sweet's wland `adsp` (OBSERVED working on sweet, READY after ~110-139 ms there):
 *   RPMh proxy votes lcx/lmx (top levels) -> SMP2P outbound item 429 ("master-kernel", "sleepstate" = awake)
 *   -> TrustZone PAS 1: init_image, mem_setup 0x95700000+0x2600000, segments, AOP load_state adsp, auth_and_reset
 *   -> watch the ADSP's inbound SMP2P item 443 "slave-kernel" (bit 0 err-fatal, 1 ready, 2 proxy-unvote, 3 stop-ack)
 * The MMU stays off: every access is a Device access (like ios-sweet's /dev/pmem path). No storage access.
 * Nothing else is started: no modem, no GLINK/QRTR yet, so the ADSP's later behaviour without them is part of
 * what this stage observes.
 */
#include "../../platform/sys.h"
#include "../../platform/fb.h"
#include "../../platform/fdt.h"
#include "../../platform/payload.h"
#include "../../platform/qcom.h"
#include "../../platform/smem.h"
#include "../../platform/rpmh.h"
#include "../../platform/qmp.h"
#include "../../platform/pas.h"
#include "../../platform/glink.h"
#include "../../platform/adspedge.h"
#include "../../platform/qrtr.h"
#include "../../audio/sweet_apr.h"
#include "../../audio/lpass_cdc.h"
#include "../../audio/hph.h"
#include "../../audio/sweet_pcm.h"
#include "../../platform/smmu.h"
#include "../../platform/usbnet.h"
#include "../../platform/fastrpc.h"
#include "../../platform/sensorfs.h"

#ifndef BUILD_ID
#define BUILD_ID "unknown"
#endif

#define PAS_ADSP	1
#define ADSP_PA		0x95700000UL
#define ADSP_SIZE	0x02600000UL
/* PAS metadata scratch (ELF + program headers + hash segment, ~9 KB): in our image, so it cannot collide with it */
static uint8_t pas_meta[0x10000] __attribute__((aligned(4096)));
#define META_PA		((uint64_t)(uintptr_t)pas_meta)
#define SMP2P_OUT	429
#define SMP2P_IN	443
#define SMP2P_MAGIC	0x504d5324u

struct initrd {
	uint64_t start, end;
};

static int name_is(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

static int fdt_initrd(const char *path, const char *name, const uint8_t *v, uint32_t len, void *ctx)
{
	struct initrd *r = ctx;
	if (!name_is(path, "/chosen"))
		return 0;
	uint64_t x = len == 8 ? (uint64_t)be32(v) << 32 | be32(v + 4) : be32(v);
	if (name_is(name, "linux,initrd-start"))
		r->start = x;
	else if (name_is(name, "linux,initrd-end"))
		r->end = x;
	return 0;
}

static void wr_name(uint64_t pa, const char *name)
{
	uint32_t w[4] = { 0, 0, 0, 0 };
	for (unsigned i = 0; i < 16 && name[i]; i++)
		w[i / 4] |= (uint32_t)(uint8_t)name[i] << (8 * (i % 4));
	for (unsigned i = 0; i < 4; i++)
		wr32(pa + 4 * i, w[i]);
}

static int rd_name_is(uint64_t pa, const char *want)
{
	for (unsigned i = 0; i < 16; i++) {
		char c = (char)(rd32(pa + (i & ~3u)) >> (8 * (i & 3)));
		if (c != want[i])
			return 0;
		if (!c)
			return 1;
	}
	return 1;
}

/* Outbound SMP2P item (apps -> ADSP): "master-kernel" (bit 0 = stop request) and "sleepstate" (bit 0 = awake). */
static int smp2p_out_create(uint64_t *out)
{
	uint64_t pa;
	if (smem_alloc(SMEM_HOST_ADSP, SMP2P_OUT, 20 + 16 * 20, &pa))
		return -1;
	if (rd32(pa) != SMP2P_MAGIC) {
		wr32(pa + 8, 0 | (2u << 16));		/* local pid 0 (apps), remote pid 2 (ADSP) */
		wr32(pa + 12, 16 | (2u << 16));		/* 16 entries total, 2 valid */
		wr32(pa + 16, 0);
		wr_name(pa + 20, "master-kernel");
		wr32(pa + 36, 0);
		wr_name(pa + 40, "sleepstate");
		wr32(pa + 56, 1);
		wr32(pa, SMP2P_MAGIC);
		dsb();
		wr32(pa + 4, 1 | (1u << 8));		/* version 1, features */
	}
	wr32(pa + 36, rd32(pa + 36) & ~1u);		/* no stop request */
	ipc_kick(IPC_ADSP_SMP2P);
	*out = pa;
	return 0;
}

/* 0 and *v = "slave-kernel" bits, or -1 while the ADSP has not created its item/entry. */
static int adsp_state(uint32_t *v)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_ADSP, SMP2P_IN, &pa, &sz) || rd32(pa) != SMP2P_MAGIC)
		return -1;
	uint32_t n = rd32(pa + 12) >> 16;
	for (uint32_t i = 0; i < n && i < 16; i++) {
		uint64_t e = pa + 20 + 20UL * i;
		if (rd_name_is(e, "slave-kernel")) {
			*v = rd32(e + 16);
			return 0;
		}
	}
	return -1;
}

static void crash_reason(void)
{
	uint64_t pa;
	uint32_t sz;
	if (smem_get(SMEM_HOST_ADSP, 423, &pa, &sz)) {
		kprintf("SMEM 423 (CRASH REASON) ABSENT\n");
		return;
	}
	fb_puts("REASON: ");
	for (uint32_t i = 0; i < sz && i < 120; i++) {
		char c = (char)(rd32(pa + (i & ~3u)) >> (8 * (i & 3)));
		if (!c)
			break;
		fb_putc(c >= 32 && c < 127 ? c : ' ');
	}
	fb_putc('\n');
}

static void head(const char *s)
{
	fb_color(C_GREEN);
	fb_puts(s);
	fb_color(C_WHITE);
}

static void fail(const char *what, long code)
{
	fb_color(C_RED);
	kprintf("FAILED: %s (%ld)\n", what, code);
	halt_for_fastboot();
}

/* ---- stage 2: GLINK edge, QRTR/pd-mapper, APR ---- */

static int apr_state = -1;
static unsigned apr_rx_count;

static struct sweet_pcm pcm;
static int pcm_active;
static int (*apr_hook)(const struct sweet_apr_msg *m);	/* passthru: session-time replies (never printed) */

/* One outstanding synchronous APR command (stage 3). */
static struct {
	uint32_t token, opcode, rsp_opcode;
	int done;
	uint32_t status, value;
} pend;

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void apr_rx(const uint8_t *p, size_t n)
{
	struct sweet_apr_msg m;
	apr_rx_count++;
	if (sweet_apr_parse(p, n, &m)) {
		kprintf("%5lu APR: MALFORMED %u BYTES\n", edge_ms(), (unsigned)n);
		return;
	}
	uint32_t op = 0, st = 0;
	if (apr_hook && apr_hook(&m))
		return;
	if (pcm_active) {
		int r = sweet_pcm_receive(&pcm, p, n);
		if (r < 0)
			kprintf("%5lu PCM: RESPONSE REJECTED (STEP %u STATUS %x)\n", edge_ms(), pcm.step, pcm.status);
		if (r)
			return;
	}
	if (m.opcode == AVCS_CMDRSP_ADSP_EVENT_GET_STATE && m.payload_len >= 4) {
		apr_state = (int)le32(m.payload);
		kprintf("%5lu APR: ADSP STATE %d (%s)\n", edge_ms(), apr_state, apr_state == 1 ? "RUNNING" : "?");
	} else if (pend.opcode && !pend.done && pend.rsp_opcode && m.opcode == pend.rsp_opcode) {
		pend.value = m.payload_len >= 4 ? le32(m.payload) : 0;
		pend.status = 0;
		pend.done = 1;
	} else if (!sweet_apr_basic_result(&m, &op, &st)) {
		if (pend.opcode && !pend.done && op == pend.opcode) {
			pend.status = st;
			pend.done = 1;
		} else {
			kprintf("%5lu APR: RESULT OP %x STATUS %u\n", edge_ms(), op, st);
		}
	} else {
		kprintf("%5lu APR: OPCODE %x FROM %u:%u\n", edge_ms(), m.opcode, m.src_domain, m.src_svc);
	}
}

/* Send one command and wait for its answer. Returns the ADSP status (0 = OK), or -1 on timeout/send error. */
static long apr_call(const uint8_t *pkt, size_t n, uint32_t rsp_opcode, unsigned timeout_ms, uint32_t *value)
{
	pend.token = le32(pkt + 12);
	pend.opcode = le32(pkt + 16);
	pend.rsp_opcode = rsp_opcode;
	pend.done = 0;
	pend.status = 0;
	pend.value = 0;
	if (!n || edge_apr_send(pkt, n))
		return -1;
	uint64_t t = ticks();
	while (!pend.done && ms_since(t) < timeout_ms)
		edge_poll(2);
	long r = pend.done ? (long)pend.status : -1;
	if (value)
		*value = pend.value;
	pend.opcode = 0;
	return r;
}

/* ---- stage 3a: digital codec up to the WCD9375 chip ID ---- */

static uint32_t token3 = 0x300;

static long afe_clock(uint32_t id, uint32_t hz)
{
	uint8_t b[96];
	long r = apr_call(b, sweet_apr_afe_clock(b, sizeof(b), 0, ++token3, id, hz, 1), 0, 1000, 0);
	const char *how = "V1";
	if (r) {	/* ADSPs that want the instance-id form refuse v1 */
		r = apr_call(b, sweet_apr_afe_clock_v2(b, sizeof(b), 0, ++token3, id, hz, 1), 0, 1000, 0);
		how = "V2";
	}
	kprintf("%5lu AFE CLOCK %x %u HZ: %s STATUS %ld\n", edge_ms(), id, hz, how, r);
	return r;
}

static void show_pins(const char *when)
{
	kprintf("%5lu LPI %s:", edge_ms(), when);
	for (unsigned pin = 18; pin <= 24; pin++)
		kprintf(" %u=%x/%x", pin, lpi_val(pin), lpi_dir(pin));
	kprintf("\n");
}

static int vrm_on(const char *name, unsigned mv, unsigned mode)
{
	uint32_t addr, aoff, alen;
	if (rpmh_lookup(name, &addr, &aoff, &alen))
		return -1;
	int r1 = rpmh_write(addr + 0, mv, 200);		/* RPMH_REGULATOR_REG_VRM_VOLTAGE (mV) */
	int r2 = rpmh_write(addr + 8, mode, 200);	/* VRM_MODE */
	int r3 = rpmh_write(addr + 4, 1, 200);		/* VRM_ENABLE */
	kprintf("%5lu RPMH %s @%x: %u MV MODE %u ON (RC %d %d %d)\n", edge_ms(), name, addr, mv, mode, r1, r2, r3);
	return r1 || r2 || r3;
}

static void show_swrm(const char *name, uintptr_t b)
{
	kprintf("%5lu SWRM %s: VERSION %x PARAMS %x INTR %x SLV %x FIFO %x\n", edge_ms(), name,
		swrm_rd(b, SWRM_COMP_HW_VERSION), swrm_rd(b, SWRM_COMP_PARAMS), swrm_rd(b, SWRM_INTERRUPT_STATUS),
		swrm_rd(b, SWRM_MCP_SLV_STATUS), swrm_rd(b, SWRM_CMD_FIFO_STATUS));
}

static struct swrm_slave tx, rx;

/* Returns the number of steps passed; 7 = chip ID read. */
static int stage3a(void)
{
	uint8_t b[96];
	uint32_t handle = 0;
	long r = -1;
	for (int i = 0; i < 10 && r != 0; i++) {	/* the AFE answers EBUSY (12) while AVS services start */
		r = apr_call(b, sweet_apr_afe_hw_vote(b, sizeof(b), 0, ++token3, AFE_LPASS_CORE_HW_MACRO_BLOCK,
					"LPASS_HW_MACRO"), AFE_CMD_RSP_REMOTE_LPASS_CORE_HW_VOTE_REQUEST, 1000, &handle);
		kprintf("%5lu AFE LPASS CORE HW VOTE: STATUS %ld HANDLE %u\n", edge_ms(), r, handle);
		if (r)
			edge_poll(500);
	}
	if (r)
		return 0;
	if (afe_clock(Q6AFE_LPASS_CLK_ID_TX_CORE_MCLK, 19200000) ||
	    afe_clock(Q6AFE_LPASS_CLK_ID_TX_CORE_NPL_MCLK, 19200000))
		return 1;

	/* Bolero: SoundWire pad slew rate (bolero_probe), TX MCLK (every macro's MCLK_MUX0), RX MCLK, both SWR clocks */
	kprintf("%5lu CDC BEFORE: TX MCLK %x FS %x SWR %x, RX MCLK %x FS %x SWR %x, SLEW %x %x\n", edge_ms(),
		rd32(CDC_TX_BASE), rd32(CDC_TX_BASE + 4), rd32(CDC_TX_SWR_CONTROL), rd32(CDC_RX_BASE + 0x100),
		rd32(CDC_RX_BASE + 0x104), rd32(CDC_RX_SWR_CONTROL), rd32(0x62b6f000UL), rd32(0x62b6f004UL));
	wr32(0x62b6f000UL, 0x3333);
	wr32(0x62b6f004UL, 0xf);
	cdc_tx_mclk_on();
	cdc_rx_mclk_on();
	cdc_swr_clk_on(CDC_TX_SWR_CONTROL);
	cdc_swr_clk_on(CDC_RX_SWR_CONTROL);
	kprintf("%5lu CDC AFTER:  TX MCLK %x FS %x SWR %x, RX MCLK %x FS %x SWR %x, SLEW %x %x\n", edge_ms(),
		rd32(CDC_TX_BASE), rd32(CDC_TX_BASE + 4), rd32(CDC_TX_SWR_CONTROL), rd32(CDC_RX_BASE + 0x100),
		rd32(CDC_RX_BASE + 0x104), rd32(CDC_RX_SWR_CONTROL), rd32(0x62b6f000UL), rd32(0x62b6f004UL));

	/* SoundWire pins (aud_active): TX clk 18 func2, data 19 func3, 20 func2; RX clk 21, data 22, 23 func2 */
	show_pins("BEFORE");
	lpi_pin(18, 2, 8, LPI_KEEPER, -1);
	lpi_pin(19, 3, 8, LPI_KEEPER, -1);
	lpi_pin(20, 2, 8, LPI_KEEPER, -1);
	for (unsigned pin = 21; pin <= 23; pin++)
		lpi_pin(pin, 2, 8, LPI_KEEPER, -1);

	/* SoundWire masters up before the codec leaves reset (swrm_probe runs before wcd937x_bind) */
	show_swrm("TX", SWRM_TX_BASE);
	show_swrm("RX", SWRM_RX_BASE);
	swrm_master_init(SWRM_TX_BASE);
	swrm_master_init(SWRM_RX_BASE);

	/* WCD937x static supplies: L10A 1.8 V (rxtx LDO + vddpx-1, 35 mA total: HPM). BOB (micbias) untouched. */
	if (vrm_on("ldoa10", 1800, 7))
		return 2;
	udelay(1000);

	/* wcd937x_reset: aud_sleep (func2, 16 mA, no pull, low), then aud_active (high); 5 ms for auto-enumeration */
	lpi_pin(WCD937X_RESET_PIN, 2, 16, LPI_NO_PULL, 0);
	udelay(1000);
	lpi_pin(WCD937X_RESET_PIN, 2, 16, LPI_NO_PULL, 1);
	show_pins("AFTER");
	uint64_t t = ticks();
	int ftx = -1, frx = -1;
	while (ms_since(t) < 1000 && (ftx || frx)) {
		edge_poll(5);
		ftx = swrm_find_slave(SWRM_TX_BASE, WCD937X_TX_SLAVE_ID, &tx);
		frx = swrm_find_slave(SWRM_RX_BASE, WCD937X_RX_SLAVE_ID, &rx);
	}
	show_swrm("TX", SWRM_TX_BASE);
	show_swrm("RX", SWRM_RX_BASE);
	kprintf("%5lu SWR TX SLAVE: %d DEV %u ID %x:%x STATUS %u AFTER %lu MS\n", edge_ms(), ftx, tx.dev_num,
		tx.id_hi, tx.id_lo, tx.status, ms_since(t));
	kprintf("%5lu SWR RX SLAVE: %d DEV %u ID %x:%x STATUS %u\n", edge_ms(), frx, rx.dev_num, rx.id_hi, rx.id_lo,
		rx.status);
	if (ftx)
		return 3;

	/* Read the codec through the TX slave (the wcd937x regmap uses it): SCP DevId 0x50-0x55, chip ID, efuse */
	uint8_t d[6] = { 0 }, id[4] = { 0 }, efuse = 0;
	int bad = 0;
	for (unsigned i = 0; i < 6; i++)
		bad |= swrm_read(SWRM_TX_BASE, tx.dev_num, 0x50 + i, &d[i]);
	kprintf("%5lu SCP DEVID: %x %x %x %x %x %x%s\n", edge_ms(), d[0], d[1], d[2], d[3], d[4], d[5],
		bad ? " (READ ERRORS)" : "");
	bad = 0;
	for (unsigned i = 0; i < 4; i++)
		bad |= swrm_read(SWRM_TX_BASE, tx.dev_num, 0x3401 + i, &id[i]);
	bad |= swrm_read(SWRM_TX_BASE, tx.dev_num, 0x34b0, &efuse);
	unsigned variant = (efuse & 0x1e) >> 1;
	kprintf("%5lu WCD937X CHIP ID %x %x %x %x, EFUSE %x: VARIANT %u (%s)%s\n", edge_ms(), id[0], id[1], id[2], id[3],
		efuse, variant, variant == 5 ? "WCD9375" : variant == 0 ? "WCD9370" : "?", bad ? " (READ ERRORS)" : "");
	if (bad)
		return 4;
	if (!(id[0] == 1 && id[1] == 0 && id[2] == 0xa && id[3] == 1))
		return 5;
	if (rx.dev_num == 0 || frx)
		return 6;
	return 7;
}

/* ---- stage 3b: headphone tone ---- */

static int probe_reads(unsigned core, const uint64_t *addr, unsigned n, uint32_t *val, unsigned timeout_ms);
static int run_on_core(unsigned core, int (*fn)(void *), void *arg, unsigned timeout_ms, int *ret);
static int job_post(unsigned core, int (*fn)(void *), void *arg);	/* start fn(arg) there, do not wait */
static int job_finished(unsigned core, int *ret);			/* 1 once the posted job returned */
static const uint8_t *g_payload;

/* apps-SMMU work runs on cpu1 (cpu0's reads of 0x15000000 hung in runs 1 and 2; cpu1's answered in run 2) */
#define SMMU_CORE	1
static int job_probe(void *a) { return smmu_probe(a); }
/* sCR0 read every ~2 ms for 400 ms; cpu0 sees the progress even if a read never completes */
static volatile struct { uint32_t n, last; uint64_t t0, t_last; } rr;
static int job_reread(void *a)
{
	(void)a;
	rr.t0 = ticks();
	for (unsigned i = 0; i < 200; i++) {
		uint64_t t = ticks();
		rr.last = rd32(0x15000000UL);
		rr.t_last = ticks();
		dsb();
		rr.n = i + 1;
		dsb();
		while (ticks() - t < tick_hz() / 500)
			;
	}
	return 0;
}
static int job_map(void *a) { return smmu_map_adsp(a); }
static struct { int cb; uint32_t fsr, fsynr; uint64_t far; } fault_job;
static int job_fault(void *a)
{
	(void)a;
	return smmu_fault(fault_job.cb, &fault_job.fsr, &fault_job.far, &fault_job.fsynr);
}

#define PCM_IOVA	0xa0000000ul
#define PCM_ALIAS	(1ul << 32)		/* msm-audio-ion SID bits: 0x1b21 & 0xf */
static uint8_t pcm_mem[SWEET_PCM_MAP_BYTES] __attribute__((aligned(4096)));
static uint8_t smmu_tables[3 * 4096] __attribute__((aligned(4096)));

static void dc_civac(const void *p, size_t n)
{
	for (uintptr_t a = (uintptr_t)p & ~63ul; a < (uintptr_t)p + n; a += 64)
		__asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
	dsb();
}

static int bcm_vote(const char *name)
{
	uint32_t addr, aoff, alen;
	if (rpmh_lookup(name, &addr, &aoff, &alen))
		return -1;
	int r = rpmh_write(addr, 1u << 30 | 1u << 29 | 1u << 14 | 1u, 200);	/* commit | valid | x 1 | y 1 */
	kprintf("%5lu BCM %s @%x: VOTE 1/1 RC %d\n", edge_ms(), name, addr, r);
	return r;
}

static long afe_cmd(const uint8_t *b, size_t n, const char *what)
{
	long r = apr_call(b, n, 0, 1000, 0);
	kprintf("%5lu AFE %s: STATUS %ld\n", edge_ms(), what, r);
	return r;
}

/* Apps SMMU reachable and sane: BCM votes SN15 + CN0 first (ios-sweet 0149), probe reads on a spare core, a
 * 200-read stability check, the geometry. Once per boot; 0 = banks may be programmed. */
static int smmu_rc = 1;

static int smmu_ready(void)
{
	if (smmu_rc <= 0)
		return smmu_rc;
	if (bcm_vote("SN15") || bcm_vote("CN0"))
		return smmu_rc = -1;
	edge_poll(50);				/* ios-sweet 0149 waited 50 ms between the votes and the first read */
	static const uint64_t pa[4] = { 0x15182000UL, 0x15000000UL, 0x15000020UL, 0x15000024UL };
	uint32_t pv[4] = { 0 };
	int got = probe_reads(1, pa, 4, pv, 300);
	for (int i = 0; i < got; i++)
		kprintf("%5lu   %lx = %x\n", edge_ms(), pa[i], pv[i]);
	if (got != 4) {
		/* second try on a fresh core: more of the path voted (system NoC, gem NoC), longer settle */
		bcm_vote("SN0");
		bcm_vote("SH0");
		bcm_vote("SN1");
		edge_poll(200);
		got = probe_reads(2, pa + 1, 1, pv, 300);
		if (got == 1)
			kprintf("%5lu   %lx = %x (AFTER SN0/SH0/SN1)\n", edge_ms(), pa[1], pv[0]);
		return smmu_rc = -1;			/* even if it answered now: stop here, nothing else this boot */
	}
	int rrret = -9;
	int rrr = run_on_core(SMMU_CORE, job_reread, 0, 600, &rrret);
	kprintf("%5lu SMMU REREAD ON CPU%u: %u OF 200 READS, LAST %x AT %lu MS INTO THE JOB%s\n", edge_ms(), SMMU_CORE,
		rr.n, rr.last, rr.n ? (unsigned long)((rr.t_last - rr.t0) / (tick_hz() / 1000)) : 0ul,
		rrr ? " - STALLED" : "");
	if (rrr)
		return smmu_rc = -1;
	struct smmu_info si = { 0 };
	int pr = -9;
	if (run_on_core(SMMU_CORE, job_probe, &si, 300, &pr))
		return smmu_rc = -1;
	kprintf("%5lu SMMU: SCR0 %x ID0 %x ID1 %x: %u SMRS %u CBS PAGE-COUNT %u (%d)\n", edge_ms(), si.scr0, si.id0,
		si.id1, si.nsmr, si.ncb, si.npage, pr);
	if (pr)
		return smmu_rc = -1;
	return smmu_rc = 0;
}

/* Headphone output up to a mapped ASM buffer: codec init (digital volume digital_db), AFE CDC_DMA_RX_0 48 kHz
 * 16-bit stereo started, HPH powered, bus votes, apps-SMMU bank for SID 0x1b21 mapping pcm_mem at PCM_IOVA.
 * Returns 0, or where it stopped: 1 L15A, 2 AFE (nothing powered), 3 SMMU (output already powered down again). */
static struct smmu_map out_mp;

static void out_down(void)
{
	uint8_t b[64];
	hph_power_down();
	afe_cmd(b, sweet_apr_afe_port(b, sizeof(b), 0, ++token3, 0, AFE_PORT_ID_RX_CODEC_DMA_RX_0), "CDC DMA RX0 STOP");
}

static int out_up(int digital_db, int analog_vol)
{
	uint8_t b[128];
	if (vrm_on("ldoa15", 1800, 7))		/* WCD937x cdc-vdd-buck (on demand in the driver) */
		return 1;
	udelay(250);
	struct hph_cfg hc = { tx.dev_num, rx.dev_num, digital_db, analog_vol };
	hph_codec_init(&hc);

	/* AFE: CDC_DMA_RX_0 48 kHz 16-bit stereo, mask 0x3 (RX0, RX1), then port start */
	long r = afe_cmd(b, sweet_apr_afe_cdc_dma_config(b, sizeof(b), 0, ++token3, AFE_PORT_ID_RX_CODEC_DMA_RX_0,
				48000, 16, 2, 0x3), "CDC DMA RX0 CONFIG V1");
	if (r)
		r = afe_cmd(b, sweet_apr_afe_cdc_dma_config_v3(b, sizeof(b), 0, ++token3,
				AFE_PORT_ID_RX_CODEC_DMA_RX_0, 48000, 16, 2, 0x3), "CDC DMA RX0 CONFIG V3");
	if (r)
		return 2;
	if (afe_cmd(b, sweet_apr_afe_port(b, sizeof(b), 0, ++token3, 1, AFE_PORT_ID_RX_CODEC_DMA_RX_0),
		    "CDC DMA RX0 START"))
		return 2;

	hph_power_up();
	hph_status();

	/* apps SMMU (votes + probe once per boot), then a translating bank for SID 0x1b21 */
	if (smmu_ready())
		goto off;
	dc_civac(pcm_mem, sizeof(pcm_mem));
	dc_civac(smmu_tables, sizeof(smmu_tables));
	struct smmu_map mp = { 0x1b21, PCM_IOVA, PCM_ALIAS, (uintptr_t)pcm_mem, SWEET_PCM_MAP_BYTES,
			       (uintptr_t)smmu_tables, -1, -1, 0, 0 };
	int mr = -9;
	if (run_on_core(SMMU_CORE, job_map, &mp, 500, &mr))
		goto off;
	kprintf("%5lu SMMU: SID 1B21 %lx(+%lx) -> %lx: RC %d CB %d SMR %d (%x / %x)\n", edge_ms(), PCM_IOVA,
		PCM_ALIAS, (uint64_t)(uintptr_t)pcm_mem, mr, mp.cb, mp.smr, mp.smr_val, mp.s2cr_val);
	out_mp = mp;
	if (mr)
		goto off;
	return 0;
off:
	out_down();
	return 3;
}

/* SMMU fault status of the PCM bank; returns FSR (0 also when it could not be read). */
static uint32_t out_fault(void)
{
	fault_job.cb = out_mp.cb;
	int fr = -9;
	if (run_on_core(SMMU_CORE, job_fault, 0, 300, &fr) || fr)
		return 0;
	kprintf("%5lu SMMU CB%d: FSR %x FAR %lx FSYNR0 %x\n", edge_ms(), out_mp.cb, fault_job.fsr, fault_job.far,
		fault_job.fsynr);
	return fault_job.fsr;
}

/* ---- FastRPC: root PD + sensors PD listeners, so the sensors PD finishes its init (its dog otherwise kills the
 * ADSP ~40 s after boot). The DSP sees the buffer through a translating bank for SID 0x1b23 (fastrpc's stream). ---- */
#define RPC_IOVA	0x80000000ul
#define RPC_ALIAS	(3ul << 32)		/* stream bits of SID 0x1b23 */
static uint8_t rpc_dma[FASTRPC_DMA_SIZE] __attribute__((aligned(FASTRPC_DMA_SIZE)));
static uint8_t rpc_tables[3 * 4096] __attribute__((aligned(4096)));
static int rpc_rc = -99;

static void rpc_rx(const uint8_t *p, size_t n) { fastrpc_rx(p, n); }

static int rpc_up(void)
{
	uint64_t sz;
	uint32_t mode;
	if (sfs_stat("/vendor/etc/sensors/config", &sz, &mode)) {
		kprintf("%5lu RPC: NO SENSOR FILES IN THE PAYLOAD, NOT STARTED\n", edge_ms());
		return rpc_rc = -1;
	}
	if (!edge_rpc_up()) {
		kprintf("%5lu RPC: FASTRPCGLINK-APPS-DSP NOT OPEN\n", edge_ms());
		return rpc_rc = -2;
	}
	if (smmu_ready())
		return rpc_rc = -3;
	struct smmu_map mp = { 0x1b23, RPC_IOVA, RPC_ALIAS, (uintptr_t)rpc_dma, FASTRPC_DMA_SIZE,
			       (uintptr_t)rpc_tables, -1, -1, 0, 0 };
	int mr = -9;
	if (run_on_core(SMMU_CORE, job_map, &mp, 500, &mr) || mr) {
		kprintf("%5lu RPC: SMMU MAP FOR 1B23 FAILED (%d)\n", edge_ms(), mr);
		return rpc_rc = -4;
	}
	kprintf("%5lu SMMU: SID 1B23 %lx(+%lx) -> %lx: CB %d SMR %d (%x / %x)\n", edge_ms(), RPC_IOVA, RPC_ALIAS,
		(uint64_t)(uintptr_t)rpc_dma, mp.cb, mp.smr, mp.smr_val, mp.s2cr_val);
	edge_set_rpc_rx(rpc_rx);
	return rpc_rc = fastrpc_start(edge_rpc_send, rpc_dma, RPC_IOVA | RPC_ALIAS, 1);
}

static void rpc_line(void)
{
	struct fastrpc_state f;
	fastrpc_state(&f);
	const struct sfs_stats *fs = sfs_stats();
	kprintf("%5lu RPC: ROOT %s %u, SENSORS %s %u; %u FILE CALLS, %u ERRORS; %u WRITES, %u PERSIST FILES\n",
		edge_ms(), fastrpc_state_name(f.root), f.root_calls, fastrpc_state_name(f.sns), f.sns_calls, f.std_calls,
		f.errors, fs->writes, fs->persist_files);
}

/* Send whatever the PCM sequencer has ready (setup/teardown commands and due writes). */
static void pcm_pump(void)
{
	uint8_t b[128];
	sweet_pcm_poll(&pcm, edge_ms());
	for (unsigned i = 0; i < SWEET_PCM_SLOTS; i++) {
		size_t n = sweet_pcm_next(&pcm, b, sizeof(b), edge_ms());
		if (!n)
			break;
		if (edge_apr_send(b, n)) {
			sweet_pcm_abort(&pcm, 0xfffffffdu);
			break;
		}
	}
}

#ifndef AUDIODIAG_PASSTHRU
/* Returns the number of steps passed; 6 = tone played to the end with every buffer consumed. */
static int stage3b(void)
{
	/* 1 kHz sine, peak 1640 (-26 dBFS), both channels; 480 frames per slot = whole cycles */
	static const int16_t sine[48] = { 0, 214, 424, 628, 820, 998, 1160, 1301, 1420, 1515, 1584, 1626, 1640, 1626,
		1584, 1515, 1420, 1301, 1160, 998, 820, 628, 424, 214, 0, -214, -424, -628, -820, -998, -1160, -1301,
		-1420, -1515, -1584, -1626, -1640, -1626, -1584, -1515, -1420, -1301, -1160, -998, -820, -628, -424,
		-214 };
	for (unsigned slot = 0; slot < SWEET_PCM_SLOTS; slot++)
		for (unsigned f = 0; f < SWEET_PCM_PERIOD / 4; f++) {
			uint16_t v = (uint16_t)sine[f % 48];
			uint8_t *q = pcm_mem + slot * SWEET_PCM_STRIDE + f * 4;
			q[0] = q[2] = (uint8_t)v;
			q[1] = q[3] = (uint8_t)(v >> 8);
		}
	int u = out_up(-20, 0);
	if (u)
		return u - 1;			/* 0 L15A, 1 AFE, 2 SMMU (as before the split) */

	/* ASM/ADM: map, open, COPP on CDC_DMA_RX_0, route, format, run, 300 x 10 ms writes, teardown */
	sweet_pcm_init(&pcm, PCM_IOVA | PCM_ALIAS, AFE_PORT_ID_RX_CODEC_DMA_RX_0, AFE_PORT_INDEX_RX_CODEC_DMA_RX_0);
	sweet_pcm_set_limit(&pcm, 300);
	pcm_active = 1;
	unsigned last_step = 99;
	uint64_t t = ticks();
	while (!pcm.done && ms_since(t) < 15000) {
		edge_poll(1);
		pcm_pump();
		if (pcm.step != last_step) {
			kprintf("%5lu PCM: STEP %u SENT %u DONE %u HANDLE %x COPP %u STATUS %x%s\n", edge_ms(), pcm.step,
				pcm.sent, pcm.completed, pcm.handle, pcm.copp, pcm.status, pcm.adm_default ? " (DEFAULT TOPO)" : "");
			last_step = pcm.step;
		}
	}
	pcm_active = 0;
	kprintf("%5lu PCM: %s FAILED %u STATUS %x SENT %u COMPLETED %u MAPPED %u STREAM %u COPP %u\n", edge_ms(),
		pcm.done ? "DONE" : "TIMEOUT", pcm.failed, pcm.status, pcm.sent, pcm.completed, pcm.mapped,
		pcm.stream_open, pcm.copp_open);
	uint32_t fsr = out_fault();
	hph_status();
	out_down();
	if (!pcm.done || pcm.failed)
		return 3;
	if (pcm.completed != 300)
		return 4;
	if (fsr & ~0x400u)			/* bit 10 is the FSR format field, not a fault (ios-sweet) */
		return 5;
	return 6;
}
#else
#include "passthru.c"
#endif

void main(uint64_t dtb)
{
	fb_clear(C_BLACK);
#ifdef AUDIODIAG_PASSTHRU
	head("SWEETONE3K PASSTHRU (M5C): GUITAR (AB13X, USB) -> NAM A2-FULL -> HEADPHONES\n");
#else
	head("SWEETONE3K AUDIODIAG (M5B) STAGES 1+2+3A+3B\n");
#endif
	kprintf("BUILD %s\n", BUILD_ID);

	/* USB log first: the PC (tools/usblog.py) receives everything printed from here on. */
	int us = usbnet_start();
	uint64_t tu = ticks();
	while (us == 0 && !usbnet_ready() && ms_since(tu) < 15000)
		usbnet_poll();
	const struct usbnet_stats *ust = usbnet_stats();
	kprintf("USB LOG: START %d, %s AFTER %lu MS (SPEED %u, RESETS %u)\n", us,
		usbnet_ready() ? "PC CONNECTED" : "NO PC", ms_since(tu), ust->speed, ust->resets);

	struct initrd rd = { 0, 0 };
	if (fdt_walk((const void *)dtb, fdt_initrd, &rd) < 0 || rd.end <= rd.start)
		fail("NO RAMDISK IN /CHOSEN", 0);
	const uint8_t *pl = (const uint8_t *)rd.start;
	int nf = payload_check(pl, rd.end - rd.start);
	if (nf < 0)
		fail("PAYLOAD", nf);
	sfs_init(pl);
	g_payload = pl;
	struct payload_file mdt;
	if (payload_find(pl, "adsp.mdt", &mdt))
		fail("ADSP.MDT NOT IN PAYLOAD", 0);

	head("STAGE 1: ADSP BOOT\n");
	int np = smem_init();
	if (np < 0 || !smem_has_partition(SMEM_HOST_ADSP))
		fail("NO SMEM APPS-ADSP PARTITION", np);
	struct rpmh_info ri;
	int r = rpmh_init(&ri);
	if (r)
		fail("RPMH INIT", r);
	const char *arcs[2] = { "lcx.lvl", "lmx.lvl" };
	for (int i = 0; i < 2; i++) {
		uint32_t addr;
		unsigned top, nl;
		if (rpmh_arc_top(arcs[i], &addr, &top, &nl))
			fail("ARC NOT IN CMD-DB", i);
		int w = rpmh_write(addr, top, 200);
		if (w)
			fail("RPMH VOTE", w);
	}
#ifdef AUDIODIAG_PASSTHRU
	/* Bluetooth before the ADSP: its setup holds this core ~3 s, which the ADSP's GLINK / FastRPC must not wait for */
	head("BLUETOOTH: BACKING TRACK RECEIVER\n");
	bt_rc = pt_bt_start();
	kprintf("%5lu BLUETOOTH: RC %d STAGE %d%s\n", edge_ms(), bt_rc, bti.stage,
		bt_rc ? " - NO BACKING TRACK" : ": DISCOVERABLE AS SWEETONE3K (BLUETOOTH CORE STARTED)");
#endif
	uint64_t out;
	if (smp2p_out_create(&out))
		fail("SMP2P OUT ITEM 429", 0);
	struct pas_args pa = { PAS_ADSP, pl, "adsp", ADSP_PA, ADSP_SIZE, META_PA, "adsp" };
	struct pas_report rep = { 0 };
	int p = pas_load(&pa, &rep);
	kprintf("PAS: INIT %ld SETUP %ld AUTH %ld, %lu BYTES\n", rep.rc_init, rep.rc_setup, rep.rc_auth, rep.bytes);
	if (p)
		fail("PAS AT STEP", rep.step);
	uint64_t t0 = ticks();
	uint32_t v = 0, last = 0xffffffffu;
	while (ms_since(t0) < 2000 && !(adsp_state(&v) == 0 && (v & 2)))
		usbnet_poll();
	kprintf("SLAVE-KERNEL %x AFTER %lu MS\n", v, ms_since(t0));
	if (!(v & 2) || (v & 1))
		fail("ADSP NOT READY", (long)v);
	last = v;

	head("STAGE 2: GLINK / QRTR / APR (TIME IN MS)\n");
	t0 = ticks();
	while (!glink_remote_ready() && ms_since(t0) < 10000)
		usbnet_poll();
	if (!glink_remote_ready())
		fail("NO GLINK RX FIFO (ITEM 480)", 0);
	edge_set_rx(qrtr_rx, apr_rx);
	if (edge_open(1500, t0))
		fail("GLINK OPEN", 0);

	int apr_sent = 0, fatal = 0;
	uint64_t apr_sent_ms = 0;
	while (ms_since(t0) < 60000) {
		edge_poll(5);
		if (!apr_sent && edge_apr_up()) {
			uint8_t b[64];
			size_t n = sweet_apr_avcs_get_state(b, sizeof(b), 0x20, 1);
			if (n && !edge_apr_send(b, n)) {
				apr_sent = 1;
				apr_sent_ms = edge_ms();
				kprintf("%5lu APR: GET_STATE SENT\n", apr_sent_ms);
			}
		}
		if (adsp_state(&v) == 0 && v != last) {
			kprintf("%5lu SLAVE-KERNEL %x%s\n", edge_ms(), v, v & 1 ? " ERR-FATAL" : "");
			last = v;
			if ((v & 1) && !fatal) {
				fatal = 1;
				crash_reason();
			}
		}
		if (apr_state == 1 && edge_ms() > apr_sent_ms + 2000)
			break;	/* answered, then watched for 2 s more */
	}

	int s3 = -1, s3b = -1;
	if (apr_state == 1 && !fatal) {
		head("STAGE 2R: FASTRPC (ROOT + SENSORS PD LISTENERS)\n");
		int rr = rpc_up();
		kprintf("%5lu RPC: START %d\n", edge_ms(), rr);
		t0 = ticks();
		while (!rr && ms_since(t0) < 3000)
			edge_poll(5);		/* attach + listener setup, first file calls */
		rpc_line();
		head("STAGE 3A: DIGITAL CODEC, SOUNDWIRE, WCD9375 ID\n");
		s3 = stage3a();
		kprintf("%5lu STAGE 3A: %d OF 7 STEPS\n", edge_ms(), s3);
		t0 = ticks();
		uint64_t t_rpc = ticks();
		while (ms_since(t0) < 10000) {	/* ADSP watch; also lets its services settle (ios-sweet waits 15 s) */
			edge_poll(5);
			if (ms_since(t_rpc) >= 2000) {
				t_rpc = ticks();
				rpc_line();
			}
			if (adsp_state(&v) == 0 && v != last) {
				kprintf("%5lu SLAVE-KERNEL %x%s\n", edge_ms(), v, v & 1 ? " ERR-FATAL" : "");
				last = v;
				if ((v & 1) && !fatal) {
					fatal = 1;
					crash_reason();
				}
			}
		}
		if (s3 == 7 && !fatal) {
#ifdef AUDIODIAG_PASSTHRU
			head("STAGE 3P: PASSTHROUGH (AB13X -> NAM -> HEADPHONES)\n");
			int p3 = stage3p();
			kprintf("%5lu STAGE 3P: RC %d\n", edge_ms(), p3);
			s3b = p3 == 0 ? 6 : 100 + p3;
#else
			head("STAGE 3B: HEADPHONE TONE (1 KHZ, QUIET, 3 S)\n");
			s3b = stage3b();
			kprintf("%5lu STAGE 3B: %d OF 6 STEPS\n", edge_ms(), s3b);
#endif
		}
		/* watch the ADSP after the codec work: 5 s, or until 90 s after its boot while FastRPC serves (the sensors
		 * PD dog fired ~40 s after boot without it, passthru run 1) */
		t0 = ticks();
		unsigned watch_ms = 5000;
		if (rpc_rc == 0 && edge_ms() < 90000 && !fatal)
			watch_ms = (unsigned)(90000 - edge_ms());
		uint64_t t_rl = ticks();
		while (ms_since(t0) < watch_ms && !fatal) {
			edge_poll(5);
			if (ms_since(t_rl) >= 10000) {
				t_rl = ticks();
				rpc_line();
			}
			if (adsp_state(&v) == 0 && v != last) {
				kprintf("%5lu SLAVE-KERNEL %x%s\n", edge_ms(), v, v & 1 ? " ERR-FATAL" : "");
				last = v;
				if ((v & 1) && !fatal) {
					fatal = 1;
					crash_reason();
				}
			}
		}
	}

	edge_summary();
	rpc_line();
	fastrpc_summary();
	kprintf("QRTR: HELLO %u LOOKUPS %u SERVERS %u PDM %u TFTP %u\n", qrtr_stats.hello, qrtr_stats.lookups,
		qrtr_stats.servers, qrtr_stats.pd_lookups, qrtr_stats.tftp_requests);
	int ok = apr_state == 1 && !fatal && !qrtr_stats.pd_failures;
	fb_color(ok ? C_GREEN : C_RED);
	if (ok && s3 == 7 && s3b == 6)
#ifdef AUDIODIAG_PASSTHRU
		kprintf("RESULT: PASSTHROUGH RAN ITS FULL TIME: GUITAR -> HEADPHONES, NO DSP FAULT\n");
#else
		kprintf("RESULT: TONE PLAYED THROUGH THE HEADPHONE PATH: 300/300 BUFFERS, NO DSP OR SMMU FAULT\n");
#endif
	else if (ok && s3 == 7)
		kprintf("RESULT: WCD9375 FOUND; STAGE 3B/3P STOPPED: %d, NO DSP FAULT\n", s3b);
	else if (ok)
		kprintf("RESULT: ADSP RUNNING, NO FAULT; STAGE 3A STOPPED AFTER STEP %d\n", s3);
	else if (apr_state == 1)
		kprintf("RESULT: APR ANSWERED, BUT A FAULT FOLLOWED\n");
	else if (apr_sent)
		kprintf("RESULT: APR CHANNEL OPEN, NO STATE ANSWER (RX %u)\n", apr_rx_count);
	else
		kprintf("RESULT: NO APR CHANNEL IN 60 S\n");
	fb_color(C_WHITE);
	kprintf("USB LOG: %lu BYTES SENT, RX %u TX %u FRAMES\n", ust->log_bytes, ust->rx_frames, ust->tx_frames);
	fb_color(C_GREEN);
	fb_puts(usbnet_ready() ? "LOG IS ON THE PC.\n" : "NO USB LOG: PLEASE PHOTOGRAPH THIS SCREEN.\n");
	halt_for_fastboot();
}

/*
 * Probe cores: a first read of a register block that might not answer (the apps SMMU stalled cpu0 on
 * 2026-12-02) runs on a spare A55 started for it with PSCI CPU_ON, never powered off again (bootdiag: cpu6 must
 * not be turned off before cpu7 starts; cores 1-5 are used here). cpu0 waits with a timeout, so a stall costs
 * one core, and the USB log and the hands-free reboot keep working (if the bus itself is not blocked).
 */
#define PROBE_MAX 8
static volatile struct probe_job {
	uint32_t n, done, started;
	uint64_t addr[PROBE_MAX];
	uint32_t val[PROBE_MAX];
} probe[8];
static volatile struct core_job {
	uint32_t seq, done_seq, entered;
	uint64_t t_entered;
	int (*fn)(void *);
	void *arg;
	int ret;
} jobs[8];
extern char secondary_entry[];

void secondary_main(uint64_t idx)
{
	volatile struct probe_job *j = &probe[idx & 7];
	j->started = 1;
	dsb();
	for (uint32_t i = 0; i < j->n && i < PROBE_MAX; i++) {
		j->val[i] = rd32(j->addr[i]);
		dsb();
		j->done = i + 1;
		dsb();
	}
	/* then serve jobs from cpu0 (run_on_core) for the rest of the boot; no kprintf on this core */
	volatile struct core_job *c = &jobs[idx & 7];
	for (;;) {
		while (c->seq == c->done_seq)
			__asm__ volatile("wfe");
		dsb();
		c->entered = c->seq;
		c->t_entered = ticks();
		dsb();
		c->ret = c->fn(c->arg);
		dsb();
		c->done_seq = c->seq;
		dsb();
		__asm__ volatile("sev");
	}
}

/* Runs fn(arg) on a core already started by probe_reads(); 0 = finished in time (result in *ret). */
static int run_on_core(unsigned core, int (*fn)(void *), void *arg, unsigned timeout_ms, int *ret)
{
	volatile struct core_job *c = &jobs[core & 7];
	if (!probe[core & 7].started) {
		kprintf("%5lu JOB CPU%u: CORE NOT STARTED\n", edge_ms(), core);
		return -1;
	}
	if (c->seq != c->done_seq) {
		kprintf("%5lu JOB CPU%u: STILL BUSY WITH THE LAST JOB\n", edge_ms(), core);
		return -1;
	}
	c->fn = fn;
	c->arg = arg;
	dsb();
	c->seq = c->seq + 1;
	dsb();
	__asm__ volatile("sev");
	uint64_t t = ticks();
	while (c->done_seq != c->seq && ms_since(t) < timeout_ms)
		usbnet_poll();
	if (c->done_seq != c->seq) {
		kprintf("%5lu JOB CPU%u: NO ANSWER IN %u MS - STALLED (JOB %s, %lu MS AFTER THE REQUEST)\n", edge_ms(), core,
			timeout_ms, c->entered == c->seq ? "ENTERED" : "NEVER ENTERED",
			c->entered == c->seq ? (unsigned long)((c->t_entered - t) / (tick_hz() / 1000)) : 0ul);
		return -1;
	}
	*ret = c->ret;
	return 0;
}

__attribute__((unused)) static int job_post(unsigned core, int (*fn)(void *), void *arg)
{
	volatile struct core_job *c = &jobs[core & 7];
	if (!probe[core & 7].started || c->seq != c->done_seq)
		return -1;
	c->fn = fn;
	c->arg = arg;
	dsb();
	c->seq = c->seq + 1;
	dsb();
	__asm__ volatile("sev");
	return 0;
}

__attribute__((unused)) static int job_finished(unsigned core, int *ret)
{
	volatile struct core_job *c = &jobs[core & 7];
	if (c->done_seq != c->seq)
		return 0;
	*ret = c->ret;
	return 1;
}

/* Returns the number of reads that completed (n = all); -1 if the core did not start. */
static int probe_reads(unsigned core, const uint64_t *addr, unsigned n, uint32_t *val, unsigned timeout_ms)
{
	volatile struct probe_job *j = &probe[core & 7];
	j->n = n > PROBE_MAX ? PROBE_MAX : n;
	j->done = 0;
	j->started = 0;
	for (unsigned i = 0; i < j->n; i++)
		j->addr[i] = addr[i];
	dsb();
	int64_t r = smc4(PSCI_CPU_ON, (uint64_t)core << 8, (uint64_t)(uintptr_t)secondary_entry, core);
	uint64_t t = ticks();
	while (!(j->started && j->done == j->n) && ms_since(t) < timeout_ms)
		usbnet_poll();
	for (unsigned i = 0; i < j->done; i++)
		val[i] = j->val[i];
	kprintf("%5lu PROBE CPU%u (CPU_ON %ld, STARTED %u): %u OF %u READS%s\n", edge_ms(), core, r, j->started,
		j->done, j->n, j->done == j->n ? "" : " - STALLED");
	return j->started ? (int)j->done : -1;
}
