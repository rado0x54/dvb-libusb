/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Userspace port of the digital-TV subset of drivers/media/usb/cx231xx/
 * (Conexant CX2310x "Polaris" USB → I²C/TS bridge family). This file
 * is the public surface; everything else lives in src/.
 *
 * Origin: torvalds/linux @ v7.3 (cx231xx-core.c, cx231xx-i2c.c,
 * cx231xx-avcore.c, cx231xx-cards.c, cx231xx-dvb.c — mirrored locally
 * for porting, not committed to this repo).
 *
 * License: GPL-2.0-or-later. The upstream driver is GPL-2.0+; the
 * userspace port preserves that.
 *
 * Authors of the upstream driver this code is derived from:
 *   Srinivasa Deevi <srinivasa.deevi@conexant.com>
 *   Mauro Carvalho Chehab <mchehab@kernel.org>
 *   …and others. See drivers/media/usb/cx231xx/ in the kernel tree
 *   for the full author list.
 *
 * Userspace-port scope:
 *   Only what a digital (DVB/ATSC) board with an external demod needs:
 *   vendor-control register R/W, GPIO, PWR_CTL_EN power/reset bits,
 *   the I²C-over-USB masters (incl. the master-1 port-1/port-3 mux),
 *   and TS1 capture enable. The analog side (Colibri AFE, DIF, video
 *   decoder, I2S audio, 417 MPEG encoder, IR) is out of scope.
 */

#ifndef CX231XX_CX231XX_H
#define CX231XX_CX231XX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "usbq/usbq.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Control-register map (cx231xx-conf-reg.h subset) ---- */
#define CX231XX_BOARD_CFG_STAT   0x00
#define CX231XX_TS_MODE_REG      0x04
#define CX231XX_TS1_CFG_REG      0x08
#define CX231XX_TS1_LENGTH_REG   0x0c
#define CX231XX_EP_MODE_SET      0x18
#define CX231XX_PWR_CTL_EN       0x74

/* EP_MODE_SET bits. */
#define CX231XX_ENABLE_EP1       0x01   /* TS1 */
#define CX231XX_ENABLE_EP2       0x02   /* TS2 */

/* PWR_CTL_EN bits. */
#define CX231XX_I2C_DEMOD_EN     0x001  /* master 1 → port 3 */
#define CX231XX_PWR_DEMOD_EN     0x002
#define CX231XX_PWR_TUNER_EN     0x004
#define CX231XX_PWR_AV_EN        0x008
#define CX231XX_PWR_AV_MODE      0x030
#define CX231XX_PWR_ISO_EN       0x040
#define CX231XX_PWR_RESETOUT_EN  0x100

/* Power modes (enum AV_MODE). */
enum cx231xx_av_mode {
    CX231XX_AVMODE_DEFAULT   = 0x00,
    CX231XX_AVMODE_DIGITAL   = 0x10,
    CX231XX_AVMODE_ANALOG_TV = 0x20,
};

/* I²C ports (enum CX231XX_I2C_MASTER_PORT). Master 1 is muxed between
 * two physical ports via PWR_CTL_EN.I2C_DEMOD_EN. */
enum cx231xx_i2c_port {
    CX231XX_I2C_0       = 0,  /* master 0 — internal (Colibri, video blk) */
    CX231XX_I2C_1       = 1,  /* master 1 — raw, whichever port is selected */
    CX231XX_I2C_2       = 2,  /* master 2 — internal */
    CX231XX_I2C_1_MUX_1 = 3,  /* master 1 — port 1 (I2C_DEMOD_EN = 0) */
    CX231XX_I2C_1_MUX_3 = 4,  /* master 1 — port 3 (I2C_DEMOD_EN = 1) */
};

/* Video-block I²C address on master 0 (cx231xx-reg.h). */
#define CX231XX_VID_BLK_I2C_ADDRESS 0x88
#define CX231XX_VID_BLK_PIN_CTRL    0x120

typedef struct cx231xx_dev cx231xx_dev_t;

/* Open the bridge over an already-open usbq device. Control transfers
 * go to the default pipe, so no interface claim is needed for
 * register / I²C / GPIO access; the caller still has to claim the
 * TS interface before streaming. Borrowed `usb`. */
