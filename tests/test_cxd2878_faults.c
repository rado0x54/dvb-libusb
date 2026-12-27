/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Fault-injection test for chips/cxd2878 — no hardware.
 *
 * Runs the driver against a mock i2c_adapter that models the demod's
 * four banked register ports, the CPU mailbox, the repeater-gated
 * tuner, and can fail the Nth transfer. Proves:
 *
 *   (a) read_status returns an error and reports no lock whenever any
 *       of its transfers fails;
 *   (b) a failing transfer during init (tuner or demod) fails init,
 *       leaves the repeater closed, and the next init runs the full
 *       sequence again and succeeds; likewise a failed tune makes the
 *       next tune re-initialise;
 *   (c) a failed attach leaves nothing behind, and attach / init /
 *       tune / release can be repeated without growing the heap;
 *   (d) a failed RSSI measurement puts the tuner back to idle;
 *   (e) out-of-range frequencies are rejected without touching the bus,
 *       the bandwidth is always 6 MHz, mailbox failures are errors and
 *       the SNR registers are read little-endian.
 */

#include <linuxdvbkpi/linuxdvbkpi.h>
#include <linux/i2c.h>
#include <media/dvb_frontend.h>

#include "cxd2878/cxd2878.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "heap_stats.h"

/* ---- Mock -------------------------------------------------------- */

#define DEMOD_ADDR 0x6c
#define TUNER_ADDR 0x60

enum { P_T, P_X, P_R, P_M, P_TUNER, P_NUM };

struct mock {
    struct i2c_adapter adap;
    u8   bank[P_NUM];
    u8   regs[P_NUM][256][256];   /* [port][bank][reg]; tuner uses bank 0 */
    bool repeater;
    int  count;          /* transfers so far */
    int  fail_at;        /* 1-based transfer number to fail, 0 = never */
    int  failed_port;    /* port of the failed transfer */
    u8   failed_reg;
    u8   failed_val;
    u8   mbox_status;    /* mailbox answer, 0 = success (0x30) */
};

static struct mock *M;

static int port_of(u16 addr) {
    switch (addr) {
    case DEMOD_ADDR:        return P_T;
    case DEMOD_ADDR + 2:    return P_X;
    case DEMOD_ADDR - 0x20: return P_R;
    case DEMOD_ADDR - 0x54: return P_M;
    case TUNER_ADDR:        return P_TUNER;
    }
    return -1;
}

static void mock_reset(struct mock *m) {
    memset(m->regs, 0, sizeof(m->regs));
    memset(m->bank, 0, sizeof(m->bank));
    m->repeater = false;
    m->count = 0;
    m->fail_at = 0;
    m->failed_port = -1;
    m->mbox_status = 0;
    /* Chip ID 0x396. */
    m->regs[P_X][0][0xfb] = 0x03;
    m->regs[P_X][0][0xfd] = 0x96;
    /* Tuner: 2871A, power-on OK, trim readback. */
    m->regs[P_TUNER][0][0x7f] = 0xe0;
    m->regs[P_TUNER][0][0x1a] = 0x00;
    m->regs[P_TUNER][0][0x19] = 0xf1;
    /* ATSC monitors: AGC, VQ and TS locked; SNR value; TS output path. */
    m->regs[P_M][0x09][0x62] = 0x51;
    m->regs[P_M][0x0d][0x86] = 0x01;
    m->regs[P_M][0x0f][0x11] = 0x01;
    m->regs[P_M][0x0d][0x70] = 0x00;
    m->regs[P_M][0x0d][0x71] = 0x88;
    m->regs[P_M][0x0d][0x72] = 0x00;
}

static u8 *reg_ptr(struct mock *m, int p, u8 reg) {
    return &m->regs[p][p == P_TUNER ? 0 : m->bank[p]][reg];
}

static void do_write(struct mock *m, int p, const u8 *buf, int len) {
    u8 reg = buf[0];
    for (int i = 1; i < len; i++) {
        u8 r = (u8)(reg + i - 1);
        if (p != P_TUNER && r == 0x00) m->bank[p] = buf[i];
        *reg_ptr(m, p, r) = buf[i];
        if (p == P_X && r == 0x08) m->repeater = buf[i] & 1;
    }
    /* CPU mailbox: 6-byte command at SLV-R 0x0a → immediate answer. */
    if (p == P_R && reg == 0x0a && len == 7) {
        u8 *mb = reg_ptr(m, P_R, 0x0a);
        u8 cmd = buf[1], bank = buf[2], r = buf[3];
        u8 val = 0;
        if (cmd == 0xc5) {
            u8 mask = buf[5];
            m->regs[P_R][0x80 | (bank & 0x7f)][r] =
                (u8)((m->regs[P_R][0x80 | (bank & 0x7f)][r] & ~mask) | (buf[4] & mask));
        } else if (cmd == 0xc6) {
            val = m->regs[P_R][0x80 | (bank & 0x7f)][r];
        }
        mb[0] = m->mbox_status ? m->mbox_status : 0x30; mb[1] = val; mb[2] = mb[3] = mb[4] = 0; mb[5] = cmd;
    }
}

