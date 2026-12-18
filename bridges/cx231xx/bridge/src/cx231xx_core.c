/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * cx231xx core: control-register R/W, GPIO, power/reset, TS1 capture.
 *
 * Port of the digital-path pieces of drivers/media/usb/cx231xx/
 * cx231xx-core.c and cx231xx-avcore.c (torvalds/linux @ v7.3):
 *
 *   cx231xx_{read,write}_ctrl_reg   → cx231xx_{read,write}_ctrl_reg
 *   cx231xx_send_vendor_cmd         → cx231xx_send_vendor_cmd
 *   cx231xx_mode_register           → cx231xx_reg_set_bits32
 *   cx231xx_set_gpio_{direction,value}
 *   cx231xx_set_power_mode          (ANALOG_TV / DIGITAL; no AFE/I2S)
 *   cx231xx_demod_reset
 *   cx231xx_enable_i2c_port_3
 *   cx231xx_init_ctrl_pin_status
 *   cx231xx_capture_start(TS1_serial_mode) + start/stop_stream
 *
 * Wire shape (vendor requests on the default pipe):
 *   register:  bRequest = 0x0d (get) / 0x0c (set), wValue = byte-enable
 *              mask (0x1/0x3/0x7/0xf for 1..4 bytes), wIndex = reg
 *   GPIO:      bRequest = 0x08, wValue = dir >> 16, wIndex = dir & 0xffff,
 *              payload = 4-byte little-endian value
 */

#include "cx231xx_priv.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CX231XX_BMRT_IN_VENDOR_DEV  0xC0
#define CX231XX_BMRT_OUT_VENDOR_DEV 0x40

/* Upstream passes HZ (= 1 s) as the control-transfer timeout. */
#define CX231XX_CTRL_TIMEOUT_MS 1000

/* Upstream PWR_SLEEP_INTERVAL. */
#define CX231XX_PWR_SLEEP_MS 10

void cx231xx_msleep(unsigned ms) {
    if (!ms) return;
    struct timespec ts = {
        .tv_sec  = (time_t)(ms / 1000u),
        .tv_nsec = (long)((ms % 1000u) * 1000000u),
    };
    nanosleep(&ts, NULL);
}

/* Every control transfer in the port goes through here. A transfer
 * that moves fewer bytes than requested is an error (-EIO): a short
 * read would otherwise hand zero-filled data to the caller as if it
 * were real register / I²C content. Returns `len` on success. */
static int ctrl_xfer(cx231xx_dev_t *dev, int in, uint8_t req,
                     uint16_t wvalue, uint16_t windex,
                     uint8_t *buf, uint16_t len) {
    int ret = usbq_control(dev->usb,
                           in ? CX231XX_BMRT_IN_VENDOR_DEV
                              : CX231XX_BMRT_OUT_VENDOR_DEV,
                           req, wvalue, windex, buf, len,
                           CX231XX_CTRL_TIMEOUT_MS);
    if (ret < 0) return ret;
    if (ret != (int)len) return -EIO;
    return ret;
}

/* ---- Generic vendor command ---------------------------------------- */

int cx231xx_send_vendor_cmd(cx231xx_dev_t *dev, int in, uint8_t req,
                            uint16_t wvalue, uint16_t windex,
                            uint8_t *buf, uint16_t len) {
    if (!dev) return -EINVAL;
    if (len > CX231XX_URB_MAX_CTRL_SIZE) return -EINVAL;

    if (in && len) memset(buf, 0, len);

    /* "If the cx23102 read more than 4 bytes with i2c bus, need chop to
     * 4 byte per request" — also applies to every master-2 (internal
     * master 3) transfer. The nostop / reserve bits in wValue stitch
     * the chunks into one I²C transaction. */
    if (len > 4 && (req == 0x4 || req == 0x5 || req == 0x6 || req == 0x2)) {
        uint8_t *p = buf;
        int unsent = len;
        int ret;

        /* first chunk: nostop = 1, reserve = 0 */
        wvalue = wvalue & 0xFFFB;
        wvalue = (uint16_t)((wvalue & 0xFFBD) | 0x2);
        ret = ctrl_xfer(dev, in, req, wvalue, windex, p, 4);
        if (ret < 0) return ret;
        unsent -= 4;

        /* middle chunks: nostop = 1, reserve = 1 */
        wvalue = (uint16_t)((wvalue & 0xFFBD) | 0x42);
        while (unsent - 4 > 0) {
            p += 4;
            ret = ctrl_xfer(dev, in, req, wvalue, windex, p, 4);
            if (ret < 0) return ret;
            unsent -= 4;
        }

        /* last chunk: nostop = 0, reserve = 1 */
        wvalue = (uint16_t)((wvalue & 0xFFBD) | 0x40);
        p += 4;
        ret = ctrl_xfer(dev, in, req, wvalue, windex, p, (uint16_t)unsent);
        if (ret < 0) return ret;
        return len;
    }

    return ctrl_xfer(dev, in, req, wvalue, windex, buf, len);
}

