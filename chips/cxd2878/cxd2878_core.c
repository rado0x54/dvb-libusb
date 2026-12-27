// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Sony CXD2878-family demodulator: register access, power state
 * machine, tuner orchestration and the dvb_frontend ops.
 *
 * State machine:
 *
 *     UNINIT --init--> SLEEP <--set_frontend / sleep--> ACTIVE
 *        ^                                                |
 *        +----- any failed init         INVALID <---------+ any failed
 *                                          |                transition
 *                                          +--> full init on next
 *                                               init / set_frontend
 *
 * Every I²C transfer is checked; the first failure aborts the
 * sequence and is returned. The tuner's I²C repeater is always closed
 * again after a tuner access, also on error paths.
 */

#include "cxd2878_priv.h"

#include <errno.h>

#define CXD_CHIP_ID_CXD2878   0x396
#define CXD_CHIP_ID_CXD2878A  0x39a

/* Crystal code for the demod's 24 MHz crystal (16 MHz = 0, 32 = 2). */
#define CXD_XTAL_24MHZ        0x01

/* Lock-LED signal-strength scale: linear between these (dBm×1000). */
#define CXD_STRENGTH_MIN_MDBM (-95000)
#define CXD_STRENGTH_MAX_MDBM (-15000)

static const struct cxd2878_system *const cxd_systems[] = {
    &cxd2878_sys_atsc,
};

/* ---- Register access ---------------------------------------------- */

static int xfer(struct cxd2878_state *st, struct i2c_msg *msgs, int num) {
    int ret = i2c_transfer(st->i2c, msgs, num);
    if (ret == num) return 0;
    return ret < 0 ? ret : -EIO;
}

int cxd_write(struct cxd2878_state *st, enum cxd_port p, u8 reg,
              const u8 *data, u8 len) {
    u8 buf[1 + 32];
    if (len > sizeof(buf) - 1) return -EINVAL;
    buf[0] = reg;
    memcpy(&buf[1], data, len);
    struct i2c_msg msg = {
        .addr = st->addr[p], .flags = 0, .len = (u16)(len + 1), .buf = buf,
    };
    return xfer(st, &msg, 1);
}

int cxd_write1(struct cxd2878_state *st, enum cxd_port p, u8 reg, u8 val) {
    return cxd_write(st, p, reg, &val, 1);
}

int cxd_read(struct cxd2878_state *st, enum cxd_port p, u8 reg,
             u8 *buf, u8 len) {
    struct i2c_msg msgs[2] = {
        { .addr = st->addr[p], .flags = 0,        .len = 1,   .buf = &reg },
        { .addr = st->addr[p], .flags = I2C_M_RD, .len = len, .buf = buf  },
    };
    return xfer(st, msgs, 2);
}

int cxd_set_bits(struct cxd2878_state *st, enum cxd_port p, u8 reg,
                 u8 val, u8 mask) {
    if (mask != 0xff) {
        u8 old;
        int ret = cxd_read(st, p, reg, &old, 1);
        if (ret) return ret;
        val = (u8)((old & ~mask) | (val & mask));
    }
    return cxd_write1(st, p, reg, val);
}

int cxd_bwrite1(struct cxd2878_state *st, enum cxd_port p, u8 bank, u8 reg,
                u8 val) {
    int ret = cxd_write1(st, p, CXD_REG_BANK, bank);
    return ret ? ret : cxd_write1(st, p, reg, val);
}

int cxd_bread(struct cxd2878_state *st, enum cxd_port p, u8 bank, u8 reg,
              u8 *buf, u8 len) {
    int ret = cxd_write1(st, p, CXD_REG_BANK, bank);
    return ret ? ret : cxd_read(st, p, reg, buf, len);
}

int cxd_bset_bits(struct cxd2878_state *st, enum cxd_port p, u8 bank, u8 reg,
                  u8 val, u8 mask) {
    int ret = cxd_write1(st, p, CXD_REG_BANK, bank);
    return ret ? ret : cxd_set_bits(st, p, reg, val, mask);
}

