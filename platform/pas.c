/*
 * TrustZone PAS (peripheral authentication service) loader for a split Qualcomm image (.mdt + .bNN) held in the
 * payload, as Linux qcom_mdt_loader + qcom_scm_pas_* and ios-sweet/ios-flame wland's pas_load (OBSERVED working for
 * the sweet ADSP): init_image (ELF header + program headers + hash segment), mem_setup for relocatable images,
 * segment copy to region + (paddr - lowest paddr), optional AOP load_state, auth_and_reset.
 * Runs with the MMU off: every access is a Device access, so TrustZone sees exactly what we wrote.
 */
#include "pas.h"
#include "qmp.h"
#include "sys.h"
#include "usbnet.h"

#define SCM_PIL(cmd)	(0x42000000UL | (2u << 8) | (cmd))

static uint32_t r32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void copy_out(uint64_t dst, const uint8_t *src, uint64_t n)
{
	if (!(dst & 3) && !((uintptr_t)src & 3)) {
		volatile uint32_t *d = (volatile uint32_t *)dst;
		const volatile uint32_t *s = (const volatile uint32_t *)src;
		uint64_t w = n / 4;
		for (uint64_t i = 0; i < w; i++)
			d[i] = s[i];
		dst += w * 4;
		src += w * 4;
		n -= w * 4;
	}
	for (uint64_t i = 0; i < n; i++)
		((volatile uint8_t *)dst)[i] = src[i];
}

static void zero_out(uint64_t dst, uint64_t n)
{
	for (; n && (dst & 3); n--, dst++)
		*(volatile uint8_t *)dst = 0;
	for (; n >= 4; n -= 4, dst += 4)
		*(volatile uint32_t *)dst = 0;
	for (; n; n--, dst++)
		*(volatile uint8_t *)dst = 0;
}

static void seg_name(char *out, const char *base, unsigned i)
{
	unsigned k = 0;
	while (base[k] && k < 40) {
		out[k] = base[k];
		k++;
	}
	out[k++] = '.';
	out[k++] = 'b';
	out[k++] = (char)('0' + i / 10 % 10);
	out[k++] = (char)('0' + i % 10);
	out[k] = 0;
}

int pas_load(const struct pas_args *a, struct pas_report *rep)
{
	char name[48];
	unsigned k = 0;
	while (a->base[k] && k < 40) {
		name[k] = a->base[k];
		k++;
	}
	name[k] = '.', name[k + 1] = 'm', name[k + 2] = 'd', name[k + 3] = 't', name[k + 4] = 0;
	struct payload_file mdt;
	if (payload_find(a->payload, name, &mdt) || mdt.size < 0x34)
		return rep->step = 1, -1;
	const uint8_t *m = mdt.data;
	uint32_t phoff = r32(m + 0x1c), phnum = r32(m + 0x2c) & 0xffff;
	if (phoff + 32ULL * phnum > mdt.size || phnum == 0 || phnum > 64)
		return rep->step = 2, -1;
	int hash = -1, reloc = 0;
	uint64_t min_pa = ~0ULL;
	for (uint32_t i = 0; i < phnum; i++) {
		const uint8_t *ph = m + phoff + 32 * i;
		uint32_t type = r32(ph), paddr = r32(ph + 12), memsz = r32(ph + 20), flags = r32(ph + 24);
		if (((flags >> 24) & 7) == 2)
			hash = (int)i;
		else if (type == 1 && memsz) {
			if (paddr < min_pa)
				min_pa = paddr;
			if (flags & (1u << 27))
				reloc = 1;
		}
	}
	rep->phnum = phnum;
	rep->hash_index = hash;
	rep->relocatable = reloc;
	if (hash < 0 || min_pa == ~0ULL)
		return rep->step = 3, -1;

	/* metadata = ELF header + program headers + hash segment, in our DMA memory */
	const uint8_t *hph = m + phoff + 32 * (uint32_t)hash;
	uint32_t ehsz = phoff + 32 * phnum, hoff = r32(hph + 4), hsz = r32(hph + 16);
	const uint8_t *hdata = 0;
	if (hoff + (uint64_t)hsz <= mdt.size) {
		hdata = m + hoff;
	} else {
		struct payload_file hf;
		seg_name(name, a->base, (unsigned)hash);
		if (payload_find(a->payload, name, &hf) || hf.size < hsz)
			return rep->step = 4, -1;
		hdata = hf.data;
	}
	copy_out(a->meta_pa, m, ehsz);
	copy_out(a->meta_pa + ehsz, hdata, hsz);
	dsb();
	rep->meta_len = ehsz + hsz;

	uint64_t r1 = 0;
	rep->rc_init = smc6(SCM_PIL(1), 2 | (2u << 6), a->pas, a->meta_pa, 0, 0, &r1);
	rep->r1_init = r1;
	if (rep->rc_init || r1)
		return rep->step = 5, -1;
	if (reloc) {
		rep->rc_setup = smc6(SCM_PIL(2), 3, a->pas, a->region, a->region_size, 0, &r1);
		rep->r1_setup = r1;
		if (rep->rc_setup || r1)
			return rep->step = 6, -1;
	}

	uint64_t t0 = ticks();
	rep->bytes = 0;
	for (uint32_t i = 0; i < phnum; i++) {
		const uint8_t *ph = m + phoff + 32 * i;
		uint32_t type = r32(ph), paddr = r32(ph + 12), filesz = r32(ph + 16), memsz = r32(ph + 20),
			 flags = r32(ph + 24);
		if (type != 1 || (int)i == hash || !memsz || ((flags >> 24) & 7) == 2)
			continue;
		uint64_t pa = reloc ? a->region + (paddr - min_pa) : paddr;
		if (pa < a->region || pa + memsz > a->region + a->region_size)
			return rep->step = 7, rep->bad_segment = i, -1;
		if (filesz) {
			struct payload_file sf;
			seg_name(name, a->base, i);
			if (payload_find(a->payload, name, &sf) || sf.size < filesz)
				return rep->step = 8, rep->bad_segment = i, -1;
			copy_out(pa, sf.data, filesz);
			rep->bytes += filesz;
		}
		if (memsz > filesz)
			zero_out(pa + filesz, memsz - filesz);
		rep->segments++;
		usbnet_poll();
	}
	dsb();
	rep->copy_ms = ms_since(t0);

	if (a->qmp_name) {
		char msg[64] = "{class: image, res: load_state, name: ";
		unsigned p = 0;
		while (msg[p])
			p++;
		for (unsigned i = 0; a->qmp_name[i] && p < 50; i++)
			msg[p++] = a->qmp_name[i];
		const char *tail = ", val: on}";
		for (unsigned i = 0; tail[i]; i++)
			msg[p++] = tail[i];
		msg[p] = 0;
		rep->rc_qmp = qmp_send(msg);
	}
	t0 = ticks();
	rep->rc_auth = smc6(SCM_PIL(5), 1, a->pas, 0, 0, 0, &r1);
	rep->r1_auth = r1;
	rep->auth_ms = ms_since(t0);
	if (rep->rc_auth || r1)
		return rep->step = 9, -1;
	rep->step = 10;
	return 0;
}
