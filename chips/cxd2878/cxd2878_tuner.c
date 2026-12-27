// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Integrated ASCOT3-type silicon tuner of the CXD2878 family
 * ("2871A" variant, ID nibble 0xE): power-on, tune, sleep and RSSI.
 *
 * The tuner is a flat 256-register device at 7-bit 0x60 behind the
 * demod's I²C repeater; callers open the repeater around every call
 * here. Crystal: 24 MHz. Board options: no external reference, IF and
 * AGC on the second output / input, loop-filter option 3.
 */

#include "cxd2878_priv.h"

#include <errno.h>

#define TUNER_ID_2871A  0xe0

#define AUTO            0xff

/* The frequency registers hold 20 bits of kHz. */
#define TUNER_FREQ_KHZ_MAX 0xfffffu

/* Per-system tuning parameters. */
struct tuner_params {
    u8 system;
    u8 out_limit;
    u8 rf_gain;            /* AUTO or 0..7 */
    u8 if_bpf_gc;          /* IF band-pass gain control, 4 bits */
    u8 rf_ovld[3];         /* RF overload threshold: VL / VH / UHF */
    u8 if_ovld[3];         /* IF overload threshold: VL / VH / UHF */
    u8 if_bpf_center;
    u8 bw;                 /* 0 = 6 MHz */
    u8 if_offset;          /* 5-bit two's complement */
    u8 bw_offset;          /* 5-bit two's complement */
};

static const struct tuner_params tuner_table[] = {
    {   /* 8-VSB: 3.7 MHz IF, 6 MHz */
        .system = 9, .out_limit = 0, .rf_gain = AUTO, .if_bpf_gc = 0x08,
        .rf_ovld = { 0x0b, 0x0b, 0x0b }, .if_ovld = { 0x03, 0x03, 0x03 },
        .if_bpf_center = 0, .bw = 0, .if_offset = 0x1a, .bw_offset = 0x1d,
    },
};

static const struct tuner_params *params_for(u8 system) {
    for (size_t i = 0; i < ARRAY_SIZE(tuner_table); i++)
        if (tuner_table[i].system == system) return &tuner_table[i];
    return NULL;
}

static int tw(struct cxd2878_state *st, u8 reg, const u8 *d, u8 len) {
    return cxd_write(st, CXD_PORT_TUNER, reg, d, len);
}

static int tw1(struct cxd2878_state *st, u8 reg, u8 v) {
    return cxd_write1(st, CXD_PORT_TUNER, reg, v);
}

static int tr1(struct cxd2878_state *st, u8 reg, u8 *v) {
    return cxd_read(st, CXD_PORT_TUNER, reg, v, 1);
}

static int tbits(struct cxd2878_state *st, u8 reg, u8 v, u8 mask) {
    return cxd_set_bits(st, CXD_PORT_TUNER, reg, v, mask);
}

/* Power the RF blocks down (end of power-on, and sleep). */
static int tuner_power_down(struct cxd2878_state *st) {
    static const u8 r5e[3] = { 0x15, 0x00, 0x00 };
    int ret;
    if ((ret = tbits(st, 0x67, 0x00, 0xfe))) return ret;
    if ((ret = tbits(st, 0x74, 0x02, 0x03))) return ret;
    if ((ret = tw(st, 0x5e, r5e, sizeof(r5e)))) return ret;
    if ((ret = tw1(st, 0x88, 0x00))) return ret;
    return tw1(st, 0x87, 0xc0);
}