/* ---- Common demod pieces ------------------------------------------ */

static int chip_id_read(struct i2c_adapter *i2c, u8 addr_x, u16 *id) {
    u8 bank[2] = { CXD_REG_BANK, 0x00 };
    u8 r_fb = 0xfb, r_fd = 0xfd, v_fb, v_fd;
    struct i2c_msg sel = { .addr = addr_x, .flags = 0, .len = 2, .buf = bank };
    struct i2c_msg rd_fb[2] = {
        { .addr = addr_x, .flags = 0,        .len = 1, .buf = &r_fb },
        { .addr = addr_x, .flags = I2C_M_RD, .len = 1, .buf = &v_fb },
    };
    struct i2c_msg rd_fd[2] = {
        { .addr = addr_x, .flags = 0,        .len = 1, .buf = &r_fd },
        { .addr = addr_x, .flags = I2C_M_RD, .len = 1, .buf = &v_fd },
    };
    if (i2c_transfer(i2c, &sel, 1) != 1) return -EIO;
    if (i2c_transfer(i2c, rd_fb, 2) != 2) return -EIO;
    if (i2c_transfer(i2c, rd_fd, 2) != 2) return -EIO;
    *id = (u16)((v_fb & 0x03) << 8 | v_fd);
    return 0;
}

int cxd_ts_output(struct cxd2878_state *st, bool on) {
    u8 path;
    int ret = cxd_bread(st, CXD_PORT_T, 0x00, 0xa9, &path, 1);
    if (ret) return ret;
    if (path & 0x03) return 0;   /* ALP / TLV output selected: not TS */
    return cxd_write1(st, CXD_PORT_T, 0xc3, on ? 0x00 : 0x01);
}

/* Repeater: SLV-X register 0x08, bank-independent. */
static int repeater(struct cxd2878_state *st, bool on) {
    return cxd_write1(st, CXD_PORT_X, 0x08, on ? 0x01 : 0x00);
}

/* Run fn with the tuner repeater open; always try to close it again
 * and report the first error. */
static int with_tuner(struct cxd2878_state *st,
                      int (*fn)(struct cxd2878_state *st, void *arg),
                      void *arg) {
    int ret = repeater(st, true);
    if (ret) {
        (void)repeater(st, false);
        return ret;
    }
    ret = fn(st, arg);
    int ret2 = repeater(st, false);
    return ret ? ret : ret2;
}

static int tuner_init_cb(struct cxd2878_state *st, void *arg) {
    (void)arg;
    return cxd_tuner_init(st);
}

static int tuner_sleep_cb(struct cxd2878_state *st, void *arg) {
    (void)arg;
    return cxd_tuner_sleep(st);
}

struct tune_args { u8 system; u32 freq_khz; };

static int tuner_tune_cb(struct cxd2878_state *st, void *arg) {
    const struct tune_args *a = arg;
    return cxd_tuner_tune(st, a->system, a->freq_khz);
}

static int tuner_rssi_cb(struct cxd2878_state *st, void *arg) {
    return cxd_tuner_read_rssi(st, arg);
}

/* Lock LED on demod GPIO `pin`, SLV-X bank 0. */
static int led_setup(struct cxd2878_state *st) {
    const int pin = st->cfg.lock_led_gpio;
    if (pin < 0) return 0;
    const u8 bit = (u8)(1u << pin);
    int ret = cxd_bset_bits(st, CXD_PORT_X, 0x00, (u8)(0xa3 + pin), 0x00, 0x0f);
    if (!ret) ret = cxd_set_bits(st, CXD_PORT_X, 0x82, 0x00, bit); /* driven */
    if (!ret) ret = cxd_set_bits(st, CXD_PORT_X, 0xa2, 0x00, bit); /* low */
    st->led_on = ret ? -1 : 0;
    return ret;
}

/* Best effort; never changes the caller's result. */
static void led_set(struct cxd2878_state *st, bool on) {
    const int pin = st->cfg.lock_led_gpio;
    if (pin < 0 || st->led_on == (int)on) return;
    const u8 bit = (u8)(1u << pin);
    if (cxd_bset_bits(st, CXD_PORT_X, 0x00, 0xa2, on ? bit : 0, bit) == 0)
        st->led_on = on;
    else
        st->led_on = -1;
}

