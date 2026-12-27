/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * it930x board table + per-board GPIO sequences and chip attach.
 *
 * Adding a new IT930x-based device =
 *   1. Add a NULL-terminated VID:PID array.
 *   2. Add power_up / reset_frontend / attach functions below.
 *   3. Add a row to it930x_board_table[].
 */

#include "dvb_it930x_priv.h"

#include <linuxdvbkpi/linuxdvbkpi.h>
#include <linux/dvb/frontend.h>
#include <linux/i2c.h>
#include <media/dvb_frontend.h>

#include "cxd2878/cxd2878.h"

#include <errno.h>

/* ---- Zenview / GTMEDIA HDTV Mate ---------------------------------- *
 *
 * USB ID 23e2:2b02. Bridge: IT9303. Front end: Sony CXD2878-family
 * demod (CXD6801) with integrated tuner, demod at 7-bit 0x6c on
 * bridge I²C bus 3, tuner at 0x60 behind the demod's repeater, serial
 * TS into bridge port 0.
 *
 * Bridge GPIOs: GPIO2 = demod reset (active low), GPIO14 = front-end
 * power enable (high). Lock LED on demod GPIO 2.
 *
 * Firmware: the board's own bridge image first, the generic IT9303
 * image as fallback. */

static const char *hdtv_mate_vidpids[] = {
    "23e2:2b02",
    NULL,
};

static const char *const hdtv_mate_firmware[] = {
    "dvb-usb-it930x-1.12.0.0.fw",
    "dvb-usb-it9303-01.fw",
    NULL,
};

static const uint32_t hdtv_mate_delsys[] = {
    SYS_ATSC,
};

static int hdtv_mate_power_up(it930x_dev_t *br) {
    int ret;
    /* Demod reset pulse: high, 200 ms low, high. */
    if ((ret = it930x_gpio_out(br, &it930x_gpio2, 1)) < 0) return ret;
    msleep(200);
    if ((ret = it930x_gpio_set(br, &it930x_gpio2, 0)) < 0) return ret;
    msleep(200);
    if ((ret = it930x_gpio_set(br, &it930x_gpio2, 1)) < 0) return ret;
    /* Front-end power on. */
    return it930x_gpio_out(br, &it930x_gpio14, 1);
}

static int hdtv_mate_reset_frontend(it930x_dev_t *br) {
    int ret;
    if ((ret = it930x_gpio_out(br, &it930x_gpio2, 0)) < 0) return ret;
    msleep(500);
    if ((ret = it930x_gpio_set(br, &it930x_gpio2, 1)) < 0) return ret;
    msleep(500);
    return 0;
}

static int hdtv_mate_attach(it930x_dev_t *br, struct dvb_frontend **fe_out) {
    struct i2c_adapter *bus3 = it930x_get_i2c_adapter(br, 3);
    if (!bus3) return -EINVAL;

    const struct cxd2878_config cfg = {
        .demod_addr      = 0x6c,
        .tuner_addr      = 0x60,
        .tuner_xtal_load = 0x28,
        .lock_led_gpio   = 2,
    };
    struct dvb_frontend *fe = cxd2878_attach(&cfg, bus3);
    if (!fe) return -ENODEV;
    *fe_out = fe;
    return 0;
}

/* ---- Board table --------------------------------------------------- */

const it930x_board_t it930x_board_table[] = {
    {
        .name            = "Zenview / GTMEDIA HDTV Mate",
        .vidpids         = hdtv_mate_vidpids,
        .firmware        = hdtv_mate_firmware,
        .usb_frame_bytes = 188 * 256,    /* 48128: also a multiple of 512 */
        .ts_port         = 0,
        .power_up        = hdtv_mate_power_up,
        .reset_frontend  = hdtv_mate_reset_frontend,
        .attach          = hdtv_mate_attach,
        .supported_delsys = hdtv_mate_delsys,
        .supported_delsys_count =
            sizeof(hdtv_mate_delsys) / sizeof(hdtv_mate_delsys[0]),
    },
    {0}, /* sentinel */
};
