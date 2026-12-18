/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * cx231xx board table + per-board chip attach functions. Mirror of the
 * digital-relevant parts of upstream's `cx231xx_boards[]`
 * (drivers/media/usb/cx231xx/cx231xx-cards.c) and `dvb_init`
 * (cx231xx-dvb.c).
 *
 * Adding a new cx231xx-based DVB device =
 *   1. Add a NULL-terminated VID:PID array.
 *   2. Add an attach function below.
 *   3. Add a row to cx231xx_board_table[].
 */

#include "dvb_cx231xx_priv.h"

/* Polyfill umbrella first — chip headers (lgdt3306a) test
 * IS_REACHABLE() and need <linux/kconfig.h> visible. */
#include <linuxdvbkpi/linuxdvbkpi.h>
#include <linux/dvb/frontend.h>
#include <linux/i2c.h>
#include <media/dvb_frontend.h>

#include "si2157/si2157.h"
#include "lgdt3306a/lgdt3306a.h"

#include <errno.h>
#include <string.h>

/* ---- Hauppauge WinTV-HVR-955Q / Xbox One Digital TV Tuner (US) --- *
 *
 * USB IDs: 2040:b123, 2040:b124 (upstream CX231XX_BOARD_HAUPPAUGE_955Q).
 * The North-American Xbox One Digital TV Tuner is a Hauppauge OEM of
 * this board and enumerates as 2040:b123 "Hauppauge Device".
 *
 * Bridge: CX23102 ("Polaris"), TS1 on bulk EP 0x81.
 * Demod:  LGDT3306A @ 0x59 on master 1 / port 3.
 * Tuner:  Si2157    @ 0x60 on master 1 / port 3 — directly on the
 *         bridge bus, NOT behind the demod's i²c repeater (upstream
 *         nulls the demod's i2c_gate_ctrl for this reason).
 *
 * No external firmware required: LGDT3306A has none, Si2157 falls
 * back to ROM if dvb_driver_si2157_rom50.fw / dvb-tuner-si2157-a30-01.fw
 * aren't found.
 *
 * Delivery systems: ATSC (8-VSB OTA) + DVBC_ANNEX_B (QAM cable). */

static const char *hauppauge_955q_vidpids[] = {
    "2040:b123",
    "2040:b124",
    NULL,
};

static const uint32_t hauppauge_955q_delsys[] = {
    SYS_ATSC, SYS_DVBC_ANNEX_B,
};

/* Verbatim from upstream cx231xx-dvb.c `hauppauge_955q_lgdt3306a_config`. */
static const struct lgdt3306a_config k_hauppauge_955q_lgdt3306a_template = {
    .qam_if_khz         = 4000,
    .vsb_if_khz         = 3250,
    .spectral_inversion = 1,
    .mpeg_mode          = LGDT3306A_MPEG_SERIAL,
    .tpclk_edge         = LGDT3306A_TPCLK_RISING_EDGE,
    .tpvalid_polarity   = LGDT3306A_TP_VALID_HIGH,
    .xtalMHz            = 25,
};

static int hauppauge_955q_attach(cx231xx_dev_t *bridge,
                                 struct i2c_client **demod_client_out,
                                 struct dvb_frontend **fe_out,
                                 struct i2c_client **tuner_client_out) {
    struct i2c_adapter *port3 =
        cx231xx_get_i2c_adapter(bridge, CX231XX_I2C_1_MUX_3);
    if (!port3) return -EINVAL;

    struct dvb_frontend *fe_back    = NULL;
    struct i2c_adapter  *muxed_adap = NULL;   /* demod's repeater; unused */
    struct lgdt3306a_config lg_cfg = k_hauppauge_955q_lgdt3306a_template;
    lg_cfg.fe          = &fe_back;
    lg_cfg.i2c_adapter = &muxed_adap;

    struct i2c_board_info lg_info = {0};
    strncpy(lg_info.type, "lgdt3306a", I2C_NAME_SIZE - 1);
    lg_info.addr          = 0x59;   /* 0xb2 >> 1 */
    lg_info.platform_data = &lg_cfg;

    struct i2c_client *demod = i2c_new_client_device(port3, &lg_info);
    if (IS_ERR(demod) || !i2c_client_has_driver(demod)) return -EIO;
    if (!fe_back) {
        i2c_unregister_device(demod);
        return -EIO;
    }

    /* Upstream: tuner is not behind the demod, so no gate control. */
    fe_back->ops.i2c_gate_ctrl = NULL;

    struct si2157_config sit_cfg = {
        .fe        = fe_back,
        .if_port   = 1,
        .inversion = 1,
    };
    struct i2c_board_info sit_info = {0};
    strncpy(sit_info.type, "si2157", I2C_NAME_SIZE - 1);
    sit_info.addr          = 0x60;
    sit_info.platform_data = &sit_cfg;

    struct i2c_client *tuner = i2c_new_client_device(port3, &sit_info);
    if (IS_ERR(tuner) || !i2c_client_has_driver(tuner)) {
        i2c_unregister_device(demod);
        return -EIO;
    }

    *demod_client_out = demod;
    *fe_out           = fe_back;
    *tuner_client_out = tuner;
    return 0;
}

/* ---- Board table --------------------------------------------------- */

const cx231xx_board_t cx231xx_board_table[] = {
    {
        .name                = "Hauppauge WinTV-HVR-955Q / Xbox One Digital TV Tuner (ATSC)",
        .vidpids             = hauppauge_955q_vidpids,
        .tuner_gpio_bit      = 0x03,        /* RDE250_XCV_TUNER[0].bit */
        .tuner_sif_gpio      = 0x05,
        .ctl_pin_status_mask = 0xFFFFFFC4,
        .attach              = hauppauge_955q_attach,
        .supported_delsys    = hauppauge_955q_delsys,
        .supported_delsys_count =
            sizeof(hauppauge_955q_delsys) / sizeof(hauppauge_955q_delsys[0]),
    },
    {0}, /* sentinel */
};