/* Shutdown → SLEEP, tuner power-on, TS pin configuration. Leaves the
 * state UNINIT on any failure so the next init starts from scratch. */
static int full_init(struct cxd2878_state *st) {
    int ret;
    st->state = CXD_STATE_UNINIT;
    st->sys = NULL;
    st->tuner_active = false;
    st->led_on = -1;

    if ((ret = cxd_write1(st, CXD_PORT_X, 0x02, 0x00))) goto fail;
    msleep(4);
    if ((ret = cxd_write1(st, CXD_PORT_X, CXD_REG_BANK, 0x00))) goto fail;
    if ((ret = cxd_write1(st, CXD_PORT_X, 0x1d, 0x00))) goto fail;
    if ((ret = cxd_write1(st, CXD_PORT_X, 0x14, CXD_XTAL_24MHZ))) goto fail;
    msleep(1);
    if ((ret = cxd_write1(st, CXD_PORT_X, 0x50, 0x00))) goto fail;
    if ((ret = cxd_write1(st, CXD_PORT_X, 0x10, 0x00))) goto fail; /* out of reset */
    msleep(21);   /* ATSC core enabled */

    /* Tuner I²C via the repeater. */
    if ((ret = cxd_bwrite1(st, CXD_PORT_X, 0x00, 0x1a, 0x01))) goto fail;
    msleep(2);
    if ((ret = with_tuner(st, tuner_init_cb, NULL))) {
        pr_err("cxd2878: tuner init failed: %d\n", ret);
        goto fail;
    }

    /* Serial TS on TSDATA0; 2-bit parallel mode off. */
    if ((ret = cxd_bset_bits(st, CXD_PORT_T, 0x00, 0xc4, 0x80, 0x88))) goto fail;
    if ((ret = cxd_bset_bits(st, CXD_PORT_T, 0x02, 0xe4, 0x00, 0x01))) goto fail;

    if ((ret = led_setup(st))) goto fail;

    st->state = CXD_STATE_SLEEP;
    return 0;

fail:
    st->state = CXD_STATE_UNINIT;
    st->tuner_active = false;
    return ret;
}

static const struct cxd2878_system *find_system(enum fe_delivery_system d) {
    for (size_t i = 0; i < ARRAY_SIZE(cxd_systems); i++)
        if (cxd_systems[i]->delsys == d) return cxd_systems[i];
    return NULL;
}

static void stats_reset(struct dtv_frontend_properties *c) {
    c->strength.len = 1;
    c->strength.stat[0].scale = FE_SCALE_NOT_AVAILABLE;
    c->cnr.len = 1;
    c->cnr.stat[0].scale = FE_SCALE_NOT_AVAILABLE;
}

/* ---- dvb_frontend_ops --------------------------------------------- */

static int cxd2878_init(struct dvb_frontend *fe) {
    struct cxd2878_state *st = fe->demodulator_priv;
    stats_reset(&fe->dtv_property_cache);
    if (st->state == CXD_STATE_SLEEP || st->state == CXD_STATE_ACTIVE)
        return 0;
    return full_init(st);
}

static int cxd2878_sleep(struct dvb_frontend *fe) {
    struct cxd2878_state *st = fe->demodulator_priv;
    int ret = 0;

    if (st->state != CXD_STATE_SLEEP && st->state != CXD_STATE_ACTIVE)
        return 0;
    led_set(st, false);
    if (st->state == CXD_STATE_ACTIVE) {
        ret = st->sys->active_to_sleep(st);
        if (ret) goto fail;
        st->state = CXD_STATE_SLEEP;
        st->sys = NULL;
    }
    if (st->tuner_active) {
        ret = with_tuner(st, tuner_sleep_cb, NULL);
        if (ret) goto fail;
    }
    stats_reset(&fe->dtv_property_cache);
    return 0;

fail:
    st->state = CXD_STATE_INVALID;
    st->sys = NULL;
    return ret;
}