int cxd_tuner_init(struct cxd2878_state *st) {
    u8 v;
    int ret;

    st->tuner_active = false;
    st->tuner_freq_khz = 0;

    if ((ret = tr1(st, 0x7f, &v))) return ret;
    st->tuner_id = v & 0xf0;
    if (st->tuner_id != TUNER_ID_2871A) {
        pr_err("cxd2878: unsupported tuner id 0x%02x\n", v);
        return -EOPNOTSUPP;
    }

    static const u8 r99[2] = { 0x7a, 0x01 };
    if ((ret = tw(st, 0x99, r99, sizeof(r99)))) return ret;

    const u8 r81[20] = {
        0x18,                               /* 24 MHz crystal */
        0x80 | 0x04,                        /* oscillator select 4 */
        (u8)(0x80 | st->cfg.tuner_xtal_load),
        0x82,                               /* loop-filter option 3 */
        0x00, 0x00, 0xc4, 0x40, 0x10, 0x00, 0x45, 0x75,
        0x07, 0x1c, 0x3f, 0x02, 0x10, 0x20, 0x0a, 0x00,
    };
    if ((ret = tw(st, 0x81, r81, sizeof(r81)))) return ret;
    if ((ret = tw1(st, 0x9b, 0x00))) return ret;
    msleep(10);

    if ((ret = tr1(st, 0x1a, &v))) return ret;
    if (v != 0x00) {
        pr_err("cxd2878: tuner power-on check failed (0x%02x)\n", v);
        return -EIO;
    }

    /* VCO trim copy. */
    static const u8 r17[2] = { 0x2a, 0x0e };
    if ((ret = tw(st, 0x17, r17, sizeof(r17)))) return ret;
    msleep(1);
    if ((ret = tr1(st, 0x19, &v))) return ret;
    if ((ret = tw1(st, 0x95, v & 0x0f))) return ret;

    /* Package readback (value unused). */
    if ((ret = tw1(st, 0xb0, 0x00))) return ret;
    if ((ret = tw1(st, 0x30, 0xe0))) return ret;
    if ((ret = tw1(st, 0xb1, 0x1e))) return ret;
    if ((ret = tw1(st, 0xb3, 0x02))) return ret;
    msleep(1);
    if ((ret = tr1(st, 0xb4, &v))) return ret;
    if ((ret = tw1(st, 0xb3, 0x00))) return ret;
    msleep(1);
    if ((ret = tw1(st, 0xb1, 0x00))) return ret;
    if ((ret = tw1(st, 0x30, 0xe1))) return ret;
    if ((ret = tw1(st, 0xb0, 0x01))) return ret;

    if ((ret = tuner_power_down(st))) return ret;
    return tw1(st, 0x80, 0x01);
}

int cxd_tuner_tune(struct cxd2878_state *st, u8 system, u32 freq_khz) {
    const struct tuner_params *p = params_for(system);
    int ret;

    if (!p) return -EINVAL;
    if (freq_khz < 1000 || freq_khz > TUNER_FREQ_KHZ_MAX) return -ERANGE;
    st->tuner_active = false;

    const int band = freq_khz <= 172000 ? 0 : freq_khz <= 464000 ? 1 : 2;

    if ((ret = tbits(st, 0x74, 0x02, 0x03))) return ret;
    static const u8 r87[2] = { 0xc4, 0x40 };
    if ((ret = tw(st, 0x87, r87, sizeof(r87)))) return ret;
    static const u8 r91[2] = { 0x10, 0x20 };
    if ((ret = tw(st, 0x91, r91, sizeof(r91)))) return ret;
    static const u8 r9c[2] = { 0x00, 0x00 };
    if ((ret = tw(st, 0x9c, r9c, sizeof(r9c)))) return ret;
    static const u8 r5e[9] = {
        0xee, 0x02, 0x1e, 0x67,   /* 0x61: VCO calibration on */
        0x03,                     /* reference divider, 24 MHz */
        0xb4, 0x78, 0x08, 0x30,
    };
    if ((ret = tw(st, 0x5e, r5e, sizeof(r5e)))) return ret;
    if ((ret = tbits(st, 0x67, 0x00, 0x06))) return ret;

    const u8 r68[17] = {
        (u8)(p->out_limit & 0x03),
        (u8)((p->rf_gain == AUTO ? 0x80 : (p->rf_gain & 0x07) << 4) |
             (p->if_bpf_gc & 0x0f)),
        0x00,
        p->rf_ovld[band],
        (u8)(0x20 | p->if_ovld[band]),
        (u8)((p->if_bpf_center & 0x03) << 4 | (p->bw & 0x03)),
        (u8)(p->if_offset & 0x1f),
        (u8)(p->bw_offset & 0x1f),
        (u8)freq_khz,
        (u8)(freq_khz >> 8),
        (u8)((freq_khz >> 16) & 0x0f),
        0xff,                      /* VCO calibration */
        0x11,                     /* digital: 2nd AGC input, 2nd IF output */
        0x99, 0x00, 0x24, 0x87,
    };
    if ((ret = tw(st, 0x68, r68, sizeof(r68)))) return ret;
    msleep(50);
    if ((ret = tw1(st, 0x88, 0x00))) return ret;
    if ((ret = tw1(st, 0x87, 0xc0))) return ret;

    st->tuner_active = true;
    st->tuner_freq_khz = freq_khz;
    st->tuner_system = system;
    return 0;
}

