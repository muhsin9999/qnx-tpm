/*
 * tpm-tis: QNX resource manager for a TPM 2.0 with the FIFO (TIS) interface.
 *
 * It maps the TPM's registers, takes a locality, and publishes /dev/tpm0
 * with the same contract as /dev/tpm0 on other systems:
 *   write() one complete TPM command  -> the driver runs it on the chip
 *   read()                            -> the response to that command
 * Only one program may have it open for writing at a time (on QNX that is
 * normally tabrm, which shares the TPM between many clients through
 * /dev/tpmrm0). Read-only opens are allowed for devctl():
 *   DCMD_TPM_GET_INFO  chip identity and driver counters
 *   DCMD_TPM_CANCEL    abort the command currently running
 *
 * Priority: by default the driver works at the priority of the program that
 * sent the command (QNX message passing carries the client's priority to the
 * server thread that receives it). So a low-priority app's TPM traffic,
 * including the driver's polling of the chip, runs at that low priority and
 * cannot delay higher-priority work. -P PRIO switches this off and runs the
 * driver at one fixed priority, the way many drivers are written, so the two
 * designs can be compared (tools/tpm_rtcheck.c).
 *
 * The driver is a normal process: if it dies, the TPM's users get an
 * error, not a crashed system, and a supervisor (SLM) can restart it.
 */
#define THREAD_POOL_PARAM_T dispatch_context_t

#include "tis.h"
#include "tis_regs.h"
#include "hw_mmio.h"
#include "tpm_dcmd.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/dispatch.h>
#include <sys/iofunc.h>
#include <sys/neutrino.h>
#include <sys/procmgr.h>
#include <sys/stat.h>

#define BUF_SIZE 4096

static struct {
    tis_dev tis;
    hw_mmio hw;
    pthread_mutex_t chip;         /* one command on the chip at a time  */
    pthread_mutex_t state;        /* the fields below                    */
    iofunc_ocb_t *rsp_owner;      /* whose response is in rsp            */
    uint8_t cmd[BUF_SIZE];
    uint8_t rsp[BUF_SIZE];
    size_t rsp_len, rsp_off;
    int busy;
    uint64_t busy_total, busy_max, last;
    int verbose;
} g = { .chip = PTHREAD_MUTEX_INITIALIZER, .state = PTHREAD_MUTEX_INITIALIZER };

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t io_funcs;
static iofunc_attr_t attr;

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static int tis_to_errno(int rc)
{
    switch (rc) {
    case TIS_E_NODEV:    return ENODEV;
    case TIS_E_TIMEOUT:  return ETIMEDOUT;
    case TIS_E_SIZE:     return EMSGSIZE;
    case TIS_E_LOCALITY: return EBUSY;
    default:             return EIO;
    }
}

/* ---- connect / close ---------------------------------------------------- */

static int tpm_open(resmgr_context_t *ctp, io_open_t *msg, RESMGR_HANDLE_T *handle, void *extra)
{
    int st;

    iofunc_attr_lock(&attr);
    if ((msg->connect.ioflag & _IO_FLAG_WR) && attr.wcount > 0)
        st = EBUSY;     /* one owner at a time; share it through tabrm */
    else
        st = iofunc_open_default(ctp, msg, handle, extra);
    iofunc_attr_unlock(&attr);
    return st;
}

static int tpm_close(resmgr_context_t *ctp, void *reserved, RESMGR_OCB_T *ocb)
{
    int st;
    pthread_mutex_lock(&g.state);
    if (g.rsp_owner == ocb) {
        g.rsp_owner = NULL;
        g.rsp_len = g.rsp_off = 0;
    }
    pthread_mutex_unlock(&g.state);
    iofunc_attr_lock(&attr);
    st = iofunc_close_ocb_default(ctp, reserved, ocb);
    iofunc_attr_unlock(&attr);
    return st;
}

/* ---- write: run one command -------------------------------------------- */

