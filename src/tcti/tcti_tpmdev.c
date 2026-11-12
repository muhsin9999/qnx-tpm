/*
 * libtcti-tpmdev: a TPM Command Transmission Interface (TCTI) module that
 * sends TPM commands to a TPM character device (our /dev/tpm0).
 *
 * QNX's TPM access broker, tabrm, loads a TCTI module to reach the TPM
 * ("-t <file>" or "tcti_module_name" in tabrm.cfg). This is that module:
 * tabrm calls transmit()/receive(), we write()/read() /dev/tpm0.
 *
 * Configuration string (from tabrm's "tcti_mod_config"): NULL or "" for
 * /dev/tpm0, a device path, or JSON {"device":"/dev/tpm1"}.
 *
 * Interface: TCG TSS 2.0 TPM Command Transmission Interface (TCTI) API
 * specification; struct layout from <tss2/tss2_tcti.h>.
 */
#include <tss2/tss2_tcti.h>

#include "tpm_dcmd.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Optional call trace for debugging the module inside tabrm:
 * set TCTI_TPMDEV_TRACE=/path/file in tabrm's environment. */
static FILE *trace_fp;
static pthread_once_t trace_once = PTHREAD_ONCE_INIT;
static void trace_open(void)
{
    const char *p = getenv("TCTI_TPMDEV_TRACE");
    if (p && *p) {
        trace_fp = fopen(p, "a");
        if (trace_fp)
            setvbuf(trace_fp, NULL, _IOLBF, 0);
    }
}
static void trace(const char *fmt, ...)
{
    struct timespec ts;
    va_list ap;
    pthread_once(&trace_once, trace_open);
    if (!trace_fp)
        return;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(trace_fp, "%ld.%06ld t%d ", (long)ts.tv_sec, ts.tv_nsec / 1000, (int)pthread_self());
    va_start(ap, fmt);
    vfprintf(trace_fp, fmt, ap);
    va_end(ap);
    fputc('\n', trace_fp);
}

#define TCTI_TPMDEV_MAGIC 0x5154504D44455631ULL   /* "QTPMDEV1" */
#define RSP_MAX 4096
#define TCTI_RC(x) (TSS2_TCTI_RC_LAYER | (x))

enum tpmdev_state { ST_IDLE, ST_SENT, ST_HAVE_RESPONSE };

typedef struct tcti_tpmdev {
    TSS2_TCTI_CONTEXT_COMMON_V2 common;
    int fd;
    enum tpmdev_state state;
    uint8_t rsp[RSP_MAX];
    size_t rsp_len;
    unsigned reconnects;
    char path[128];
} tcti_tpmdev;

static tcti_tpmdev *ctx_of(TSS2_TCTI_CONTEXT *c)
{
    tcti_tpmdev *t = (tcti_tpmdev *)c;
    if (!t || t->common.v1.magic != TCTI_TPMDEV_MAGIC)
        return NULL;
    return t;
}

/* The driver is a normal process; a supervisor (SLM) restarts it if it
 * dies. When that happens our file descriptor is dead: we report the
 * command in flight as failed (never re-send it: it may have run, and
 * commands like PCR_Extend must not run twice) and reopen the device on
 * the next transmit. */
static void drop_connection(tcti_tpmdev *t, int err)
{
    trace("connection lost (%s), will reopen on next transmit", strerror(err));
    if (t->fd >= 0)
        close(t->fd);
    t->fd = -1;
    t->state = ST_IDLE;
}

static int reconnect(tcti_tpmdev *t)
{
    int i;
    for (i = 0; i < 300; i++) {          /* up to ~3 s for the driver to come back */
        t->fd = open(t->path, O_RDWR | O_CLOEXEC);
        if (t->fd >= 0) {
            t->reconnects++;
            trace("reopened %s after %d ms", t->path, i * 10);
            return 0;
        }
        if (errno != ENOENT && errno != EBUSY && errno != ENXIO)
            break;
        usleep(10000);
    }
    return -1;
}