static int mock_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num) {
    struct mock *m = adap->algo_data;
    int p = port_of(msgs[0].addr);
    m->count++;
    if (m->fail_at && m->count == m->fail_at) {
        m->failed_port = p;
        m->failed_reg = msgs[0].len ? msgs[0].buf[0] : 0;
        m->failed_val = msgs[0].len > 1 ? msgs[0].buf[1] : 0;
        return -EIO;
    }
    if (p < 0) return -ENXIO;
    if (p == P_TUNER && !m->repeater) return -ENXIO;   /* gate closed: NAK */

    if (num == 1 && !(msgs[0].flags & I2C_M_RD)) {
        do_write(m, p, msgs[0].buf, msgs[0].len);
        return 1;
    }
    if (num == 2 && !(msgs[0].flags & I2C_M_RD) && (msgs[1].flags & I2C_M_RD) &&
        msgs[0].len == 1) {
        for (int i = 0; i < msgs[1].len; i++)
            msgs[1].buf[i] = *reg_ptr(m, p, (u8)(msgs[0].buf[0] + i));
        return 2;
    }
    return -EOPNOTSUPP;
}

static u32 mock_func(struct i2c_adapter *adap) { (void)adap; return I2C_FUNC_I2C; }

static const struct i2c_algorithm mock_algo = {
    .master_xfer   = mock_xfer,
    .functionality = mock_func,
};

/* ---- Helpers ------------------------------------------------------ */

static int failures;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fprintf(stderr, "\n");                                          \
        }                                                                   \
    } while (0)

static const struct cxd2878_config k_cfg = {
    .demod_addr = DEMOD_ADDR, .tuner_addr = TUNER_ADDR,
    .tuner_xtal_load = 0x28, .lock_led_gpio = 2,
};

static struct dvb_frontend *attach_fresh(void) {
    mock_reset(M);
    return cxd2878_attach(&k_cfg, &M->adap);
}

static void set_atsc(struct dvb_frontend *fe, u32 hz) {
    fe->dtv_property_cache.delivery_system = SYS_ATSC;
    fe->dtv_property_cache.frequency = hz;
    fe->dtv_property_cache.bandwidth_hz = 0;
}

/* ---- (a) status reads ---------------------------------------------- */