static int tpm_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    size_t n, rlen = 0;
    uint64_t t0, dt;
    int st, rc;

    if ((st = iofunc_write_verify(ctp, msg, ocb, NULL)) != EOK)
        return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    n = (size_t)_IO_WRITE_GET_NBYTES(msg);
    if (n < TPM2_HEADER_SIZE || n > BUF_SIZE)
        return EMSGSIZE;

    pthread_mutex_lock(&g.chip);
    if (resmgr_msgget(ctp, g.cmd, n, sizeof msg->i) != (ssize_t)n) {
        pthread_mutex_unlock(&g.chip);
        return EFAULT;
    }
    if (tis_be32(g.cmd + 2) != n) {          /* one write = one whole command */
        pthread_mutex_unlock(&g.chip);
        return EINVAL;
    }
    pthread_mutex_lock(&g.state);
    g.busy = 1;
    pthread_mutex_unlock(&g.state);

    t0 = now_us();
    rc = tis_transact(&g.tis, g.cmd, n, g.rsp, sizeof g.rsp, &rlen);
    dt = now_us() - t0;

    pthread_mutex_lock(&g.state);
    g.busy = 0;
    g.last = dt;
    g.busy_total += dt;
    if (dt > g.busy_max)
        g.busy_max = dt;
    if (rc == TIS_OK) {
        g.rsp_len = rlen;
        g.rsp_off = 0;
        g.rsp_owner = ocb;
    } else {
        g.rsp_len = g.rsp_off = 0;
        g.rsp_owner = NULL;
    }
    pthread_mutex_unlock(&g.state);
    pthread_mutex_unlock(&g.chip);

    if (g.verbose)
        fprintf(stderr, "tpm-tis: cc %#x, %zu -> %zu bytes, %llu us%s%s\n",
                (unsigned)tis_be32(g.cmd + 6), n, rlen, (unsigned long long)dt,
                rc ? ", error: " : "", rc ? tis_strerror(rc) : "");
    if (rc != TIS_OK)
        return tis_to_errno(rc);
    _IO_SET_WRITE_NBYTES(ctp, n);
    return EOK;
}

/* ---- read: hand back the response -------------------------------------- */

static int tpm_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    size_t want, n = 0;
    int st;

    if ((st = iofunc_read_verify(ctp, msg, ocb, NULL)) != EOK)
        return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;
    want = (size_t)_IO_READ_GET_NBYTES(msg);

    pthread_mutex_lock(&g.state);
    if (g.rsp_owner == ocb && g.rsp_off < g.rsp_len) {
        n = g.rsp_len - g.rsp_off;
        if (n > want)
            n = want;
        /* Reply straight from our buffer, then forget the response once it
         * has all been read. */
        MsgReply(ctp->rcvid, (long)n, g.rsp + g.rsp_off, n);
        g.rsp_off += n;
        if (g.rsp_off >= g.rsp_len) {
            g.rsp_len = g.rsp_off = 0;
            g.rsp_owner = NULL;
        }
        pthread_mutex_unlock(&g.state);
        return _RESMGR_NOREPLY;
    }
    pthread_mutex_unlock(&g.state);
    _IO_SET_READ_NBYTES(ctp, 0);   /* nothing waiting: end of file */
    return EOK;
}

/* ---- devctl ------------------------------------------------------------- */

static int tpm_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int st;

    switch (msg->i.dcmd) {
    case DCMD_TPM_GET_INFO: {
        tpm_drv_info *info = _DEVCTL_DATA(msg->o);
        memset(&msg->o, 0, sizeof msg->o);
        memset(info, 0, sizeof *info);
        pthread_mutex_lock(&g.state);
        info->did_vid = g.tis.did_vid;
        info->rid = g.tis.rid;
        info->locality = (uint8_t)g.tis.locality;
        info->iftype = g.tis.iftype;
        info->phys = g.hw.phys;
        info->commands = g.tis.stats.commands;
        info->errors = g.tis.stats.errors;
        info->timeouts = g.tis.stats.timeouts;
        info->retries = g.tis.stats.retries;
        info->cancels = g.tis.stats.cancels;
        info->busy_us_total = g.busy_total;
        info->busy_us_max = (uint32_t)g.busy_max;
        info->last_us = (uint32_t)g.last;
        pthread_mutex_unlock(&g.state);
        msg->o.nbytes = sizeof *info;
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + sizeof *info);
    }
    case DCMD_TPM_CANCEL:
        /* Deliberately not under the chip lock: the command it cancels is
         * holding that lock. Setting commandCancel is a single register
         * write the spec allows while the TPM is executing. */
        pthread_mutex_lock(&g.state);
        st = g.busy ? tis_cancel(&g.tis) : TIS_OK;
        pthread_mutex_unlock(&g.state);
        memset(&msg->o, 0, sizeof msg->o);
        return st == TIS_OK ? _RESMGR_PTR(ctp, &msg->o, sizeof msg->o) : EIO;
    default:
        iofunc_attr_lock(&attr);
        st = iofunc_devctl_default(ctp, msg, ocb);
        iofunc_attr_unlock(&attr);
        return st == _RESMGR_DEFAULT ? ENOTTY : st;
    }
}

