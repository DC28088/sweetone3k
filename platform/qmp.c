/*
 * AOSS QMP: short text messages to the always-on processor (AOP) through its message RAM, as Linux
 * drivers/soc/qcom/qcom_aoss.c. Link/channel handshake and message slot layout as ios-flame/ios-sweet wland
 * (OBSERVED working on sweet): RAM 0x0c300000, doorbell APCS IPC bit 0.
 */
#include "qmp.h"
#include "qcom.h"

#define QMP_RAM		0x0c300000UL
#define QMP_UP		0x0000ffffu

int qmp_open(void)
{
	if (rd32(QMP_RAM) != 0x4d41494c || rd32(QMP_RAM + 4) != 1)
		return -1;
	if (rd32(QMP_RAM + 0x24) == QMP_UP && rd32(QMP_RAM + 0x2c) == QMP_UP && rd32(QMP_RAM + 0x30) == QMP_UP)
		return 0;					/* already open (e.g. by ABL) */
	wr32(QMP_RAM + 0x10, rd32(QMP_RAM + 0x0c));		/* ack ucore link state */
	wr32(QMP_RAM + 0x24, QMP_UP);				/* mcore link up */
	ipc_kick(IPC_AOSS);
	if (wait_eq32(QMP_RAM + 0x28, QMP_UP, 1000))
		return -2;
	wr32(QMP_RAM + 0x2c, QMP_UP);				/* mcore channel up */
	ipc_kick(IPC_AOSS);
	if (wait_eq32(QMP_RAM + 0x14, QMP_UP, 1000))
		return -3;
	wr32(QMP_RAM + 0x18, QMP_UP);				/* ack ucore channel */
	ipc_kick(IPC_AOSS);
	if (wait_eq32(QMP_RAM + 0x30, QMP_UP, 1000))
		return -4;
	return 0;
}

int qmp_send(const char *msg)
{
	int r = qmp_open();
	if (r)
		return r;
	uint32_t off = rd32(QMP_RAM + 0x38), buf[16] = { 0 };
	for (unsigned i = 0; i < 63 && msg[i]; i++)
		buf[i / 4] |= (uint32_t)(uint8_t)msg[i] << (8 * (i % 4));
	for (int i = 0; i < 16; i++)
		wr32(QMP_RAM + off + 4 + 4 * i, buf[i]);
	wr32(QMP_RAM + off, sizeof(buf));
	(void)rd32(QMP_RAM + off);
	ipc_kick(IPC_AOSS);
	return wait_eq32(QMP_RAM + off, 0, 1000) ? -5 : 0;
}
