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
#include <string.h>
#include <unistd.h>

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
    char path[128];
} tcti_tpmdev;

static tcti_tpmdev *ctx_of(TSS2_TCTI_CONTEXT *c)
{
    tcti_tpmdev *t = (tcti_tpmdev *)c;
    if (!t || t->common.v1.magic != TCTI_TPMDEV_MAGIC)
        return NULL;
    return t;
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
    do
        n = write(t->fd, cmd, size);
    while (n < 0 && errno == EINTR);
    if (n != (ssize_t)size)
        return TCTI_RC(TSS2_BASE_RC_IO_ERROR);
    t->state = ST_SENT;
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
    if (n < 10)
        return TCTI_RC(n < 0 ? TSS2_BASE_RC_IO_ERROR : TSS2_BASE_RC_MALFORMED_RESPONSE);
    t->rsp_len = (size_t)n;
    t->state = ST_HAVE_RESPONSE;
    return TSS2_RC_SUCCESS;
}

static TSS2_RC tpmdev_receive(TSS2_TCTI_CONTEXT *c, size_t *size, uint8_t *rsp, int32_t timeout)
{
    tcti_tpmdev *t = ctx_of(c);
    TSS2_RC rc;

    (void)timeout;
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
    if (!t)
        return TCTI_RC(TSS2_BASE_RC_BAD_CONTEXT);
    if (devctl(t->fd, DCMD_TPM_CANCEL, NULL, 0, NULL) != EOK)
        return TCTI_RC(TSS2_BASE_RC_IO_ERROR);
    return TSS2_RC_SUCCESS;
}

static TSS2_RC tpmdev_get_poll_handles(TSS2_TCTI_CONTEXT *c, TSS2_TCTI_POLL_HANDLE *h, size_t *num)
{
    tcti_tpmdev *t = ctx_of(c);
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
    if (!t)
        return TCTI_RC(TSS2_BASE_RC_BAD_CONTEXT);
    if (devctl(t->fd, DCMD_TPM_GET_INFO, &info, sizeof info, NULL) != EOK)
        return TCTI_RC(TSS2_BASE_RC_IO_ERROR);
    return locality == info.locality ? TSS2_RC_SUCCESS : TCTI_RC(TSS2_BASE_RC_NOT_SUPPORTED);
}

static TSS2_RC tpmdev_make_sticky(TSS2_TCTI_CONTEXT *c, TPM2_HANDLE *handle, uint8_t sticky)
{
    (void)c; (void)handle; (void)sticky;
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
