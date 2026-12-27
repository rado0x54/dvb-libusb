/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Internal types shared between dvb_it930x.c (bridge lifecycle) and
 * boards.c (per-board GPIO sequences and chip attach). Not part of
 * the public API.
 */

#ifndef DVB_IT930X_PRIV_H
#define DVB_IT930X_PRIV_H

#include "it930x/it930x.h"
#include <linux/i2c.h>
#include <media/dvb_frontend.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct it930x_board {
    const char          *name;
    const char         **vidpids;          /* NULL-terminated */
    /* Firmware files in order of preference, NULL-terminated. The
     * next one is tried only when the previous one does not exist. */
    const char *const   *firmware;
    uint32_t             usb_frame_bytes;  /* EP 0x84 frame, multiple of 188 */
    int                  ts_port;          /* bridge TS input port */

    /* Before the firmware download: front-end reset / power GPIOs. */
    int (*power_up)(it930x_dev_t *bridge);
    /* After the generic bridge set-up, before the demod is touched. */
    int (*reset_frontend)(it930x_dev_t *bridge);
    /* Attach demod (+ tuner); returns the frontend. On failure it
     * must leave nothing allocated. */
    int (*attach)(it930x_dev_t *bridge, struct dvb_frontend **fe_out);

    const uint32_t      *supported_delsys;
    size_t               supported_delsys_count;
} it930x_board_t;

extern const it930x_board_t it930x_board_table[];

#ifdef __cplusplus
}
#endif

#endif /* DVB_IT930X_PRIV_H */