cx231xx_dev_t *cx231xx_open(usbq_dev_t *usb);
void           cx231xx_close(cx231xx_dev_t *dev);
usbq_dev_t    *cx231xx_usb_handle(cx231xx_dev_t *dev);

/* Raw 1..4-byte control-register access (VRT_GET/SET_REGISTER). The
 * byte-enable mask in wValue is derived from len, as upstream does.
 * Returns bytes transferred or negative errno. */
int cx231xx_read_ctrl_reg (cx231xx_dev_t *dev, uint16_t reg, void *buf, int len);
int cx231xx_write_ctrl_reg(cx231xx_dev_t *dev, uint16_t reg, const void *buf, int len);

/* 32-bit little-endian convenience wrappers. */
int cx231xx_reg_read32 (cx231xx_dev_t *dev, uint16_t reg, uint32_t *out);
int cx231xx_reg_write32(cx231xx_dev_t *dev, uint16_t reg, uint32_t val);
/* reg |= bits (upstream cx231xx_mode_register). */
int cx231xx_reg_set_bits32(cx231xx_dev_t *dev, uint16_t reg, uint32_t bits);
/* reg &= ~bits. */
int cx231xx_reg_clear_bits32(cx231xx_dev_t *dev, uint16_t reg, uint32_t bits);

/* ---- GPIO (VRT_SET_GPIO, cached direction/value like upstream) ---- */
int cx231xx_gpio_set_direction(cx231xx_dev_t *dev, int pin, int output);
int cx231xx_gpio_set_value    (cx231xx_dev_t *dev, int pin, int value);

/* ---- Power / reset ---- */

/* Port of cx231xx_set_power_mode for ANALOG_TV / DIGITAL, without the
 * Colibri AFE + I2S power-control updates (analog-only blocks). */
int cx231xx_set_power_mode(cx231xx_dev_t *dev, enum cx231xx_av_mode mode);

/* Port of cx231xx_demod_reset: pulse PWR_CTL_EN byte 1 3 → 0 → 3. */
int cx231xx_demod_reset(cx231xx_dev_t *dev);

/* Port of cx231xx_init_ctrl_pin_status: PIN_CTRL |= ~mask on the
 * video block (master 0). */
int cx231xx_init_ctrl_pin_status(cx231xx_dev_t *dev, uint32_t ctl_pin_status_mask);

/* Select master-1 port 3 (true) or port 1 (false). Cached. */
int cx231xx_enable_i2c_port_3(cx231xx_dev_t *dev, bool port_3);

/* ---- I²C ---- */

/* linuxdvbkpi `struct i2c_adapter` for the given port. Transfers on
 * the MUX_1 / MUX_3 adapters switch the master-1 port first, like
 * upstream's i2c-mux select callback. Lifetime = bridge handle. */
struct i2c_adapter;
struct i2c_adapter *cx231xx_get_i2c_adapter(cx231xx_dev_t *dev,
                                            enum cx231xx_i2c_port port);

/* Register-style access to an I²C slave on master `master` (0..2) with
 * a 0..2-byte sub-address (upstream cx231xx_{read,write}_i2c_master).
 * `addr8` is the 8-bit (shifted) address. data_len 1..4. */
int cx231xx_i2c_read_reg (cx231xx_dev_t *dev, int master, uint8_t addr8,
                          uint16_t saddr, uint8_t saddr_len,
                          uint32_t *data, uint8_t data_len);
int cx231xx_i2c_write_reg(cx231xx_dev_t *dev, int master, uint8_t addr8,
                          uint16_t saddr, uint8_t saddr_len,
                          uint32_t data, uint8_t data_len);

/* ---- TS1 capture ----
 *
 * Port of cx231xx_capture_start(dev, start, TS1_serial_mode) for a
 * non-417 board in high-speed mode ("BDA" path): TS_MODE_REG |= 0x101,
 * TS1_CFG_REG |= 0x010, then EP_MODE_SET |= EP1. Disable clears EP1. */
int cx231xx_ts1_capture(cx231xx_dev_t *dev, int enable);

/* TS1 streams on EP 0x81 (interface 2; alt 0 = bulk). Upstream
 * hard-codes the same address in cx231xx_init_isoc for mode_tv=1. */
#define CX231XX_TS1_EP     0x81
#define CX231XX_TS1_IFACE  2

#ifdef __cplusplus
}
#endif

#endif /* CX231XX_CX231XX_H */