static TSS2_RC tpmdev_transmit(TSS2_TCTI_CONTEXT *c, size_t size, const uint8_t *cmd)
{
    tcti_tpmdev *t = ctx_of(c);
    ssize_t n;

    if (!t)
        return TCTI_RC(TSS2_BASE_RC_BAD_CONTEXT);
    if (!cmd)
        return TCTI_RC(TSS2_BASE_RC_BAD_REFERENCE);
    if (t->state != ST_IDLE)
        return TCTI_RC(TSS2_BASE_RC_BAD_SEQUENCE);
    if (t->fd < 0 && reconnect(t))
        return TCTI_RC(TSS2_BASE_RC_IO_ERROR);
    do
        n = write(t->fd, cmd, size);
    while (n < 0 && errno == EINTR);
    if (n != (ssize_t)size) {
        if (n < 0)   /* driver gone or failed: reopen before the next command */
            drop_connection(t, errno);
        return TCTI_RC(TSS2_BASE_RC_IO_ERROR);
    }
    t->state = ST_SENT;
    trace("transmit cc=%#x size=%zu", (unsigned)((cmd[6] << 24) | (cmd[7] << 16) | (cmd[8] << 8) | cmd[9]), size);
    return TSS2_RC_SUCCESS;
}

/* Our driver runs the command inside write(), so by the time receive() is
 * called the response is already waiting: read it in one go. */
static TSS2_RC fetch(tcti_tpmdev *t)
{
    ssize_t n;
    do
        n = read(t->fd, t->rsp, sizeof t->rsp);
    while (n < 0 && errno == EINTR);
    if (n < 10) {
        if (n < 0)   /* driver gone or failed: reopen before the next command */
            drop_connection(t, errno);
        return TCTI_RC(n < 0 ? TSS2_BASE_RC_IO_ERROR : TSS2_BASE_RC_MALFORMED_RESPONSE);
    }
    t->rsp_len = (size_t)n;
    t->state = ST_HAVE_RESPONSE;
    return TSS2_RC_SUCCESS;
}

static TSS2_RC tpmdev_receive(TSS2_TCTI_CONTEXT *c, size_t *size, uint8_t *rsp, int32_t timeout)
{
    tcti_tpmdev *t = ctx_of(c);
    TSS2_RC rc;

    trace("receive size=%zu rsp=%s timeout=%d state=%d", size ? *size : 0, rsp ? "buf" : "NULL", (int)timeout,
          t ? (int)t->state : -1);
    if (!t)
        return TCTI_RC(TSS2_BASE_RC_BAD_CONTEXT);
    if (!size)
        return TCTI_RC(TSS2_BASE_RC_BAD_REFERENCE);
    if (t->state == ST_IDLE)
        return TCTI_RC(TSS2_BASE_RC_BAD_SEQUENCE);
    if (t->state == ST_SENT && (rc = fetch(t)) != TSS2_RC_SUCCESS) {
        t->state = ST_IDLE;
        return rc;
    }
    if (!rsp) {                       /* caller asks how big the response is */
        *size = t->rsp_len;
        return TSS2_RC_SUCCESS;
    }
    if (*size < t->rsp_len) {
        *size = t->rsp_len;
        return TCTI_RC(TSS2_BASE_RC_INSUFFICIENT_BUFFER);
    }
    memcpy(rsp, t->rsp, t->rsp_len);
    *size = t->rsp_len;
    t->state = ST_IDLE;
    return TSS2_RC_SUCCESS;
}

static void tpmdev_finalize(TSS2_TCTI_CONTEXT *c)
{
    tcti_tpmdev *t = ctx_of(c);
    trace("finalize");
    if (!t)
        return;
    if (t->fd >= 0)
        close(t->fd);
    t->fd = -1;
    t->common.v1.magic = 0;
}

static TSS2_RC tpmdev_cancel(TSS2_TCTI_CONTEXT *c)
{
    tcti_tpmdev *t = ctx_of(c);
    trace("cancel");
    if (!t)
        return TCTI_RC(TSS2_BASE_RC_BAD_CONTEXT);
    if (devctl(t->fd, DCMD_TPM_CANCEL, NULL, 0, NULL) != EOK)
        return TCTI_RC(TSS2_BASE_RC_IO_ERROR);
    return TSS2_RC_SUCCESS;
}

static TSS2_RC tpmdev_get_poll_handles(TSS2_TCTI_CONTEXT *c, TSS2_TCTI_POLL_HANDLE *h, size_t *num)
{
    tcti_tpmdev *t = ctx_of(c);
    trace("getPollHandles h=%s", h ? "buf" : "NULL");
    if (!t)
        return TCTI_RC(TSS2_BASE_RC_BAD_CONTEXT);
    if (!num)
        return TCTI_RC(TSS2_BASE_RC_BAD_REFERENCE);
    if (h) {
        if (*num < 1)
            return TCTI_RC(TSS2_BASE_RC_INSUFFICIENT_CONTEXT);
        h[0].fd = t->fd;
        h[0].events = POLLIN | POLLOUT;
        h[0].revents = 0;
    }
    *num = 1;
    return TSS2_RC_SUCCESS;
}

