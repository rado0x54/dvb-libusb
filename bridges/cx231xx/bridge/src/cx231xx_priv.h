/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Internal definitions shared between cx231xx_core.c and cx231xx_i2c.c.
 * Not part of the public API.
 */

#ifndef CX231XX_PRIV_H
#define CX231XX_PRIV_H

#include "cx231xx/cx231xx.h"

#include <linux/i2c.h>

/* Upstream's URB_MAX_CTRL_SIZE. */
#define CX231XX_URB_MAX_CTRL_SIZE 80

/* enum VENDOR_REQUEST_TYPE subset (cx231xx-pcb-cfg.h). */
#define CX231XX_VRT_SET_GPIO      0x08
#define CX231XX_VRT_SET_REGISTER  0x0c
#define CX231XX_VRT_GET_REGISTER  0x0d

/* I²C wValue fields (cx231xx.h). */
#define CX231XX_I2C_SPEED_100K    0x2
#define CX231XX_I2C_SYNC          0x1

#define CX231XX_NUM_I2C_ADAPTERS  5   /* indexed by enum cx231xx_i2c_port */

struct cx231xx_i2c_bus_ctx {
    cx231xx_dev_t        *dev;
    enum cx231xx_i2c_port port;
};

struct cx231xx_dev {
    usbq_dev_t *usb;            /* not owned */

    uint32_t    gpio_dir;       /* shadow, like upstream dev->gpio_dir */
    uint32_t    gpio_val;       /* shadow, like upstream dev->gpio_val */
    int         port_3_state;   /* -1 unknown, 0 port 1, 1 port 3 */
    int         power_mode;     /* last enum cx231xx_av_mode applied, -1 none */

    struct i2c_adapter          i2c_adap[CX231XX_NUM_I2C_ADAPTERS];
    struct cx231xx_i2c_bus_ctx  i2c_ctx [CX231XX_NUM_I2C_ADAPTERS];
};

/* Generic vendor request (upstream cx231xx_send_vendor_cmd), including
 * the 4-byte chop for I²C reads and master-2 writes. `in` selects the
 * direction. Returns the last control-transfer result. */
int cx231xx_send_vendor_cmd(cx231xx_dev_t *dev, int in, uint8_t req,
                            uint16_t wvalue, uint16_t windex,
                            uint8_t *buf, uint16_t len);

void cx231xx_msleep(unsigned ms);

#endif /* CX231XX_PRIV_H */
