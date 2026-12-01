#pragma once
#include <stdint.h>

#define SMEM_BASE		0x86000000UL	/* sweet reserved-memory smem@86000000 + 0x200000 */
#define SMEM_SIZE		0x200000UL
#define SMEM_HOST_APPS		0
#define SMEM_HOST_MODEM		1
#define SMEM_HOST_ADSP		2
#define SMEM_HOST_GLOBAL	0xfffe

int smem_init(void);			/* number of partitions visible to apps, or -1 without "$TOC" */
int smem_has_partition(unsigned host);
int smem_get(unsigned host, unsigned item, uint64_t *pa, uint32_t *size);
int smem_alloc(unsigned host, unsigned item, uint32_t size, uint64_t *pa);