/* ---- bring-up ----------------------------------------------------------- */

/* No firmware runs on a QEMU -kernel boot (or on many embedded boards), so
 * the TPM may never have received TPM2_Startup. Ask it something harmless;
 * if it answers TPM_RC_INITIALIZE, start it. */
static int ensure_started(void)
{
    static const uint8_t get_random[12] = { 0x80, 0x01, 0, 0, 0, 12, 0, 0, 0x01, 0x7B, 0, 8 };
    static const uint8_t startup[12] = { 0x80, 0x01, 0, 0, 0, 12, 0, 0, 0x01, 0x44, 0, 0 };
    uint8_t rsp[64];
    size_t rlen;
    uint32_t code;
    int rc = tis_transact(&g.tis, get_random, sizeof get_random, rsp, sizeof rsp, &rlen);
    if (rc)
        return rc;
    code = tis_be32(rsp + 6);
    if (code != 0x100)   /* TPM_RC_INITIALIZE */
        return TIS_OK;
    fprintf(stderr, "tpm-tis: TPM not started yet, sending TPM2_Startup(CLEAR)\n");
    if ((rc = tis_transact(&g.tis, startup, sizeof startup, rsp, sizeof rsp, &rlen)))
        return rc;
    code = tis_be32(rsp + 6);
    if (code != 0) {
        fprintf(stderr, "tpm-tis: TPM2_Startup returned %#x\n", (unsigned)code);
        return TIS_E_PROTO;
    }
    return TIS_OK;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s [-a addr] [-l locality] [-d path] [-S] [-U uid:gid] [-P prio] [-f] [-v]\n"
        "  -a addr      register base address (default 0x%x)\n"
        "  -l locality  0-4 (default 0)\n"
        "  -d path      device name (default /dev/tpm0)\n"
        "  -S           send TPM2_Startup if the TPM has not been started\n"
        "  -U uid:gid   run as this user and group once set up\n"
        "  -P prio      fixed priority, no priority inheritance (for comparison only)\n"
        "  -f           stay in the foreground\n"
        "  -v           log every command to stderr\n",
        prog, TIS_MMIO_BASE);
}

