/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * CXD2878-family driver internals shared between the core, the
 * per-system files and the tuner. Not part of the public API.
 */

#ifndef CXD2878_PRIV_H
#define CXD2878_PRIV_H

#include <linuxdvbkpi/linuxdvbkpi.h>
#include <linux/i2c.h>
#include <media/dvb_frontend.h>

#include "cxd2878.h"

/* ---- I²C ports ----------------------------------------------------- *
 *
 * The demod answers on four addresses, each with its own 256-byte
 * register space paged by a bank register at sub-address 0x00. */
enum cxd_port {
    CXD_PORT_T,      /* main demod registers (TS, system, status)  */
    CXD_PORT_X,      /* system control: power, xtal, ID, repeater   */
    CXD_PORT_R,      /* demod CPU command mailbox                   */
    CXD_PORT_M,      /* ATSC 1.0 monitor registers                  */
    CXD_PORT_TUNER,  /* tuner, reachable only with the repeater on  */
    CXD_NUM_PORTS,
};

/* Bank register and a few common registers. */
#define CXD_REG_BANK          0x00

/* Lifecycle state. Only a full init leaves UNINIT / INVALID. */
enum cxd_state {
    CXD_STATE_UNINIT = 0,
    CXD_STATE_SLEEP,
    CXD_STATE_ACTIVE,
    CXD_STATE_INVALID,
};

struct cxd2878_state;

/* Per-delivery-system operations. ATSC 1.0 is the only entry today. */
struct cxd2878_system {
    enum fe_delivery_system delsys;
    const char             *name;
    u8                      tuner_system;     /* tuner parameter row */
    s32                     rf_level_offset;  /* tuner RSSI → RF level, dB×100 */
    u32                     bw_hz;            /* fixed channel width */

    /* SLEEP → ACTIVE for this system (TS left off). */
    int (*sleep_to_active)(struct cxd2878_state *st);
    /* ACTIVE → SLEEP (includes TS off). */
    int (*active_to_sleep)(struct cxd2878_state *st);
    /* Start acquisition after the tuner has been tuned. */
    int (*start)(struct cxd2878_state *st);
    /* Read the lock indicators. Must return an error, without
     * touching *status, if any transfer fails. */
    int (*read_lock)(struct cxd2878_state *st, enum fe_status *status);
    /* SNR in dB×1000. -EAGAIN when not available. */
    int (*read_snr)(struct cxd2878_state *st, s32 *snr_mdb);
};

extern const struct cxd2878_system cxd2878_sys_atsc;

struct cxd2878_state {
    struct dvb_frontend   fe;
    struct i2c_adapter   *i2c;
    struct cxd2878_config cfg;
    u8                    addr[CXD_NUM_PORTS];
    u16                   chip_id;

    enum cxd_state                state;
    const struct cxd2878_system  *sys;        /* valid while ACTIVE */

    /* Tuner. */
    u8   tuner_id;          /* reg 0x7f upper nibble */
    bool tuner_active;
    u32  tuner_freq_khz;
    u8   tuner_system;

    int  led_on;            /* last value written, -1 unknown */
};

/* ---- Register access (cxd2878_core.c) ----------------------------- *
 *
 * All return 0 or a negative errno. Nothing is retried. */
int cxd_write(struct cxd2878_state *st, enum cxd_port p, u8 reg,
              const u8 *data, u8 len);
int cxd_write1(struct cxd2878_state *st, enum cxd_port p, u8 reg, u8 val);
int cxd_read(struct cxd2878_state *st, enum cxd_port p, u8 reg,
             u8 *buf, u8 len);
/* Read-modify-write on the currently selected bank. */
int cxd_set_bits(struct cxd2878_state *st, enum cxd_port p, u8 reg,
                 u8 val, u8 mask);
/* Bank select followed by a write / read / bit write. */
int cxd_bwrite1(struct cxd2878_state *st, enum cxd_port p, u8 bank, u8 reg,
                u8 val);
int cxd_bread(struct cxd2878_state *st, enum cxd_port p, u8 bank, u8 reg,
              u8 *buf, u8 len);
int cxd_bset_bits(struct cxd2878_state *st, enum cxd_port p, u8 bank, u8 reg,
                  u8 val, u8 mask);

/* TS output on/off (demod must be ACTIVE). */
int cxd_ts_output(struct cxd2878_state *st, bool on);

/* ---- Tuner (cxd2878_tuner.c) ---------------------------------------
 *
 * Callers hold the demod's I²C repeater open around these. */
int cxd_tuner_init(struct cxd2878_state *st);
int cxd_tuner_tune(struct cxd2878_state *st, u8 system, u32 freq_khz);
int cxd_tuner_sleep(struct cxd2878_state *st);
int cxd_tuner_read_rssi(struct cxd2878_state *st, s32 *rssi_db100);

#endif /* CXD2878_PRIV_H */
