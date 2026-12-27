// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Sony CXD2878-family demodulator: ATSC 1.0 (8-VSB).
 *
 * ATSC registers in several banks are owned by an on-chip CPU and are
 * written through a 6-byte command mailbox on the SLV-R port:
 *
 *     masked write: C5 bank reg value mask 00
 *     read:         C6 bank reg 00    00   00
 *     start:        B3 10   00  00    00   00
 *
 * After each command the mailbox is polled until byte 0 is non-zero;
 * byte 5 must echo the command and (byte 0 & 0x3f) == 0x30 means
 * success. The CPU only takes register commands while idle, which an
 * "abort" (SLV-R bank 1, reg 0x48 = 1) guarantees.
 */

#include "cxd2878_priv.h"

#include <errno.h>

#define ATSC_MBOX_REG          0x0a
#define ATSC_MBOX_POLL_MS      10
#define ATSC_MBOX_TIMEOUT_MS   1000
#define ATSC_CMD_WRITE         0xc5
#define ATSC_CMD_START         0xb3

/* IF of the tuner's 8-VSB output (3.7 MHz) as round(IF / 24 MHz × 2^32). */
#define ATSC_IF_SETTING        0x27777777u
/* Signal-check thresholds (vendor defaults). */
#define ATSC_NOSIGNAL_THRESH   0x7ffb61u
#define ATSC_SIGNAL_THRESH     0x7c4926u

/* ---- Mailbox ------------------------------------------------------ */

static int cpu_abort(struct cxd2878_state *st) {
    int ret = cxd_write1(st, CXD_PORT_R, CXD_REG_BANK, 0x01);
    return ret ? ret : cxd_write1(st, CXD_PORT_R, 0x48, 0x01);
}

static int cpu_command(struct cxd2878_state *st, const u8 cmd[6]) {
    u8 resp[6];
    int ret = cxd_write(st, CXD_PORT_R, ATSC_MBOX_REG, cmd, 6);
    if (ret) return ret;

    for (int waited = 0;; waited += ATSC_MBOX_POLL_MS) {
        ret = cxd_read(st, CXD_PORT_R, ATSC_MBOX_REG, resp, sizeof(resp));
        if (ret) return ret;
        if (resp[0]) break;
        if (waited >= ATSC_MBOX_TIMEOUT_MS) return -ETIMEDOUT;
        msleep(ATSC_MBOX_POLL_MS);
    }
    if (resp[5] != cmd[0]) {
        pr_err("cxd2878: mailbox answered 0x%02x to command 0x%02x\n",
               resp[5], cmd[0]);
        return -EIO;
    }
    if ((resp[0] & 0x3f) != 0x30) {
        pr_err("cxd2878: mailbox command 0x%02x failed (0x%02x)\n",
               cmd[0], resp[0]);
        return -EIO;
    }
    return 0;
}

static int cpu_write(struct cxd2878_state *st, u8 bank, u8 reg, u8 val, u8 mask) {
    const u8 cmd[6] = { ATSC_CMD_WRITE, bank, reg, val, mask, 0x00 };
    return cpu_command(st, cmd);
}

static int cpu_write_seq(struct cxd2878_state *st, u8 bank, u8 reg,
                         const u8 *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        int ret = cpu_write(st, bank, (u8)(reg + i), data[i], 0xff);
        if (ret) return ret;
    }
    return 0;
}

static int cpu_write_le24(struct cxd2878_state *st, u8 bank, u8 reg, u32 v) {
    const u8 b[3] = { (u8)v, (u8)(v >> 8), (u8)(v >> 16) };
    return cpu_write_seq(st, bank, reg, b, sizeof(b));
}

/* ---- Transitions -------------------------------------------------- */

struct reg_step {
    u8 bank;
    u8 reg;
    u8 val;
    u8 mask;
};