/* ---- Control registers -------------------------------------------- */

static int byte_enable_mask(int len) {
    switch (len) {
    case 1: return 0x1;
    case 2: return 0x3;
    case 3: return 0x7;
    case 4: return 0xF;
    default: return -1;
    }
}

int cx231xx_read_ctrl_reg(cx231xx_dev_t *dev, uint16_t reg, void *buf, int len) {
    if (!dev || !buf) return -EINVAL;
    int be = byte_enable_mask(len);
    if (be < 0) return -EINVAL;
    return ctrl_xfer(dev, 1, CX231XX_VRT_GET_REGISTER, (uint16_t)be, reg,
                     buf, (uint16_t)len);
}

int cx231xx_write_ctrl_reg(cx231xx_dev_t *dev, uint16_t reg,
                           const void *buf, int len) {
    if (!dev || !buf) return -EINVAL;
    int be = byte_enable_mask(len);
    if (be < 0) return -EINVAL;
    return ctrl_xfer(dev, 0, CX231XX_VRT_SET_REGISTER, (uint16_t)be, reg,
                     (uint8_t *)buf, (uint16_t)len);
}

int cx231xx_reg_read32(cx231xx_dev_t *dev, uint16_t reg, uint32_t *out) {
    uint8_t v[4] = {0};
    int ret = cx231xx_read_ctrl_reg(dev, reg, v, 4);
    if (ret < 0) return ret;
    *out = (uint32_t)v[0] | (uint32_t)v[1] << 8 |
           (uint32_t)v[2] << 16 | (uint32_t)v[3] << 24;
    return 0;
}

int cx231xx_reg_write32(cx231xx_dev_t *dev, uint16_t reg, uint32_t val) {
    uint8_t v[4] = {
        (uint8_t)val, (uint8_t)(val >> 8),
        (uint8_t)(val >> 16), (uint8_t)(val >> 24),
    };
    int ret = cx231xx_write_ctrl_reg(dev, reg, v, 4);
    return ret < 0 ? ret : 0;
}

int cx231xx_reg_set_bits32(cx231xx_dev_t *dev, uint16_t reg, uint32_t bits) {
    uint32_t v;
    int ret = cx231xx_reg_read32(dev, reg, &v);
    if (ret < 0) return ret;
    return cx231xx_reg_write32(dev, reg, v | bits);
}

int cx231xx_reg_clear_bits32(cx231xx_dev_t *dev, uint16_t reg, uint32_t bits) {
    uint32_t v;
    int ret = cx231xx_reg_read32(dev, reg, &v);
    if (ret < 0) return ret;
    return cx231xx_reg_write32(dev, reg, v & ~bits);
}

/* ---- GPIO ---------------------------------------------------------- */

static int gpio_push(cx231xx_dev_t *dev) {
    uint8_t v[4] = {
        (uint8_t)dev->gpio_val, (uint8_t)(dev->gpio_val >> 8),
        (uint8_t)(dev->gpio_val >> 16), (uint8_t)(dev->gpio_val >> 24),
    };
    int ret = cx231xx_send_vendor_cmd(dev, 0, CX231XX_VRT_SET_GPIO,
                                      (uint16_t)(dev->gpio_dir >> 16),
                                      (uint16_t)(dev->gpio_dir & 0xffff),
                                      v, 4);
    return ret < 0 ? ret : 0;
}

int cx231xx_gpio_set_direction(cx231xx_dev_t *dev, int pin, int output) {
    if (!dev || pin < 0 || pin >= 32) return -EINVAL;
    if (output) dev->gpio_dir |=  (1u << pin);
    else        dev->gpio_dir &= ~(1u << pin);
    return gpio_push(dev);
}

