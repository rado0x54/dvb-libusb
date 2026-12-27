/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * it930x I²C masters.
 *
 * Port of the chip_type 0x9306 branches of af9035_i2c_master_xfer
 * (drivers/media/usb/dvb-usb-v2/af9035.c, torvalds/linux @ v7.3):
 * generic I²C read / write commands carrying [len, bus, addr << 1].
 *
 * Differences from upstream:
 *   - Write + read (repeated start) is issued as a write with the
 *     bridge's "no STOP" flag set (register 0xf424 = 1), then a
 *     plain read, instead of upstream's single read command that
 *     carries the write bytes. This is the sequence observed to work
 *     with the Sony CXD2878-family front end.
 *   - Transfers longer than 40 bytes go through the bridge's staging
 *     buffer: writes are staged at 0xf001 and triggered by
 *     [0xf4, bus, addr << 1, len] at 0x4900; reads are triggered by
 *     [0xf5, bus, addr << 1, len] and fetched from 0xf000.
 *   - Every bridge failure is returned; nothing is retried.
 */

#include "it930x_priv.h"

#include "dvb_handle/dvb_debug.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#define IT930X_I2C_SHORT_MAX   40
#define IT930X_I2C_LONG_MAX    255
#define IT930X_REG_I2C_NOSTOP  0xf424
#define IT930X_REG_I2C_TRIGGER 0x4900
#define IT930X_REG_I2C_RDBUF   0xf000
#define IT930X_REG_I2C_WRBUF   0xf001
#define IT930X_I2C_TRIG_WRITE  0xf4
#define IT930X_I2C_TRIG_READ   0xf5

static int i2c_write(it930x_dev_t *dev, int bus, uint16_t addr7,
                     const uint8_t *buf, size_t len) {
    const uint8_t addr8 = (uint8_t)(addr7 << 1);
    if (len == 0 || len > IT930X_I2C_LONG_MAX) return -EOPNOTSUPP;

    if (len <= IT930X_I2C_SHORT_MAX) {
        uint8_t w[3 + IT930X_I2C_SHORT_MAX];
        w[0] = (uint8_t)len;
        w[1] = (uint8_t)bus;
        w[2] = addr8;
        memcpy(&w[3], buf, len);
        return it930x_cmd(dev, IT930X_CMD_GENERIC_I2C_WR, w, 3 + len, NULL, 0);
    }

    for (size_t off = 0; off < len; off += IT930X_I2C_SHORT_MAX) {
        size_t n = len - off;
        if (n > IT930X_I2C_SHORT_MAX) n = IT930X_I2C_SHORT_MAX;
        int ret = it930x_wr_regs(dev, IT930X_REG_I2C_WRBUF + (uint32_t)off,
                                 &buf[off], n);
        if (ret < 0) return ret;
    }
    const uint8_t trig[4] = {
        IT930X_I2C_TRIG_WRITE, (uint8_t)bus, addr8, (uint8_t)len,
    };
    return it930x_wr_regs(dev, IT930X_REG_I2C_TRIGGER, trig, sizeof(trig));
}

static int i2c_read(it930x_dev_t *dev, int bus, uint16_t addr7,
                    uint8_t *buf, size_t len) {
    const uint8_t addr8 = (uint8_t)(addr7 << 1);
    if (len == 0 || len > IT930X_I2C_LONG_MAX) return -EOPNOTSUPP;

    if (len <= IT930X_I2C_SHORT_MAX) {
        const uint8_t w[3] = { (uint8_t)len, (uint8_t)bus, addr8 };
        return it930x_cmd(dev, IT930X_CMD_GENERIC_I2C_RD, w, sizeof(w),
                          buf, len);
    }

    const uint8_t trig[4] = {
        IT930X_I2C_TRIG_READ, (uint8_t)bus, addr8, (uint8_t)len,
    };
    int ret = it930x_wr_regs(dev, IT930X_REG_I2C_TRIGGER, trig, sizeof(trig));
    if (ret < 0) return ret;
    return it930x_rd_regs(dev, IT930X_REG_I2C_RDBUF, buf, len);
}

static int i2c_write_read(it930x_dev_t *dev, int bus, uint16_t addr7,
                          const uint8_t *wbuf, size_t wlen,
                          uint8_t *rbuf, size_t rlen) {
    int ret = it930x_wr_reg(dev, IT930X_REG_I2C_NOSTOP, 1);
    if (ret < 0) goto restore;
    ret = i2c_write(dev, bus, addr7, wbuf, wlen);
    if (ret < 0) goto restore;
    ret = it930x_wr_reg(dev, IT930X_REG_I2C_NOSTOP, 0);
    if (ret < 0) goto restore;
    return i2c_read(dev, bus, addr7, rbuf, rlen);

restore:
    /* Leave the bridge issuing STOPs again whatever happened. */
    (void)it930x_wr_reg(dev, IT930X_REG_I2C_NOSTOP, 0);
    return ret;
}

static int it930x_kpi_master_xfer(struct i2c_adapter *adap,
                                  struct i2c_msg *msgs, int num) {
    struct it930x_i2c_bus_ctx *ctx = adap ? adap->algo_data : NULL;
    if (!ctx || !msgs || num < 1) return -EINVAL;
    it930x_dev_t *dev = ctx->dev;
    int ret;

    pthread_mutex_lock(&dev->i2c_lock);
    if (num == 2 && !(msgs[0].flags & I2C_M_RD) && (msgs[1].flags & I2C_M_RD) &&
        msgs[0].addr == msgs[1].addr) {
        ret = i2c_write_read(dev, ctx->bus, msgs[0].addr,
                             msgs[0].buf, msgs[0].len,
                             msgs[1].buf, msgs[1].len);
    } else if (num == 1 && !(msgs[0].flags & I2C_M_RD)) {
        ret = i2c_write(dev, ctx->bus, msgs[0].addr, msgs[0].buf, msgs[0].len);
    } else if (num == 1) {
        ret = i2c_read(dev, ctx->bus, msgs[0].addr, msgs[0].buf, msgs[0].len);
    } else {
        ret = -EOPNOTSUPP;
    }
    pthread_mutex_unlock(&dev->i2c_lock);

    if (ret < 0) {
        DVBDBG("it930x i2c bus %d addr 0x%02x (%d msg) failed: %d",
               ctx->bus, msgs[0].addr, num, ret);
        return ret;
    }
    return num;
}

static u32 it930x_kpi_func(struct i2c_adapter *adap) {
    (void)adap;
    return I2C_FUNC_I2C;
}

static const struct i2c_algorithm it930x_kpi_algo = {
    .master_xfer   = it930x_kpi_master_xfer,
    .functionality = it930x_kpi_func,
};

struct i2c_adapter *it930x_get_i2c_adapter(it930x_dev_t *dev, int bus) {
    if (!dev || bus < 1 || bus >= IT930X_NUM_I2C_BUSES) return NULL;
    struct i2c_adapter *adap = &dev->i2c_adap[bus];
    if (!adap->algo) {
        dev->i2c_ctx[bus].dev = dev;
        dev->i2c_ctx[bus].bus = bus;
        adap->algo      = &it930x_kpi_algo;
        adap->algo_data = &dev->i2c_ctx[bus];
        snprintf(adap->name, sizeof(adap->name), "it930x-i2c%d", bus);
    }
    return adap;
}