static int cxd2878_set_frontend(struct dvb_frontend *fe) {
    struct cxd2878_state *st = fe->demodulator_priv;
    struct dtv_frontend_properties *c = &fe->dtv_property_cache;
    const struct cxd2878_system *sys = find_system(c->delivery_system);
    int ret;

    if (!sys) return -EINVAL;
    if (c->frequency < fe->ops.info.frequency_min_hz ||
        c->frequency > fe->ops.info.frequency_max_hz) return -ERANGE;
    const u32 freq_khz = c->frequency / 1000;
    c->bandwidth_hz = sys->bw_hz;   /* report what is really tuned */

    stats_reset(c);
    led_set(st, false);

    if (st->state == CXD_STATE_UNINIT || st->state == CXD_STATE_INVALID) {
        ret = full_init(st);
        if (ret) return ret;
    }

    if (st->state == CXD_STATE_ACTIVE && st->sys == sys) {
        /* Retune within the same system: just mute TS. */
        ret = cxd_ts_output(st, false);
        if (ret) goto fail;
    } else {
        if (st->state == CXD_STATE_ACTIVE) {
            ret = st->sys->active_to_sleep(st);
            if (ret) goto fail;
            st->state = CXD_STATE_SLEEP;
            st->sys = NULL;
        }
        ret = sys->sleep_to_active(st);
        if (ret) goto fail;
        st->state = CXD_STATE_ACTIVE;
        st->sys = sys;
    }

    struct tune_args ta = { .system = sys->tuner_system, .freq_khz = freq_khz };
    ret = with_tuner(st, tuner_tune_cb, &ta);
    if (ret) goto fail;

    ret = sys->start(st);
    if (ret) goto fail;
    ret = cxd_ts_output(st, true);
    if (ret) goto fail;
    return 0;

fail:
    pr_err("cxd2878: %s tune to %u kHz failed: %d\n", sys->name, freq_khz, ret);
    st->state = CXD_STATE_INVALID;
    st->sys = NULL;
    return ret;
}

static s64 strength_to_rel(s64 mdbm) {
    if (mdbm <= CXD_STRENGTH_MIN_MDBM) return 0;
    if (mdbm >= CXD_STRENGTH_MAX_MDBM) return 0xffff;
    return (mdbm - CXD_STRENGTH_MIN_MDBM) * 0xffff /
           (CXD_STRENGTH_MAX_MDBM - CXD_STRENGTH_MIN_MDBM);
}

static int cxd2878_read_status(struct dvb_frontend *fe, enum fe_status *status) {
    struct cxd2878_state *st = fe->demodulator_priv;
    struct dtv_frontend_properties *c = &fe->dtv_property_cache;
    enum fe_status s = 0;
    s32 snr = 0, rssi = 0;
    bool have_snr = false;
    int ret;

    *status = 0;
    stats_reset(c);
    if (st->state != CXD_STATE_ACTIVE) return 0;

    ret = st->sys->read_lock(st, &s);
    if (ret) return ret;

    if (s & FE_HAS_LOCK) {
        ret = st->sys->read_snr(st, &snr);
        if (ret == 0) have_snr = true;
        else if (ret != -EAGAIN) return ret;
    }

    bool have_rssi = false;
    if (st->tuner_active) {
        ret = with_tuner(st, tuner_rssi_cb, &rssi);
        if (ret) return ret;
        have_rssi = true;
    }

    /* Everything read: publish. */
    *status = s;
    if (have_snr) {
        c->cnr.stat[0].scale  = FE_SCALE_DECIBEL;
        c->cnr.stat[0].svalue = snr;
    }
    if (have_rssi) {
        c->strength.stat[0].scale  = FE_SCALE_DECIBEL;
        c->strength.stat[0].svalue =
            (s64)(rssi + st->sys->rf_level_offset) * 10;   /* dBm×1000 */
    }

    led_set(st, (s & FE_HAS_LOCK) != 0);
    return 0;
}