static int t_steps(struct cxd2878_state *st, const struct reg_step *s, size_t n) {
    int bank = -1;
    for (size_t i = 0; i < n; i++) {
        int ret;
        if (s[i].bank != bank) {
            ret = cxd_write1(st, CXD_PORT_T, CXD_REG_BANK, s[i].bank);
            if (ret) return ret;
            bank = s[i].bank;
        }
        ret = cxd_set_bits(st, CXD_PORT_T, s[i].reg, s[i].val, s[i].mask);
        if (ret) return ret;
    }
    return 0;
}

/* TS clock for ATSC: serial, continuous clock, speed setting 1. */
static int ts_clock_setup(struct cxd2878_state *st) {
    static const struct reg_step steps[] = {
        { 0x00, 0xd3, 0x01, 0x01 },
        { 0x00, 0xde, 0x00, 0x01 },
        { 0x00, 0xda, 0x00, 0x01 },
        { 0x00, 0xc4, 0x01, 0x03 },   /* clock select */
        { 0x00, 0xd1, 0x01, 0x03 },   /* clock mode / duty */
        { 0x00, 0xd9, 0x08, 0xff },   /* period */
        { 0x00, 0x32, 0x00, 0xff },
        { 0x00, 0x33, 0x01, 0xff },
        { 0x00, 0x32, 0x01, 0xff },
        { 0x01, 0xe7, 0x01, 0x01 },
        { 0x10, 0x66, 0x01, 0x01 },
        { 0x40, 0x66, 0x01, 0x01 },
        { 0x95, 0x11, 0x60, 0xff },
        { 0x02, 0xe7, 0x00, 0xff },
    };
    return t_steps(st, steps, ARRAY_SIZE(steps));
}

static int atsc_sleep_to_active(struct cxd2878_state *st) {
    static const u8 tuner_opt[14] = {
        0x31, 0xa5, 0x2e, 0x9f, 0x2b, 0x99, 0x00,
        0xcd, 0x00, 0xcd, 0x00, 0x00, 0x2b, 0x9d,
    };
    const u8 ifs[4] = {
        (u8)ATSC_IF_SETTING, (u8)(ATSC_IF_SETTING >> 8),
        (u8)(ATSC_IF_SETTING >> 16), (u8)(ATSC_IF_SETTING >> 24),
    };
    int ret;

    if ((ret = ts_clock_setup(st))) return ret;
    if ((ret = cxd_bwrite1(st, CXD_PORT_X, 0x00, 0x17, 0x0f))) return ret;

    static const struct reg_step demod_on[] = {
        { 0x00, 0xa9, 0x00, 0xff },   /* TS output path */
        { 0x00, 0x2c, 0x01, 0xff },
        { 0x00, 0x4b, 0x74, 0xff },
        { 0x00, 0x49, 0x00, 0xff },
    };
    if ((ret = t_steps(st, demod_on, ARRAY_SIZE(demod_on)))) return ret;
    if ((ret = cxd_bwrite1(st, CXD_PORT_X, 0x00, 0x18, 0x00))) return ret;

    if ((ret = cpu_abort(st))) return ret;
    if ((ret = cpu_write_seq(st, 0xa3, 0xa1, ifs, sizeof(ifs)))) return ret;
    if ((ret = cpu_write(st, 0xa0, 0x13, 0x03, 0x03))) return ret;
    if ((ret = cpu_write_seq(st, 0x06, 0xa0, tuner_opt, sizeof(tuner_opt))))
        return ret;
    if ((ret = cpu_write_le24(st, 0xa0, 0x6f, ATSC_NOSIGNAL_THRESH))) return ret;
    if ((ret = cpu_write_le24(st, 0x09, 0x80, ATSC_NOSIGNAL_THRESH))) return ret;
    if ((ret = cpu_write_le24(st, 0xa0, 0x73, ATSC_SIGNAL_THRESH))) return ret;
    if ((ret = cpu_write_le24(st, 0x09, 0x83, ATSC_SIGNAL_THRESH))) return ret;
    if ((ret = cpu_write(st, 0x06, 0x71, 0x05, 0x07))) return ret;
    if ((ret = cpu_write(st, 0xa3, 0xa0, 0x10, 0x10))) return ret; /* normal spectrum */

    static const struct reg_step ts_pins[] = {
        { 0x00, 0x80, 0x08, 0x1f },
        { 0x00, 0x81, 0x00, 0x01 },   /* TSDATA0 driven */
    };
    return t_steps(st, ts_pins, ARRAY_SIZE(ts_pins));
}

