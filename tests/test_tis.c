/*
 * Protocol and fault tests for the TIS core against the pretend chip, with
 * a scripted back end (no swtpm needed). Uses a fake clock, so timeouts
 * of seconds are checked in microseconds of real time.
 */
#include "tis.h"
#include "tis_regs.h"
#include "sim/tis_sim.h"
#include "tpm2_cmd.h"

#include <stdio.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* Scripted TPM: GetRandom returns 0,1,2,...; anything else gets success
 * with the command body echoed back (lets us test long responses). */
static size_t stub_exec(void *ctx, const uint8_t *cmd, size_t len, uint8_t *rsp, size_t cap)
{
    (void)ctx;
    if (get32(cmd + 6) == TPM2_CC_GET_RANDOM) {
        uint16_t n = get16(cmd + 10), i;
        size_t total = 10 + 2 + n;
        if (total > cap) return 0;
        put16(rsp, TPM2_ST_NO_SESSIONS); put32(rsp + 2, (uint32_t)total); put32(rsp + 6, 0);
        put16(rsp + 10, n);
        for (i = 0; i < n; i++) rsp[12 + i] = (uint8_t)i;
        return total;
    }
    if (len > cap) return 0;
    memcpy(rsp, cmd, len);
    put32(rsp + 6, 0);
    return len;
}

static void setup(tis_sim *s, tis_dev *d)
{
    sim_init(s, stub_exec, NULL);
    CHECK(tis_init(d, &sim_ops, s, 0) == TIS_OK, "init");
}

static void test_probe(void)
{
    tis_sim s; tis_dev d;
    setup(&s, &d);
    CHECK(d.did_vid == 0x00011AF4u, "did_vid %08x", d.did_vid);
    CHECK(d.iftype == TIS_IFTYPE_FIFO_PTP, "iftype %u", d.iftype);
    CHECK(d.has_locality, "locality taken during init");
}

static void test_bursts(void)
{
    static const uint32_t bursts[] = { 1, 2, 3, 7, 8, 32, 64, 4096 };
    size_t i;
    for (i = 0; i < sizeof bursts / sizeof bursts[0]; i++) {
        tis_sim s; tis_dev d;
        uint8_t cmd[64], rsp[1024];
        size_t clen, rlen = 0;
        int rc, k, ok = 1;
        setup(&s, &d);
        s.burst = bursts[i];
        clen = cmd_get_random(cmd, 200);
        rc = tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen);
        CHECK(rc == TIS_OK, "burst %u: %s", bursts[i], tis_strerror(rc));
        CHECK(rlen == 212, "burst %u: rsp len %zu", bursts[i], rlen);
        for (k = 0; k < 200; k++) ok &= rsp[12 + k] == (uint8_t)k;
        CHECK(ok, "burst %u: payload intact", bursts[i]);
        CHECK(s.max_write <= bursts[i], "burst %u: wrote %u bytes at once", bursts[i], s.max_write);
        CHECK(s.state == SIM_READY, "burst %u: buffer released (state %d)", bursts[i], s.state);
    }
}

static void test_many(void)
{
    tis_sim s; tis_dev d;
    uint8_t cmd[64], rsp[256];
    size_t clen, rlen;
    int i, bad = 0;
    setup(&s, &d);
    clen = cmd_get_random(cmd, 32);
    for (i = 0; i < 1000; i++) {
        s.burst = 1 + (unsigned)(i % 40);
        if (tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen) != TIS_OK || rlen != 44)
            bad++;
    }
    CHECK(bad == 0, "1000 commands, %d failed", bad);
    CHECK(d.stats.commands == 1000 && s.go_count == 1000, "counted %llu/%u",
          (unsigned long long)d.stats.commands, s.go_count);
}

static void test_bad_command_size(void)
{
    tis_sim s; tis_dev d;
    uint8_t cmd[64], rsp[64];
    size_t clen, rlen;
    setup(&s, &d);
    clen = cmd_get_random(cmd, 8);
    CHECK(tis_transact(&d, cmd, clen - 1, rsp, sizeof rsp, &rlen) == TIS_E_SIZE, "header size mismatch refused");
    CHECK(tis_transact(&d, cmd, 5, rsp, sizeof rsp, &rlen) == TIS_E_SIZE, "short command refused");
    CHECK(s.go_count == 0, "nothing reached the chip");
}

static void test_no_device(void)
{
    tis_sim s; tis_dev d;
    sim_init(&s, stub_exec, NULL);
    s.f.no_device = 1;
    CHECK(tis_init(&d, &sim_ops, &s, 0) == TIS_E_NODEV, "no device detected");
}

static void test_crb_and_tpm12(void)
{
    tis_sim s; tis_dev d;
    sim_init(&s, stub_exec, NULL);
    s.f.crb = 1;
    CHECK(tis_init(&d, &sim_ops, &s, 0) == TIS_E_IFTYPE, "CRB refused");
    sim_init(&s, stub_exec, NULL);
    s.f.tpm12 = 1;
    CHECK(tis_init(&d, &sim_ops, &s, 0) == TIS_E_IFTYPE, "TPM 1.2 refused");
}

static void test_locality_denied(void)
{
    tis_sim s; tis_dev d;
    uint64_t t0;
    sim_init(&s, stub_exec, NULL);
    s.f.deny_locality = 1;
    t0 = s.now;
    CHECK(tis_init(&d, &sim_ops, &s, 0) == TIS_E_LOCALITY, "locality denied");
    CHECK(s.now - t0 >= 750000 && s.now - t0 < 800000, "gave up after timeout A (%llu us)",
          (unsigned long long)(s.now - t0));
}