static void test_status_faults(void) {
    struct dvb_frontend *fe = attach_fresh();
    CHECK(fe, "attach failed");
    if (!fe) return;
    CHECK(fe->ops.init(fe) == 0, "init");
    set_atsc(fe, 521000000);
    CHECK(fe->ops.set_frontend(fe) == 0, "tune");

    enum fe_status s = 0;
    CHECK(fe->ops.read_status(fe, &s) == 0 && (s & FE_HAS_LOCK), "baseline lock");
    CHECK(fe->dtv_property_cache.cnr.stat[0].scale == FE_SCALE_DECIBEL, "cnr scale");

    /* Count the transfers of one read_status (LED already on, so no
     * LED writes from here on). */
    int before = M->count;
    CHECK(fe->ops.read_status(fe, &s) == 0 && (s & FE_HAS_LOCK), "lock 2");
    int n = M->count - before;
    CHECK(n >= 6, "status used only %d transfers", n);

    for (int k = 1; k <= n; k++) {
        M->fail_at = M->count + k;
        s = FE_HAS_LOCK | FE_HAS_SIGNAL;   /* garbage in */
        int rc = fe->ops.read_status(fe, &s);
        CHECK(rc < 0, "status with transfer %d/%d failing returned %d", k, n, rc);
        CHECK(s == 0, "status with transfer %d/%d failing reported 0x%x", k, n, s);
        CHECK(fe->dtv_property_cache.cnr.stat[0].scale == FE_SCALE_NOT_AVAILABLE,
              "cnr published after failure %d", k);
        M->fail_at = 0;
        CHECK(!M->repeater || M->failed_port == P_X,
              "repeater left open after status failure %d", k);

        /* Tuner idle again, except for an idle write that itself failed. */
        static const u8 idle[3][2] = { {0x59, 0x04}, {0x88, 0x00}, {0x87, 0xc0} };
        for (int i = 0; i < 3; i++) {
            const u8 v = M->regs[P_TUNER][0][idle[i][0]];
            bool idle_write_failed = M->failed_port == P_TUNER &&
                M->failed_reg == idle[i][0] && M->failed_val == idle[i][1];
            CHECK(v == idle[i][1] || idle_write_failed,
                  "status failure %d left tuner 0x%02x = 0x%02x", k, idle[i][0], v);
        }
        M->repeater = false;
    }

    /* A failing lock-bit read must never be mistaken for lock, even if
     * the previous register held a "locked" value. */
    M->regs[P_M][0x0d][0x86] = 0x00;  /* VQ unlocked */
    CHECK(fe->ops.read_status(fe, &s) == 0 && !(s & FE_HAS_LOCK), "unlocked");
    M->regs[P_M][0x0d][0x86] = 0x01;

    /* An LED write failure does not turn a good read into an error. */
    M->regs[P_M][0x0f][0x11] = 0x00;
    CHECK(fe->ops.read_status(fe, &s) == 0 && !(s & FE_HAS_LOCK), "ts unlocked");
    M->regs[P_M][0x0f][0x11] = 0x01;
    before = M->count;
    CHECK(fe->ops.read_status(fe, &s) == 0, "relock");
    int with_led = M->count - before;
    CHECK(with_led > n, "LED not written on lock change (%d vs %d)", with_led, n);
    M->regs[P_M][0x0f][0x11] = 0x00;
    CHECK(fe->ops.read_status(fe, &s) == 0, "unlock again");
    M->regs[P_M][0x0f][0x11] = 0x01;
    M->fail_at = M->count + with_led;   /* last transfer = LED write */
    CHECK(fe->ops.read_status(fe, &s) == 0 && (s & FE_HAS_LOCK),
          "LED failure changed the result");
    M->fail_at = 0;

    fe->ops.release(fe);
}

/* ---- (b) init / tune failures ------------------------------------ */

