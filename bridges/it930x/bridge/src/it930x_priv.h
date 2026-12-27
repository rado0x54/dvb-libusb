/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Internal definitions shared between it930x_core.c and it930x_i2c.c.
 * Not part of the public API.
 */

#ifndef IT930X_PRIV_H
#define IT930X_PRIV_H

#include "it930x/it930x.h"

#include <linux/i2c.h>
#include <pthread.h>

#define IT930X_NUM_I2C_BUSES 4   /* index = bus number, 1..3 used */

struct it930x_i2c_bus_ctx {
    it930x_dev_t *dev;
    int           bus;
};

struct it930x_dev {
    usbq_dev_t     *usb;            /* not owned */
    uint8_t         seq;            /* request sequence number */
    pthread_mutex_t cmd_lock;       /* one request/reply at a time */
    pthread_mutex_t i2c_lock;       /* keeps multi-command I²C sequences whole */

    struct i2c_adapter        i2c_adap[IT930X_NUM_I2C_BUSES];
    struct it930x_i2c_bus_ctx i2c_ctx [IT930X_NUM_I2C_BUSES];
};

void it930x_msleep(unsigned ms);

#endif /* IT930X_PRIV_H */