static int atsc_active_to_sleep(struct cxd2878_state *st) {
    int ret;
    if ((ret = cxd_ts_output(st, false))) return ret;

    static const struct reg_step ts_pins_off[] = {
        { 0x00, 0x80, 0x1f, 0x1f },
        { 0x00, 0x81, 0xff, 0x01 },   /* TSDATA0 Hi-Z */
    };
    if ((ret = t_steps(st, ts_pins_off, ARRAY_SIZE(ts_pins_off)))) return ret;
    if ((ret = cpu_abort(st))) return ret;
    if ((ret = cxd_bwrite1(st, CXD_PORT_T, 0x00, 0xd3, 0x00))) return ret;
    if ((ret = cxd_bwrite1(st, CXD_PORT_X, 0x00, 0x18, 0x01))) return ret;

    static const struct reg_step demod_off[] = {
        { 0x00, 0x49, 0x33, 0xff },
        { 0x00, 0x4b, 0x21, 0xff },
        { 0x00, 0x2c, 0x00, 0xff },
        { 0x00, 0xa9, 0x00, 0xff },
    };
    if ((ret = t_steps(st, demod_off, ARRAY_SIZE(demod_off)))) return ret;
    return cxd_bwrite1(st, CXD_PORT_X, 0x00, 0x17, 0x01);
}

static int atsc_start(struct cxd2878_state *st) {
    static const u8 cmd[6] = { ATSC_CMD_START, 0x10, 0x00, 0x00, 0x00, 0x00 };
    int ret = cpu_abort(st);
    return ret ? ret : cpu_command(st, cmd);
}

/* ---- Monitors ----------------------------------------------------- */

static int atsc_read_lock(struct cxd2878_state *st, enum fe_status *status) {
    u8 ts, agc, vq;
    int ret;

    if ((ret = cxd_bread(st, CXD_PORT_M, 0x0f, 0x11, &ts, 1))) return ret;
    if ((ret = cxd_bread(st, CXD_PORT_M, 0x09, 0x62, &agc, 1))) return ret;
    if ((ret = cxd_bread(st, CXD_PORT_M, 0x0d, 0x86, &vq, 1))) return ret;

    enum fe_status s = 0;
    if (agc & 0x10)
        s |= FE_HAS_SIGNAL | FE_HAS_CARRIER;
    if ((vq & 0x01) && (ts & 0x01))
        s |= FE_HAS_SIGNAL | FE_HAS_CARRIER | FE_HAS_VITERBI |
             FE_HAS_SYNC | FE_HAS_LOCK;
    *status = s;
    return 0;
}

static int atsc_read_snr(struct cxd2878_state *st, s32 *snr_mdb) {
    u8 b[3];
    int ret = cxd_bread(st, CXD_PORT_M, 0x0d, 0x70, b, sizeof(b));
    if (ret) return ret;
    /* Little-endian on the wire: 0x72 holds the top 7 bits. */
    u32 v = (u32)(b[2] & 0x7f) << 16 | (u32)b[1] << 8 | b[0];
    if (!v) return -EAGAIN;
    /* SNR = 70.418 dB - 10·log10(v); intlog10 is log10 × 2^24. */
    s64 tenlog = (s64)(((u64)intlog10(v) * 10000 + (1u << 23)) >> 24);
    *snr_mdb = (s32)(70418 - tenlog);
    return 0;
}

const struct cxd2878_system cxd2878_sys_atsc = {
    .delsys          = SYS_ATSC,
    .name            = "ATSC",
    .tuner_system    = 9,          /* 8-VSB */
    .rf_level_offset = -500,
    .bw_hz           = 6000000,
    .sleep_to_active = atsc_sleep_to_active,
    .active_to_sleep = atsc_active_to_sleep,
    .start           = atsc_start,
    .read_lock       = atsc_read_lock,
    .read_snr        = atsc_read_snr,
};