static void test_init_faults(void) {
    struct dvb_frontend *fe = attach_fresh();
    CHECK(fe, "attach failed");
    if (!fe) return;
    int base = M->count;
    CHECK(fe->ops.init(fe) == 0, "clean init");
    const int n_init = M->count - base;
    int tuner_xfers = 0;
    fe->ops.release(fe);

    for (int k = 1; k <= n_init; k++) {
        fe = attach_fresh();
        if (!fe) { CHECK(0, "attach"); return; }
        base = M->count;
        M->fail_at = base + k;
        int rc = fe->ops.init(fe);
        int failed_port = M->failed_port;
        M->fail_at = 0;
        CHECK(rc < 0, "init with transfer %d/%d failing returned %d", k, n_init, rc);
        if (failed_port == P_TUNER) tuner_xfers++;
        /* The repeater is closed again unless closing it was what failed. */
        bool close_failed = failed_port == P_X && M->failed_reg == 0x08 &&
                            M->failed_val == 0x00;
        CHECK(!M->repeater || close_failed,
              "repeater left open after init failure %d (port %d)", k, failed_port);
        if (close_failed) M->repeater = false;   /* the bus would recover */

        /* Not initialised: a tune must not skip the init. */
        enum fe_status s = 0;
        CHECK(fe->ops.read_status(fe, &s) == 0 && s == 0, "status after failed init");

        /* Retry runs the whole sequence. */
        base = M->count;
        rc = fe->ops.init(fe);
        CHECK(rc == 0, "retry init after failure %d returned %d", k, rc);
        CHECK(M->count - base == n_init, "retry after failure %d ran %d of %d transfers",
              k, M->count - base, n_init);
        fe->ops.release(fe);
    }
    CHECK(tuner_xfers > 10, "only %d tuner transfers exercised", tuner_xfers);

    /* Tuner power-on check failing (hardware reports non-zero). */
    fe = attach_fresh();
    if (fe) {
        M->regs[P_TUNER][0][0x1a] = 0x01;
        CHECK(fe->ops.init(fe) < 0, "tuner power-on check ignored");
        CHECK(!M->repeater, "repeater open after tuner check failure");
        M->regs[P_TUNER][0][0x1a] = 0x00;
        CHECK(fe->ops.init(fe) == 0, "init after power-on check failure");
        fe->ops.release(fe);
    }

    /* Unsupported tuner ID fails the init. */
    fe = attach_fresh();
    if (fe) {
        M->regs[P_TUNER][0][0x7f] = 0x50;
        CHECK(fe->ops.init(fe) < 0, "unknown tuner accepted");
        CHECK(!M->repeater, "repeater open after tuner id failure");
        fe->ops.release(fe);
    }

    /* Tune failures leave the driver needing a full re-init. Two
     * paths: the first tune after sleep (power-up of the ATSC core)
     * and a retune within ATSC (TS mute, tuner, start). The lock LED
     * is left out here: its writes are best effort by design (covered
     * in test_status_faults), so a fault in them must not fail a tune. */
    struct cxd2878_config no_led = k_cfg;
    no_led.lock_led_gpio = -1;
    mock_reset(M);
    fe = cxd2878_attach(&no_led, &M->adap);
    if (!fe) { CHECK(0, "attach"); return; }
    CHECK(fe->ops.init(fe) == 0, "init");
    for (int path = 0; path < 2; path++) {
        set_atsc(fe, 509000000);
        CHECK(fe->ops.set_frontend(fe) == 0, "tune");
        if (path == 0) CHECK(fe->ops.sleep(fe) == 0, "sleep");
        set_atsc(fe, 521000000);
        base = M->count;
        CHECK(fe->ops.set_frontend(fe) == 0, "measured tune");
        const int n_tune = M->count - base;
        CHECK(n_tune > 10, "tune path %d used %d transfers", path, n_tune);

        for (int k = 1; k <= n_tune; k++) {
            if (path == 0) CHECK(fe->ops.sleep(fe) == 0, "sleep before %d", k);
            set_atsc(fe, 521000000);
            M->fail_at = M->count + k;
            int rc = fe->ops.set_frontend(fe);
            int failed_port = M->failed_port;
            M->fail_at = 0;
            CHECK(rc < 0, "tune path %d with transfer %d/%d failing returned %d",
                  path, k, n_tune, rc);
            bool close_failed = failed_port == P_X && M->failed_reg == 0x08 &&
                                M->failed_val == 0x00;
            CHECK(!M->repeater || close_failed,
                  "repeater open after tune failure %d/%d", path, k);
            if (close_failed) M->repeater = false;
            enum fe_status s = FE_HAS_LOCK;
            CHECK(fe->ops.read_status(fe, &s) == 0 && s == 0,
                  "status after failed tune %d/%d: 0x%x", path, k, s);
            base = M->count;
            CHECK(fe->ops.set_frontend(fe) == 0, "tune after failure %d/%d", path, k);
            CHECK(M->count - base > n_init, "tune after failure %d/%d did not re-init (%d)",
                  path, k, M->count - base);
            CHECK(fe->ops.read_status(fe, &s) == 0 && (s & FE_HAS_LOCK),
                  "no lock after recovery %d/%d", path, k);
        }
    }
    /* Non-ATSC systems are rejected without touching the bus. */
    fe->dtv_property_cache.delivery_system = SYS_DVBT;
    base = M->count;
    CHECK(fe->ops.set_frontend(fe) == -EINVAL, "DVB-T accepted");
    CHECK(M->count == base, "rejected tune touched the bus");
    fe->ops.release(fe);
}

/* ---- (c) attach ----------------------------------------------------- */

static void test_attach(void) {
    /* Warm up allocator state so the heap comparison is meaningful. */
    struct dvb_frontend *fe = attach_fresh();
    if (fe) fe->ops.release(fe);

    size_t heap0 = heap_in_use();
    for (int round = 0; round < 200; round++) {
        for (int k = 1; k <= 3; k++) {
            mock_reset(M);
            M->fail_at = k;
            fe = cxd2878_attach(&k_cfg, &M->adap);
            CHECK(fe == NULL, "attach succeeded with probe transfer %d failing", k);
            if (fe) fe->ops.release(fe);
        }
        /* Wrong chip ID. */
        mock_reset(M);
        M->regs[P_X][0][0xfd] = 0x90;
        fe = cxd2878_attach(&k_cfg, &M->adap);
        CHECK(fe == NULL, "attach accepted chip id 0x390");
        if (fe) fe->ops.release(fe);
    }
    size_t heap1 = heap_in_use();
    CHECK(!heap_stats_available() || heap1 <= heap0 + 4096,
          "failed attaches grew the heap by %zu bytes", heap1 - heap0);

    /* Successful attach / init / tune / status / sleep / release cycles. */
    for (int round = 0; round < 20; round++) {
        fe = attach_fresh();
        CHECK(fe != NULL, "attach round %d", round);
        if (!fe) break;
        CHECK(fe->ops.init(fe) == 0, "init round %d", round);
        set_atsc(fe, 479000000);
        CHECK(fe->ops.set_frontend(fe) == 0, "tune round %d", round);
        enum fe_status s;
        CHECK(fe->ops.read_status(fe, &s) == 0 && (s & FE_HAS_LOCK), "lock round %d", round);
        CHECK(fe->ops.sleep(fe) == 0, "sleep round %d", round);
        fe->ops.release(fe);
    }
    size_t heap2 = heap_in_use();
    CHECK(!heap_stats_available() || heap2 <= heap1 + 4096,
          "attach/release cycles grew the heap by %zu bytes", heap2 - heap1);

    /* Two frontends on two adapters are independent. */
    static struct mock m2;
    struct mock *saved = M;
    mock_reset(saved);
    struct dvb_frontend *a = cxd2878_attach(&k_cfg, &saved->adap);
    M = &m2;
    mock_reset(M);
    M->fail_at = 1;
    struct dvb_frontend *b = cxd2878_attach(&k_cfg, &m2.adap);
    CHECK(a && !b, "second adapter's failed probe affected the first");
    M = saved;
    if (a) {
        CHECK(a->ops.init(a) == 0, "first frontend unusable after other probe failed");
        a->ops.release(a);
    }
    if (b) b->ops.release(b);
}