int main(int argc, char **argv)
{
    const char *path = "/dev/tpm0", *drop = NULL;
    uint64_t phys = TIS_MMIO_BASE;
    unsigned locality = 0;
    int opt, rc, startup = 0, foreground = 0, fixed_prio = 0;
    dispatch_t *dpp;
    resmgr_attr_t rattr;
    thread_pool_attr_t tattr;
    thread_pool_t *tpp;

    while ((opt = getopt(argc, argv, "a:l:d:SU:P:fv")) != -1) {
        switch (opt) {
        case 'a': phys = strtoull(optarg, NULL, 0); break;
        case 'l': locality = (unsigned)atoi(optarg); break;
        case 'd': path = optarg; break;
        case 'S': startup = 1; break;
        case 'U': drop = optarg; break;
        case 'P': fixed_prio = atoi(optarg); break;
        case 'f': foreground = 1; break;
        case 'v': g.verbose = 1; break;
        default: usage(argv[0]); return 1;
        }
    }

    if ((rc = hw_mmio_map(&g.hw, phys))) {
        fprintf(stderr, "tpm-tis: cannot map registers at %#llx: %s\n",
                (unsigned long long)phys, strerror(rc));
        return 1;
    }
    if ((rc = tis_init(&g.tis, &hw_mmio_ops, &g.hw, locality))) {
        fprintf(stderr, "tpm-tis: no usable TPM at %#llx: %s\n",
                (unsigned long long)phys, tis_strerror(rc));
        return 1;
    }
    fprintf(stderr, "tpm-tis: TPM 2.0 at %#llx, vendor %04x device %04x rev %u, %s, locality %u\n",
            (unsigned long long)phys, g.tis.did_vid & 0xFFFF, g.tis.did_vid >> 16, g.tis.rid,
            g.tis.iftype == TIS_IFTYPE_FIFO_PTP ? "FIFO" : "TIS 1.3", locality);
    if (startup && (rc = ensure_started())) {
        fprintf(stderr, "tpm-tis: startup failed: %s\n", tis_strerror(rc));
        return 1;
    }

    int chid = -1;
    if (fixed_prio > 0) {
        /* Comparison mode: receiving threads keep their own priority
         * instead of taking the sender's. */
        chid = ChannelCreate(_NTO_CHF_DISCONNECT | _NTO_CHF_UNBLOCK | _NTO_CHF_FIXED_PRIORITY);
        if (chid == -1) { perror("tpm-tis: ChannelCreate"); return 1; }
    }
    if ((dpp = dispatch_create_channel(chid, DISPATCH_FLAG_NOLOCK)) == NULL) {
        perror("tpm-tis: dispatch_create");
        return 1;
    }
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max = 1;
    rattr.msg_max_size = sizeof(io_write_t) + BUF_SIZE;
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs, _RESMGR_IO_NFUNCS, &io_funcs);
    connect_funcs.open = tpm_open;
    io_funcs.read = tpm_read;
    io_funcs.write = tpm_write;
    io_funcs.devctl = tpm_devctl;
    io_funcs.close_ocb = tpm_close;
    /* We do our own locking, so a cancel can get in while a command runs. */
    io_funcs.lock_ocb = NULL;
    io_funcs.unlock_ocb = NULL;
    iofunc_attr_init(&attr, S_IFCHR | 0660, NULL, NULL);

    if (resmgr_attach(dpp, &rattr, path, _FTYPE_ANY, 0, &connect_funcs, &io_funcs, &attr) == -1) {
        perror("tpm-tis: resmgr_attach");
        return 1;
    }

    if (drop) {
        /* Everything privileged is done (registers mapped, name registered). */
        unsigned uid = 0, gid = 0;
        if (sscanf(drop, "%u:%u", &uid, &gid) != 2 || setgid(gid) || setuid(uid)) {
            fprintf(stderr, "tpm-tis: cannot switch to %s\n", drop);
            return 1;
        }
        attr.uid = uid;
        attr.gid = gid;
    }
    if (!foreground && procmgr_daemon(EXIT_SUCCESS, PROCMGR_DAEMON_NOCLOSE | PROCMGR_DAEMON_NODEVNULL) == -1) {
        perror("tpm-tis: procmgr_daemon");
        return 1;
    }
    fprintf(stderr, "tpm-tis: serving %s\n", path);

    memset(&tattr, 0, sizeof tattr);
    static pthread_attr_t pattr;
    if (fixed_prio > 0) {
        struct sched_param sp = { .sched_priority = fixed_prio };
        pthread_attr_init(&pattr);
        pthread_attr_setinheritsched(&pattr, PTHREAD_EXPLICIT_SCHED);
        pthread_attr_setschedpolicy(&pattr, SCHED_FIFO);
        pthread_attr_setschedparam(&pattr, &sp);
        tattr.attr = &pattr;
        pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
        fprintf(stderr, "tpm-tis: fixed priority %d, no priority inheritance\n", fixed_prio);
    }
    tattr.handle = dpp;
    tattr.context_alloc = dispatch_context_alloc;
    tattr.block_func = dispatch_block;
    tattr.unblock_func = dispatch_unblock;
    tattr.handler_func = dispatch_handler;
    tattr.context_free = dispatch_context_free;
    tattr.lo_water = 2;   /* one thread may sit in a long command; keep one free for cancel/info */
    tattr.hi_water = 4;
    tattr.increment = 1;
    tattr.maximum = 4;
    /* POOL_FLAG_EXIT_SELF: this thread joins the pool for good. */
    if ((tpp = thread_pool_create(&tattr, POOL_FLAG_EXIT_SELF)) == NULL) {
        perror("tpm-tis: thread_pool_create");
        return 1;
    }
    thread_pool_start(tpp);
    return 0;
}
