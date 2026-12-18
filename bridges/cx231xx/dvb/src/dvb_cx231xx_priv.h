/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Internal types shared between dvb_cx231xx.c (bridge lifecycle)
 * and boards.c (per-board chip attach). Not part of the public API.
 */

#ifndef DVB_CX231XX_PRIV_H
#define DVB_CX231XX_PRIV_H

#include "cx231xx/cx231xx.h"
#include <linux/i2c.h>
#include <media/dvb_frontend.h>

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Per-board chip attach. Gets the bridge (to pick the right i2c
 * ports), attaches demod + tuner, returns the demod's dvb_frontend.
 * On failure it must not leave i²c clients registered. */
typedef int (*cx231xx_board_attach_fn)(cx231xx_dev_t *bridge,
                                       struct i2c_client **demod_client_out,
                                       struct dvb_frontend **fe_out,
                                       struct i2c_client **tuner_client_out);

/* Per-board record — mirror of the digital-relevant fields of
 * upstream's struct cx231xx_board (cx231xx-cards.c). */
typedef struct cx231xx_board {
    const char              *name;
    const char             **vidpids;               /* NULL-terminated */
    int                      tuner_gpio_bit;        /* board.tuner_gpio->bit, -1 = none */
    int                      tuner_sif_gpio;        /* -1 = none */
    uint32_t                 ctl_pin_status_mask;
    cx231xx_board_attach_fn  attach;
    const uint32_t          *supported_delsys;
    size_t                   supported_delsys_count;
} cx231xx_board_t;

extern const cx231xx_board_t cx231xx_board_table[];

#ifdef __cplusplus
}
#endif

#endif /* DVB_CX231XX_PRIV_H */
