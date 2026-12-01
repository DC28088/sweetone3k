#pragma once
int qmp_open(void);
int qmp_send(const char *msg);	/* 0 = acked by the AOP */