static int cxd2878_read_snr(struct dvb_frontend *fe, u16 *snr) {
    const struct dtv_frontend_properties *c = &fe->dtv_property_cache;
    if (c->cnr.stat[0].scale != FE_SCALE_DECIBEL) { *snr = 0; return 0; }
    s64 v = c->cnr.stat[0].svalue / 100;     /* 0.1 dB units */
    *snr = (u16)(v < 0 ? 0 : v > 0xffff ? 0xffff : v);
    return 0;
}

static int cxd2878_read_signal_strength(struct dvb_frontend *fe, u16 *strength) {
    const struct dtv_frontend_properties *c = &fe->dtv_property_cache;
    if (c->strength.stat[0].scale != FE_SCALE_DECIBEL) { *strength = 0; return 0; }
    *strength = (u16)strength_to_rel(c->strength.stat[0].svalue);
    return 0;
}

static int cxd2878_get_tune_settings(struct dvb_frontend *fe,
                                     struct dvb_frontend_tune_settings *s) {
    (void)fe;
    s->min_delay_ms = 1200;   /* the demod's own lock budget */
    s->step_size = 0;
    s->max_drift = 0;
    return 0;
}

static void cxd2878_release(struct dvb_frontend *fe) {
    struct cxd2878_state *st = fe->demodulator_priv;
    kfree(st);
}

static const struct dvb_frontend_ops cxd2878_ops = {
    .delsys = { SYS_ATSC },
    .info = {
        .name                  = "Sony CXD2878",
        .frequency_min_hz      = 54000000,
        .frequency_max_hz      = 1002000000,
        .frequency_stepsize_hz = 62500,
        .caps                  = FE_CAN_8VSB,
    },
    .release              = cxd2878_release,
    .init                 = cxd2878_init,
    .sleep                = cxd2878_sleep,
    .set_frontend         = cxd2878_set_frontend,
    .read_status          = cxd2878_read_status,
    .read_snr             = cxd2878_read_snr,
    .read_signal_strength = cxd2878_read_signal_strength,
    .get_tune_settings    = cxd2878_get_tune_settings,
};

struct dvb_frontend *cxd2878_attach(const struct cxd2878_config *cfg,
                                    struct i2c_adapter *i2c) {
    if (!cfg || !i2c) return NULL;
    if (cfg->lock_led_gpio > 2 || cfg->tuner_xtal_load > 0x7f) return NULL;

    /* Probe before allocating anything. */
    const u8 addr_x = (u8)(cfg->demod_addr + 2);
    u16 id = 0;
    int ret = chip_id_read(i2c, addr_x, &id);
    if (ret) {
        pr_err("cxd2878: no answer at 0x%02x: %d\n", addr_x, ret);
        return NULL;
    }
    if (id != CXD_CHIP_ID_CXD2878 && id != CXD_CHIP_ID_CXD2878A) {
        pr_err("cxd2878: unsupported chip id 0x%03x\n", id);
        return NULL;
    }

    struct cxd2878_state *st = kzalloc(sizeof(*st), GFP_KERNEL);
    if (!st) return NULL;
    st->cfg  = *cfg;
    st->i2c  = i2c;
    st->chip_id = id;
    st->addr[CXD_PORT_T]     = cfg->demod_addr;
    st->addr[CXD_PORT_X]     = addr_x;
    st->addr[CXD_PORT_R]     = (u8)(cfg->demod_addr - 0x20);
    st->addr[CXD_PORT_M]     = (u8)(cfg->demod_addr - 0x54);
    st->addr[CXD_PORT_TUNER] = cfg->tuner_addr;
    st->state  = CXD_STATE_UNINIT;
    st->led_on = -1;

    memcpy(&st->fe.ops, &cxd2878_ops, sizeof(st->fe.ops));
    st->fe.demodulator_priv = st;
    stats_reset(&st->fe.dtv_property_cache);
    pr_info("cxd2878: chip id 0x%03x at 0x%02x\n", id, cfg->demod_addr);
    return &st->fe;
}