static void test_other_locality(void)
{
    tis_sim s; tis_dev d;
    uint8_t cmd[64], rsp[64];
    size_t clen, rlen;
    sim_init(&s, stub_exec, NULL);
    CHECK(tis_init(&d, &sim_ops, &s, 2) == TIS_OK, "locality 2");
    CHECK(s.active == 2, "chip shows locality 2 active");
    clen = cmd_get_random(cmd, 8);
    CHECK(tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen) == TIS_OK, "command at locality 2");
    CHECK(tis_release_locality(&d) == TIS_OK && s.active == -1, "released");
}

static void test_never_completes_then_recovers(void)
{
    tis_sim s; tis_dev d;
    uint8_t cmd[64], rsp[64];
    size_t clen, rlen;
    uint64_t t0;
    int rc;
    setup(&s, &d);
    d.t.cmd_ms = 5000;
    s.f.never_complete = 1;
    clen = cmd_get_random(cmd, 8);
    t0 = s.now;
    rc = tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen);
    CHECK(rc == TIS_E_TIMEOUT, "hung command times out (%s)", tis_strerror(rc));
    CHECK(s.now - t0 >= 5000000, "waited the full command timeout");
    CHECK(d.stats.timeouts == 1 && d.stats.errors == 1, "counted");
    /* The chip un-hangs; the next command must work. */
    s.f.never_complete = 0;
    s.state = SIM_COMPLETION;
    rc = tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen);
    CHECK(rc == TIS_OK && rlen == 20, "next command works after a timeout (%s)", tis_strerror(rc));
}

static void test_burst_zero(void)
{
    tis_sim s; tis_dev d;
    uint8_t cmd[64], rsp[64];
    size_t clen, rlen;
    setup(&s, &d);
    s.f.burst_zero = 1;
    clen = cmd_get_random(cmd, 8);
    CHECK(tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen) == TIS_E_TIMEOUT, "burstCount stuck at 0 times out");
}

static void test_corrupt_size_retry(void)
{
    tis_sim s; tis_dev d;
    uint8_t cmd[64], rsp[256];
    size_t clen, rlen = 0;
    int rc;
    setup(&s, &d);
    s.f.corrupt_size_once = 1;
    clen = cmd_get_random(cmd, 16);
    rc = tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen);
    CHECK(rc == TIS_OK, "garbled size recovered by responseRetry (%s)", tis_strerror(rc));
    CHECK(rlen == 28 && rsp[12 + 15] == 15, "right response after retry");
    CHECK(d.stats.retries == 1 && s.retry_count == 1, "one retry (%llu, %u)",
          (unsigned long long)d.stats.retries, s.retry_count);
}

static void test_extra_byte(void)
{
    tis_sim s; tis_dev d;
    uint8_t cmd[64], rsp[256];
    size_t clen, rlen;
    int rc;
    setup(&s, &d);
    s.f.extra_byte = 1;
    clen = cmd_get_random(cmd, 16);
    rc = tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen);
    CHECK(rc == TIS_E_PROTO, "trailing byte is a protocol error (%s)", tis_strerror(rc));
    CHECK(d.stats.retries == 1, "retried once before giving up");
    CHECK(s.state == SIM_READY, "chip returned to ready");
}

static void test_expect_stuck(void)
{
    tis_sim s; tis_dev d;
    uint8_t cmd[64], rsp[64];
    size_t clen, rlen;
    setup(&s, &d);
    s.f.expect_stuck = 1;
    clen = cmd_get_random(cmd, 8);
    CHECK(tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen) == TIS_E_PROTO, "expect never clearing is caught");
    CHECK(s.go_count == 0, "command was not started");
}

static void test_response_too_big(void)
{
    tis_sim s; tis_dev d;
    uint8_t cmd[64], rsp[64];
    size_t clen, rlen;
    setup(&s, &d);
    clen = cmd_get_random(cmd, 100);
    CHECK(tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen) == TIS_E_SIZE, "response bigger than buffer refused");
    CHECK(s.state == SIM_READY, "chip returned to ready");
    clen = cmd_get_random(cmd, 8);
    CHECK(tis_transact(&d, cmd, clen, rsp, sizeof rsp, &rlen) == TIS_OK, "next command fine");
}

static void test_cancel(void)
{
    tis_sim s; tis_dev d;
    uint8_t cmd[64], rsp[64];
    size_t clen, rlen;
    setup(&s, &d);
    s.f.never_complete = 1;
    clen = cmd_get_random(cmd, 8);
    CHECK(tis_send(&d, cmd, clen) == TIS_OK, "sent");
    CHECK(tis_cancel(&d) == TIS_OK, "cancel written");
    CHECK(tis_recv(&d, rsp, sizeof rsp, &rlen) == TIS_OK, "got the cancelled response");
    CHECK(rlen == 10 && get32(rsp + 6) == 0x909, "TPM_RC_CANCELED (%08x)", get32(rsp + 6));
    CHECK(s.cancel_count == 1, "chip saw one cancel");
}

int main(void)
{
    test_probe();
    test_bursts();
    test_many();
    test_bad_command_size();
    test_no_device();
    test_crb_and_tpm12();
    test_locality_denied();
    test_other_locality();
    test_never_completes_then_recovers();
    test_burst_zero();
    test_corrupt_size_retry();
    test_extra_byte();
    test_expect_stuck();
    test_response_too_big();
    test_cancel();
    printf("test_tis: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}