int cx231xx_gpio_set_value(cx231xx_dev_t *dev, int pin, int value) {
    if (!dev || pin < 0 || pin >= 32) return -EINVAL;
    /* Upstream: "if the Pin is not output, make it output" first. */
    if (!(dev->gpio_dir & (1u << pin))) {
        dev->gpio_dir |= (1u << pin);
        int ret = gpio_push(dev);
        if (ret < 0) return ret;
    }
    if (value) dev->gpio_val |=  (1u << pin);
    else       dev->gpio_val &= ~(1u << pin);
    return gpio_push(dev);
}

/* ---- Power / reset ------------------------------------------------- */

static int pwr_write(cx231xx_dev_t *dev, uint32_t v) {
    int ret = cx231xx_reg_write32(dev, CX231XX_PWR_CTL_EN, v);
    cx231xx_msleep(CX231XX_PWR_SLEEP_MS);
    return ret;
}

int cx231xx_set_power_mode(cx231xx_dev_t *dev, enum cx231xx_av_mode mode) {
    if (!dev) return -EINVAL;
    if (dev->power_mode == (int)mode) return 0;

    uint32_t tmp;
    int ret = cx231xx_reg_read32(dev, CX231XX_PWR_CTL_EN, &tmp);
    if (ret < 0) return ret;

    switch (mode) {
    case CX231XX_AVMODE_ANALOG_TV:
        tmp |= CX231XX_PWR_DEMOD_EN;
        if ((ret = pwr_write(dev, tmp)) < 0) return ret;
        if (!(tmp & CX231XX_PWR_TUNER_EN)) {
            tmp |= CX231XX_PWR_TUNER_EN;
            if ((ret = pwr_write(dev, tmp)) < 0) return ret;
        }
        if (!(tmp & CX231XX_PWR_AV_EN)) {
            tmp |= CX231XX_PWR_AV_EN;
            if ((ret = pwr_write(dev, tmp)) < 0) return ret;
        }
        if (!(tmp & CX231XX_PWR_ISO_EN)) {
            tmp |= CX231XX_PWR_ISO_EN;
            if ((ret = pwr_write(dev, tmp)) < 0) return ret;
        }
        /* Upstream only ORs 0x20 in, so a DIGITAL (0x10) → ANALOG_TV
         * transition yields 0x30 = external-AV mode. Replace the whole
         * PWR_AV_MODE field instead, as the DIGITAL branch does. */
        if ((tmp & CX231XX_PWR_AV_MODE) != CX231XX_AVMODE_ANALOG_TV) {
            tmp &= ~(uint32_t)CX231XX_PWR_AV_MODE;
            tmp |= CX231XX_AVMODE_ANALOG_TV;
            if ((ret = pwr_write(dev, tmp)) < 0) return ret;
        }
        break;

    case CX231XX_AVMODE_DIGITAL:
        if (!(tmp & CX231XX_PWR_TUNER_EN)) {
            tmp |= CX231XX_PWR_TUNER_EN;
            if ((ret = pwr_write(dev, tmp)) < 0) return ret;
        }
        if (!(tmp & CX231XX_PWR_AV_EN)) {
            tmp |= CX231XX_PWR_AV_EN;
            if ((ret = pwr_write(dev, tmp)) < 0) return ret;
        }
        if (!(tmp & CX231XX_PWR_ISO_EN)) {
            tmp |= CX231XX_PWR_ISO_EN;
            if ((ret = pwr_write(dev, tmp)) < 0) return ret;
        }
        tmp &= ~(uint32_t)CX231XX_PWR_AV_MODE;
        tmp |= CX231XX_AVMODE_DIGITAL;
        if ((ret = pwr_write(dev, tmp)) < 0) return ret;
        if (!(tmp & CX231XX_PWR_DEMOD_EN)) {
            tmp |= CX231XX_PWR_DEMOD_EN;
            if ((ret = pwr_write(dev, tmp)) < 0) return ret;
        }
        break;

    default:
        return -EINVAL;
    }

    cx231xx_msleep(CX231XX_PWR_SLEEP_MS);

    /* "For power saving, only enable Pwr_resetout_n when digital TV
     * is selected." */
    if (mode == CX231XX_AVMODE_DIGITAL) {
        tmp |= CX231XX_PWR_RESETOUT_EN;
        if ((ret = pwr_write(dev, tmp)) < 0) return ret;
    }

    dev->power_mode = (int)mode;
    /* PWR_CTL_EN bit 0 is the port-3 switch; we may just have
     * rewritten it from a stale read — resync the cache. */
    dev->port_3_state = (tmp & CX231XX_I2C_DEMOD_EN) ? 1 : 0;
    return 0;
}

