/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * cx231xx I²C-over-USB masters.
 *
 * Port of drivers/media/usb/cx231xx/cx231xx-i2c.c plus
 * cx231xx_send_usb_command / cx231xx_{read,write}_i2c_master from
 * cx231xx-core.c (torvalds/linux @ v7.3). The XC5000 GPIO-bitbang
 * special cases are dropped (no such tuner on boards we support).
 *
 * Wire shape (one vendor request per I²C transaction):
 *   bRequest = master number (0..2), +4 for a read
 *   wValue   = addr7 << 9 | reserve << 6 | period << 4 |
 *              saddr_len << 2 | nostop << 1 | SYNC
 *   wIndex   = sub-address (0, 1 or 2 bytes, sent before a repeated
 *              start on reads)
 *   payload  = data bytes (max 80; reads >4 bytes are chopped into
 *              4-byte chunks by cx231xx_send_vendor_cmd)
 *
 * The bridge reports a NAK by failing the control transfer, so there
 * is no status register to poll (unlike em28xx).
 *
 * Master 1 is muxed between physical port 1 and port 3 by the
 * PWR_CTL_EN.I2C_DEMOD_EN bit. Upstream models that with an i2c-mux
 * whose select callback flips the bit; the MUX_1 / MUX_3 adapters
 * here do the same before each transfer.
 */

#include "cx231xx_priv.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static int send_usb_command(cx231xx_dev_t *dev, int nr, uint16_t addr7,
                            int read, uint8_t saddr_len, uint16_t saddr,
                            uint8_t *buf, uint16_t len) {
    if (len > CX231XX_URB_MAX_CTRL_SIZE) return -EOPNOTSUPP;
    uint16_t wvalue = (uint16_t)(addr7 << 9 |
                                 CX231XX_I2C_SPEED_100K << 4 |
                                 saddr_len << 2 |
                                 CX231XX_I2C_SYNC);
    uint16_t windex = 0;
    if (saddr_len == 1) windex = saddr & 0xff;
    else if (saddr_len == 2) windex = saddr;
    uint8_t req = (uint8_t)(read ? nr + 4 : nr);
    return cx231xx_send_vendor_cmd(dev, read, req, wvalue, windex, buf, len);
}

/* ---- Register-style helpers (cx231xx_{read,write}_i2c_master) ---- */

int cx231xx_i2c_read_reg(cx231xx_dev_t *dev, int master, uint8_t addr8,
                         uint16_t saddr, uint8_t saddr_len,
                         uint32_t *data, uint8_t data_len) {
    if (!dev || !data || master < 0 || master > 2 ||
        data_len < 1 || data_len > 4) return -EINVAL;
    uint8_t v[4] = {0};
    int ret = send_usb_command(dev, master, addr8 >> 1, 1, saddr_len, saddr,
                               v, data_len);
    if (ret < 0) return ret;
    *data = (uint32_t)v[0] | (uint32_t)v[1] << 8 |
            (uint32_t)v[2] << 16 | (uint32_t)v[3] << 24;
    return 0;
}

int cx231xx_i2c_write_reg(cx231xx_dev_t *dev, int master, uint8_t addr8,
                          uint16_t saddr, uint8_t saddr_len,
                          uint32_t data, uint8_t data_len) {
    if (!dev || master < 0 || master > 2 ||
        data_len < 1 || data_len > 4) return -EINVAL;
    uint8_t v[4] = {
        (uint8_t)data, (uint8_t)(data >> 8),
        (uint8_t)(data >> 16), (uint8_t)(data >> 24),
    };
    int ret = send_usb_command(dev, master, addr8 >> 1, 0, saddr_len, saddr,
                               v, data_len);
    return ret < 0 ? ret : 0;
}

/* ---- linuxdvbkpi i2c_adapter shim (cx231xx_i2c_xfer) ---- */

static int port_to_master(cx231xx_dev_t *dev, enum cx231xx_i2c_port port) {
    switch (port) {
    case CX231XX_I2C_0: return 0;
    case CX231XX_I2C_1: return 1;
    case CX231XX_I2C_2: return 2;
    case CX231XX_I2C_1_MUX_1:
        return cx231xx_enable_i2c_port_3(dev, false) < 0 ? -EIO : 1;
    case CX231XX_I2C_1_MUX_3:
        return cx231xx_enable_i2c_port_3(dev, true) < 0 ? -EIO : 1;
    }
    return -EINVAL;
}

static int cx231xx_kpi_master_xfer(struct i2c_adapter *adap,
                                   struct i2c_msg *msgs, int num) {
    struct cx231xx_i2c_bus_ctx *ctx = adap->algo_data;
    if (!ctx || !msgs || num < 0) return -EINVAL;
    cx231xx_dev_t *dev = ctx->dev;

    int nr = port_to_master(dev, ctx->port);
    if (nr < 0) return nr;

    for (int i = 0; i < num; i++) {
        struct i2c_msg *m = &msgs[i];
        int rc;

        if (m->len == 0) {
            /* Presence probe: 1-byte read. */
            uint8_t b;
            rc = send_usb_command(dev, nr, m->addr, 1, 0, 0, &b, 1);
        } else if (m->flags & I2C_M_RD) {
            rc = send_usb_command(dev, nr, m->addr, 1, 0, 0, m->buf, m->len);
        } else if (i + 1 < num && (msgs[i + 1].flags & I2C_M_RD) &&
                   msgs[i + 1].addr == m->addr && m->len <= 2) {
            /* Write of a 1–2 byte sub-address followed by a read from
             * the same slave: one combined transaction, sub-address
             * carried in wIndex (cx231xx_i2c_recv_bytes_with_saddr). */
            uint16_t saddr = (m->len == 2)
                ? (uint16_t)(m->buf[0] << 8 | m->buf[1])
                : m->buf[0];
            rc = send_usb_command(dev, nr, m->addr, 1, (uint8_t)m->len,
                                  saddr, msgs[i + 1].buf, msgs[i + 1].len);
            i++;
        } else {
            rc = send_usb_command(dev, nr, m->addr, 0, 0, 0, m->buf, m->len);
        }
        if (rc < 0) return rc;
    }
    return num;
}

static u32 cx231xx_kpi_func(struct i2c_adapter *adap) {
    (void)adap;
    return I2C_FUNC_I2C;
}

static const struct i2c_algorithm cx231xx_kpi_algo = {
    .master_xfer   = cx231xx_kpi_master_xfer,
    .functionality = cx231xx_kpi_func,
};

struct i2c_adapter *cx231xx_get_i2c_adapter(cx231xx_dev_t *dev,
                                            enum cx231xx_i2c_port port) {
    if (!dev || (int)port < 0 || (int)port >= CX231XX_NUM_I2C_ADAPTERS)
        return NULL;
    struct i2c_adapter *adap = &dev->i2c_adap[port];
    if (!adap->algo) {
        dev->i2c_ctx[port].dev  = dev;
        dev->i2c_ctx[port].port = port;
        adap->algo      = &cx231xx_kpi_algo;
        adap->algo_data = &dev->i2c_ctx[port];
        snprintf(adap->name, sizeof(adap->name), "cx231xx-port%d", (int)port);
    }
    return adap;
}