int cxd_tuner_sleep(struct cxd2878_state *st) {
    st->tuner_active = false;
    st->tuner_freq_khz = 0;
    return tuner_power_down(st);
}

/* ---- RSSI --------------------------------------------------------- */

static s32 max_rf_gain(u32 f_khz) {
    static const struct { u32 above; s32 gain; } bands[] = {
        { 700000, 4150 }, { 600000, 4130 }, { 532000, 4170 },
        { 464000, 4050 }, { 400000, 4280 }, { 350000, 4260 },
        { 320000, 4110 }, { 285000, 4310 }, { 215000, 4250 },
        { 184000, 4020 }, { 172000, 3920 }, { 150000, 4080 },
        {  86000, 4180 }, {  65000, 4200 }, {  50000, 4020 },
    };
    for (size_t i = 0; i < ARRAY_SIZE(bands); i++)
        if (f_khz > bands[i].above) return bands[i].gain;
    return 4020;
}

/* Wake the tuner's CPU clock and ADC and sample both AGC levels. */
static int rssi_measure(struct cxd2878_state *st, u8 *if_agc, u8 *rf_agc) {
    static const u8 r87[2] = { 0xc4, 0x41 };
    static const u8 sel_if[2] = { 0x05, 0x01 };
    static const u8 sel_rf[2] = { 0x03, 0x01 };
    int ret;
    if ((ret = tw(st, 0x87, r87, sizeof(r87)))) return ret;
    if ((ret = tw(st, 0x59, sel_if, sizeof(sel_if)))) return ret;
    if ((ret = tr1(st, 0x5b, if_agc))) return ret;
    if ((ret = tw(st, 0x59, sel_rf, sizeof(sel_rf)))) return ret;
    return tr1(st, 0x5b, rf_agc);
}

/* Back to idle. Every write is tried, also after one failed; returns
 * the first error. */
static int rssi_idle(struct cxd2878_state *st) {
    int ret = tw1(st, 0x59, 0x04);
    int ret2 = tw1(st, 0x88, 0x00);
    int ret3 = tw1(st, 0x87, 0xc0);
    return ret ? ret : ret2 ? ret2 : ret3;
}

int cxd_tuner_read_rssi(struct cxd2878_state *st, s32 *rssi_db100) {
    static const u8 gc_tab[16] = {
        0, 0, 0, 0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 20, 20,
    };
    u8 if_agc, rf_agc, r69;

    if (!st->tuner_active) return -EAGAIN;

    int ret = rssi_measure(st, &if_agc, &rf_agc);
    int ret2 = rssi_idle(st);
    if (ret || ret2) return ret ? ret : ret2;
    if ((ret = tr1(st, 0x69, &r69))) return ret;

    const s32 gc = gc_tab[r69 & 0x0f];
    const s32 x_if = (s32)if_agc * 140;
    s32 if_gain = 870 + 100 * gc;
    if (x_if < 9946)
        if_gain += (769 * (9945 - x_if) + 1275) / 2550;

    const s32 m = max_rf_gain(st->tuner_freq_khz);
    const s32 x = (s32)(if_agc > rf_agc ? if_agc : rf_agc) * 140;
    s32 rf_gain;
    if (x < 4896)       rf_gain = m;
    else if (x < 5457)  rf_gain = m - (70 * (x - 4896) + 127) / 255;
    else if (x < 8823)  rf_gain = m - 154;
    else if (x < 24786) rf_gain = m - 154 - (70 * (x - 8823) + 127) / 255;
    else if (x < 30090) rf_gain = m - 4536 - (57 * (x - 24786) + 127) / 255;
    else                rf_gain = m - 5722 - (160 * (x - 30090) + 127) / 255;

    *rssi_db100 = -if_gain - rf_gain;
    return 0;
}