int cx231xx_demod_reset(cx231xx_dev_t *dev) {
    if (!dev) return -EINVAL;
    uint8_t v[4] = {0};
    int ret = cx231xx_read_ctrl_reg(dev, CX231XX_PWR_CTL_EN, v, 4);
    if (ret < 0) return ret;

    static const uint8_t seq[3] = { 0x3, 0x0, 0x3 };
    for (int i = 0; i < 3; i++) {
        v[1] = seq[i];
        ret = cx231xx_write_ctrl_reg(dev, CX231XX_PWR_CTL_EN, v, 4);
        if (ret < 0) return ret;
        cx231xx_msleep(10);
    }
    dev->port_3_state = (v[0] & CX231XX_I2C_DEMOD_EN) ? 1 : 0;
    return 0;
}

int cx231xx_enable_i2c_port_3(cx231xx_dev_t *dev, bool port_3) {
    if (!dev) return -EINVAL;
    /* Upstream re-reads PWR_CTL_EN on every mux select and wonders in
     * a comment whether caching would be better. Every PWR_CTL_EN
     * writer in this port resyncs port_3_state, so caching is safe. */
    if (dev->port_3_state == (port_3 ? 1 : 0)) return 0;

    uint8_t v[4] = {0};
    int ret = cx231xx_read_ctrl_reg(dev, CX231XX_PWR_CTL_EN, v, 4);
    if (ret < 0) return ret;
    bool cur = (v[0] & CX231XX_I2C_DEMOD_EN) != 0;
    if (cur != port_3) {
        if (port_3) v[0] |=  CX231XX_I2C_DEMOD_EN;
        else        v[0] &= (uint8_t)~CX231XX_I2C_DEMOD_EN;
        ret = cx231xx_write_ctrl_reg(dev, CX231XX_PWR_CTL_EN, v, 4);
        if (ret < 0) return ret;
    }
    dev->port_3_state = port_3 ? 1 : 0;
    return 0;
}

int cx231xx_init_ctrl_pin_status(cx231xx_dev_t *dev, uint32_t mask) {
    uint32_t v = 0;
    int ret = cx231xx_i2c_read_reg(dev, 0, CX231XX_VID_BLK_I2C_ADDRESS,
                                   CX231XX_VID_BLK_PIN_CTRL, 2, &v, 4);
    if (ret < 0) return ret;
    v |= ~mask;
    return cx231xx_i2c_write_reg(dev, 0, CX231XX_VID_BLK_I2C_ADDRESS,
                                 CX231XX_VID_BLK_PIN_CTRL, 2, v, 4);
}

/* ---- TS1 capture --------------------------------------------------- */

int cx231xx_ts1_capture(cx231xx_dev_t *dev, int enable) {
    if (!dev) return -EINVAL;
    int ret;
    if (enable) {
        /* cx231xx_initialize_stream_xfer(TS1_serial_mode), non-417
         * ("BDA") branch, high-speed USB. */
        ret = cx231xx_reg_set_bits32(dev, CX231XX_TS_MODE_REG, 0x101);
        if (ret < 0) return ret;
        ret = cx231xx_reg_set_bits32(dev, CX231XX_TS1_CFG_REG, 0x010);
        if (ret < 0) return ret;
        return cx231xx_reg_set_bits32(dev, CX231XX_EP_MODE_SET,
                                      CX231XX_ENABLE_EP1);
    }
    return cx231xx_reg_clear_bits32(dev, CX231XX_EP_MODE_SET,
                                    CX231XX_ENABLE_EP1);
}

/* ---- Lifecycle ----------------------------------------------------- */

cx231xx_dev_t *cx231xx_open(usbq_dev_t *usb) {
    if (!usb) return NULL;
    cx231xx_dev_t *dev = calloc(1, sizeof(*dev));
    if (!dev) return NULL;
    dev->usb          = usb;
    dev->port_3_state = -1;
    dev->power_mode   = -1;
    return dev;
}

void cx231xx_close(cx231xx_dev_t *dev) {
    free(dev);
}

usbq_dev_t *cx231xx_usb_handle(cx231xx_dev_t *dev) {
    return dev ? dev->usb : NULL;
}
