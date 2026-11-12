/*
 * Back end for the pretend chip: forwards each finished command to a real
 * software TPM (swtpm) over its TCP "server" port, raw TPM 2.0 bytes in and
 * out. Start swtpm with tools/swtpm-host.sh.
 */
#include "swtpm_link.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int swtpm_connect(swtpm_link *l, int port)
{
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    l->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (l->fd < 0)
        return -1;
    if (connect(l->fd, (struct sockaddr *)&a, sizeof a)) {
        close(l->fd);
        l->fd = -1;
        return -1;
    }
    return 0;
}

void swtpm_close(swtpm_link *l)
{
    if (l->fd >= 0)
        close(l->fd);
    l->fd = -1;
}

static int read_all(int fd, uint8_t *p, size_t n)
{
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0)
            return -1;
        p += r;
        n -= (size_t)r;
    }
    return 0;
}

size_t swtpm_exec(void *ctx, const uint8_t *cmd, size_t len, uint8_t *rsp, size_t cap)
{
    swtpm_link *l = ctx;
    size_t size, off = 0;
    while (off < len) {
        ssize_t w = write(l->fd, cmd + off, len - off);
        if (w <= 0)
            return 0;
        off += (size_t)w;
    }
    if (cap < 10 || read_all(l->fd, rsp, 10))
        return 0;
    size = ((size_t)rsp[2] << 24) | ((size_t)rsp[3] << 16) | ((size_t)rsp[4] << 8) | rsp[5];
    if (size < 10 || size > cap || read_all(l->fd, rsp + 10, size - 10))
        return 0;
    return size;
}