/* ---- (e) parameters, mailbox, SNR ---------------------------------- */

static u32 tuned_khz(void) {
    const u8 *r = M->regs[P_TUNER][0];
    return (u32)r[0x70] | (u32)r[0x71] << 8 | (u32)(r[0x72] & 0x0f) << 16;
}

static void test_params(void) {
    struct dvb_frontend *fe = attach_fresh();
    CHECK(fe, "attach failed");
    if (!fe) return;
    struct dtv_frontend_properties *c = &fe->dtv_property_cache;
    CHECK(fe->ops.init(fe) == 0, "init");

    static const u32 good[] = { 54000000, 521000000, 1002000000 };
    for (size_t i = 0; i < ARRAY_SIZE(good); i++) {
        set_atsc(fe, good[i]);
        CHECK(fe->ops.set_frontend(fe) == 0 && tuned_khz() == good[i] / 1000,
              "%u Hz: tuned to %u kHz", good[i], tuned_khz());
    }

    static const u32 bad[] = { 0, 53999999, 1002000001, 1048576000,
                               1100000000, 4294967295u };
    for (size_t i = 0; i < ARRAY_SIZE(bad); i++) {
        const int base = M->count;
        set_atsc(fe, bad[i]);
        CHECK(fe->ops.set_frontend(fe) == -ERANGE, "%u Hz accepted", bad[i]);
        CHECK(M->count == base, "rejected %u Hz touched the bus", bad[i]);
    }

    set_atsc(fe, 521000000);
    c->bandwidth_hz = 8000000;
    CHECK(fe->ops.set_frontend(fe) == 0 && c->bandwidth_hz == 6000000,
          "8 MHz request reported as %u Hz", c->bandwidth_hz);

    /* 0x001234 → 70.418 - 10·log10(4660) = 33.734 dB. */
    M->regs[P_M][0x0d][0x70] = 0x34;
    M->regs[P_M][0x0d][0x71] = 0x12;
    M->regs[P_M][0x0d][0x72] = 0x00;
    enum fe_status s;
    CHECK(fe->ops.read_status(fe, &s) == 0, "status");
    const long long snr = (long long)c->cnr.stat[0].svalue;
    CHECK(snr >= 33729 && snr <= 33739, "SNR %lld, expected 33734", snr);

    static const u8 mbox_bad[] = { 0x20, 0x31, 0x32 };
    for (size_t i = 0; i < ARRAY_SIZE(mbox_bad); i++) {
        M->mbox_status = mbox_bad[i];
        set_atsc(fe, 521000000);
        CHECK(fe->ops.set_frontend(fe) < 0, "mailbox answer 0x%02x accepted",
              mbox_bad[i]);
        M->mbox_status = 0;
        set_atsc(fe, 521000000);
        CHECK(fe->ops.set_frontend(fe) == 0, "tune after mailbox failure");
    }
    fe->ops.release(fe);
}

int main(void) {
    static struct mock m;
    M = &m;
    m.adap.algo = &mock_algo;
    m.adap.algo_data = &m;
    snprintf(m.adap.name, sizeof(m.adap.name), "mock");

    test_params();
    test_status_faults();
    test_init_faults();
    test_attach();

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("cxd2878 fault-injection tests passed (heap stats %s)\n",
           heap_stats_available() ? "checked" : "unavailable");
    return 0;
}