/* The driver owns one locality, chosen when it starts (tpm-tis -l). */
static TSS2_RC tpmdev_set_locality(TSS2_TCTI_CONTEXT *c, uint8_t locality)
{
    tcti_tpmdev *t = ctx_of(c);
    tpm_drv_info info;
    trace("setLocality %u", locality);
    if (!t)
        return TCTI_RC(TSS2_BASE_RC_BAD_CONTEXT);
    if (devctl(t->fd, DCMD_TPM_GET_INFO, &info, sizeof info, NULL) != EOK)
        return TCTI_RC(TSS2_BASE_RC_IO_ERROR);
    return locality == info.locality ? TSS2_RC_SUCCESS : TCTI_RC(TSS2_BASE_RC_NOT_SUPPORTED);
}

static TSS2_RC tpmdev_make_sticky(TSS2_TCTI_CONTEXT *c, TPM2_HANDLE *handle, uint8_t sticky)
{
    (void)c; (void)handle;
    trace("makeSticky %u", sticky);
    return TCTI_RC(TSS2_BASE_RC_NOT_IMPLEMENTED);   /* a resource-manager feature */
}

static void parse_config(const char *conf, char *path, size_t cap)
{
    const char *p, *q;
    if (!conf || !*conf) {
        strncpy(path, "/dev/tpm0", cap - 1);
        return;
    }
    if (conf[0] != '{') {
        strncpy(path, conf, cap - 1);
        return;
    }
    /* minimal JSON: {"device":"/dev/tpm0"} */
    p = strstr(conf, "\"device\"");
    if (p && (p = strchr(p + 8, '"')) && (q = strchr(p + 1, '"')) && (size_t)(q - p - 1) < cap) {
        memcpy(path, p + 1, (size_t)(q - p - 1));
        path[q - p - 1] = '\0';
        return;
    }
    strncpy(path, "/dev/tpm0", cap - 1);
}

TSS2_RC Tss2_Tcti_Tpmdev_Init(TSS2_TCTI_CONTEXT *c, size_t *size, const char *conf)
{
    tcti_tpmdev *t = (tcti_tpmdev *)c;

    if (!size)
        return TCTI_RC(TSS2_BASE_RC_BAD_VALUE);
    if (!c) {                         /* caller asks how much memory we need */
        *size = sizeof *t;
        return TSS2_RC_SUCCESS;
    }
    if (*size < sizeof *t)
        return TCTI_RC(TSS2_BASE_RC_INSUFFICIENT_BUFFER);

    trace("init conf=%s", conf ? conf : "(null)");
    memset(t, 0, sizeof *t);
    parse_config(conf, t->path, sizeof t->path);
    t->fd = open(t->path, O_RDWR | O_CLOEXEC);
    if (t->fd < 0)
        return TCTI_RC(TSS2_BASE_RC_IO_ERROR);

    t->common.v1.magic = TCTI_TPMDEV_MAGIC;
    t->common.v1.version = 2;
    t->common.v1.transmit = tpmdev_transmit;
    t->common.v1.receive = tpmdev_receive;
    t->common.v1.finalize = tpmdev_finalize;
    t->common.v1.cancel = tpmdev_cancel;
    t->common.v1.getPollHandles = tpmdev_get_poll_handles;
    t->common.v1.setLocality = tpmdev_set_locality;
    t->common.makeSticky = tpmdev_make_sticky;
    t->state = ST_IDLE;
    return TSS2_RC_SUCCESS;
}

static const TSS2_TCTI_INFO tpmdev_info = {
    .version = 2,
    .name = "tcti-tpmdev",
    .description = "TCTI for a TPM character device (/dev/tpm0 from tpm-tis on QNX).",
    .config_help = "Device path (default /dev/tpm0), or JSON {\"device\":\"/dev/tpm0\"}.",
    .init = Tss2_Tcti_Tpmdev_Init,
};

const TSS2_TCTI_INFO *Tss2_Tcti_Info(void)
{
    return &tpmdev_info;
}
