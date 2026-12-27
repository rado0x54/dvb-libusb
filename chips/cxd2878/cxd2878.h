/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Sony CXD2878-family demodulator (chip ID 0x396, also sold as
 * CXD6801) with its integrated ASCOT3-type silicon tuner.
 *
 * Written for dvb-libusb from a hardware description of the device's
 * registers and sequences; not derived from any other driver.
 *
 * Scope today: ATSC 1.0 (8-VSB, 6 MHz) with serial TS output. The
 * driver is organised around a per-delivery-system table so other
 * systems the chip supports (ATSC 3.0, J.83B, DVB-T/T2/C, ISDB-T) can
 * be added as further table entries.
 *
 * Usage:
 *     struct cxd2878_config cfg = { .demod_addr = 0x6c, ... };
 *     struct dvb_frontend *fe = cxd2878_attach(&cfg, i2c_adapter);
 *     fe->ops.init(fe); ...; fe->ops.release(fe);
 *
 * The attach probes the chip ID before allocating anything, so a
 * failed attach leaves no state behind. Every I²C transfer's result
 * is checked; register-sequence failures propagate to the caller.
 */

#ifndef CXD2878_CXD2878_H
#define CXD2878_CXD2878_H

#include <linux/types.h>

struct dvb_frontend;
struct i2c_adapter;

struct cxd2878_config {
    /* 7-bit address of the demod's main register port (0x6c on the
     * HDTV Mate; 0x64, 0x65 and 0x6d are the other strap options).
     * The system, mailbox and monitor ports sit at fixed offsets. */
    u8  demod_addr;
    /* 7-bit address of the tuner behind the demod's I²C repeater. */
    u8  tuner_addr;
    /* Tuner crystal load capacitance (0..0x7f). */
    u8  tuner_xtal_load;
    /* Demod GPIO pin (0..2) driving a lock LED, or -1 for none. */
    s8  lock_led_gpio;
};

/* Returns the frontend, or NULL if the chip does not answer with a
 * supported ID (or allocation fails). The frontend is freed by its
 * ops.release. Both crystals are assumed to be 24 MHz. */
struct dvb_frontend *cxd2878_attach(const struct cxd2878_config *cfg,
                                    struct i2c_adapter *i2c);

#endif /* CXD2878_CXD2878_H */
