#ifndef SWTPM_LINK_H
#define SWTPM_LINK_H

#include <stddef.h>
#include <stdint.h>

typedef struct swtpm_link { int fd; } swtpm_link;

int swtpm_connect(swtpm_link *l, int port);
void swtpm_close(swtpm_link *l);
/* sim_exec_fn: send one command to swtpm, return the response length (0 on failure). */
size_t swtpm_exec(void *ctx, const uint8_t *cmd, size_t len, uint8_t *rsp, size_t cap);

#endif
