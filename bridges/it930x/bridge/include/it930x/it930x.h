/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Userspace port of the ITE IT930x (IT9303, chip type 0x9306) USB
 * bridge protocol. Public surface; implementation in src/.
 *
 * Origin: the IT930x path of drivers/media/usb/dvb-usb-v2/af9035.c
 * (torvalds/linux @ v7.3: af9035_ctrl_msg, af9035_{rd,wr}_regs,
 * af9035_wr_reg_mask, af9035_identify_state, af9035_download_firmware
 * and _new, af9035_i2c_master_xfer for chip_type 0x9306,
 * it930x_frontend_attach, it930x_init), extended with the bring-up,
 * I²C repeated-start / long-transfer handling and TS-port control a
 * board with a Sony CXD2878-family front end needs (documented from
 * hardware behaviour, not ported from other code).
 *
 * License: GPL-2.0-or-later. The upstream driver is GPL-2.0-or-later;
 * the userspace port preserves that.
 *
 * Author of the upstream driver this code is derived from:
 *   Antti Palosaari <crope@iki.fi>
 *
 * Transport: interface 0. Commands go out on bulk EP 0x02, replies
 * come back on bulk EP 0x81; the aggregated TS stream arrives on bulk
 * EP 0x84.
 */

#ifndef IT930X_IT930X_H
#define IT930X_IT930X_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "usbq/usbq.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IT930X_IFACE        0
#define IT930X_EP_CMD_OUT   0x02
#define IT930X_EP_CMD_IN    0x81
#define IT930X_EP_TS        0x84

#define IT930X_CHIP_IT9303  0x9306

/* Command codes (af9035.h CMD_* subset). */
#define IT930X_CMD_MEM_RD         0x0000
#define IT930X_CMD_MEM_WR         0x0001
#define IT930X_CMD_FW_QUERYINFO   0x0022
#define IT930X_CMD_FW_BOOT        0x0023
#define IT930X_CMD_FW_SCATTER_WR  0x0029
#define IT930X_CMD_GENERIC_I2C_RD 0x002a
#define IT930X_CMD_GENERIC_I2C_WR 0x002b

/* Frame limits: 63 bytes either way, 4-byte request header, 3-byte
 * reply header, 2-byte checksum. */
#define IT930X_MAX_FRAME      63
#define IT930X_MAX_CMD_DATA   (IT930X_MAX_FRAME - 4 - 2)   /* 57 */
#define IT930X_MAX_REPLY_DATA (IT930X_MAX_FRAME - 3 - 2)   /* 58 */
#define IT930X_MAX_REG_WR     (IT930X_MAX_CMD_DATA - 6)    /* 51 */

typedef struct it930x_dev it930x_dev_t;

/* A bridge GPIO is three registers: output value, output enable and
 * "GPIO function on". */
typedef struct it930x_gpio {
    uint16_t val;
    uint16_t en;
    uint16_t on;
} it930x_gpio_t;

extern const it930x_gpio_t it930x_gpio2;    /* 0xd8b7 / 0xd8b8 / 0xd8b9 */
extern const it930x_gpio_t it930x_gpio11;   /* 0xd8d3 / 0xd8d4 / 0xd8d5 */
extern const it930x_gpio_t it930x_gpio14;   /* 0xd8e3 / 0xd8e4 / 0xd8e5 */

/* Open the bridge over an already-open usbq device whose interface 0
 * is claimed. Borrowed `usb`. */
it930x_dev_t *it930x_open(usbq_dev_t *usb);
void          it930x_close(it930x_dev_t *dev);
usbq_dev_t   *it930x_usb_handle(it930x_dev_t *dev);

/* One request/reply exchange (af9035_ctrl_msg). `rbuf`/`rlen` receive
 * the reply payload. Serialised per bridge. Returns 0 or negative
 * errno (-EIO on checksum / sequence / non-zero status). */
int it930x_cmd(it930x_dev_t *dev, uint16_t cmd,
               const uint8_t *wbuf, size_t wlen,
               uint8_t *rbuf, size_t rlen);

/* Send a frame and do not wait for a reply (used for reboot). */
int it930x_cmd_noreply(it930x_dev_t *dev, uint16_t cmd,
                       const uint8_t *wbuf, size_t wlen);

/* ---- Registers ---- */
int it930x_rd_regs(it930x_dev_t *dev, uint32_t reg, uint8_t *val, size_t len);
int it930x_wr_regs(it930x_dev_t *dev, uint32_t reg, const uint8_t *val, size_t len);
int it930x_rd_reg (it930x_dev_t *dev, uint32_t reg, uint8_t *val);
int it930x_wr_reg (it930x_dev_t *dev, uint32_t reg, uint8_t val);
/* Read-modify-write; a full mask skips the read. */
int it930x_wr_reg_mask(it930x_dev_t *dev, uint32_t reg, uint8_t val, uint8_t mask);

/* ---- Identification / firmware ---- */

/* Chip type (0x1223/0x1224) and version (0x1222). */
int it930x_identify(it930x_dev_t *dev, uint16_t *chip_type, uint8_t *chip_version);
/* Running firmware version, big-endian 32 bit; 0 = cold. */
int it930x_fw_version(it930x_dev_t *dev, uint32_t *version);
/* Download an image in the 0x03-block format, boot it and verify it
 * runs. Returns 0 and the running version in *version_out. */
int it930x_fw_download(it930x_dev_t *dev, const uint8_t *data, size_t size,
                       uint32_t *version_out);
/* Reboot the bridge back to the cold (ROM) state. The device drops
 * off the bus; the handle is unusable afterwards. */
int it930x_reboot(it930x_dev_t *dev);

/* ---- GPIO ---- */
/* Drive a GPIO as output: value first, then enable + on. */
int it930x_gpio_out(it930x_dev_t *dev, const it930x_gpio_t *g, int value);
int it930x_gpio_set(it930x_dev_t *dev, const it930x_gpio_t *g, int value);

/* ---- Bridge set-up ---- */

/* Clear the cascade / next-chip address registers before anything
 * else (single-chip configuration). */
int it930x_clear_cascade(it930x_dev_t *dev);

/* Generic post-firmware bridge set-up for a single chip with USB
 * output: I²C bus speed, sync-byte handling, output type, EP 0x84
 * frame size (`frame_bytes`, multiple of 4), pad drive, last-chip
 * marker and the port-0 source registration. */
int it930x_setup(it930x_dev_t *dev, uint32_t frame_bytes);

/* ---- TS input port ----
 *
 * Start writes every port setting (serial input, 188-byte packets,
 * sync-byte aggregation with 0x47, 188-byte output, ignore TS-fail)
 * and enables the port last. On any failure it disables the port
 * again (best effort) before returning the error. Stop disables the
 * port. */
int it930x_ts_port_start(it930x_dev_t *dev, int port);
int it930x_ts_port_stop (it930x_dev_t *dev, int port);

/* ---- I²C ----
 *
 * linuxdvbkpi `struct i2c_adapter` for bridge I²C bus `bus` (1..3).
 * Supported transactions: one write, one read, or write + read with
 * a repeated start (same slave). Up to 40 bytes per transfer go out
 * as generic I²C commands; longer ones use the bridge's staging
 * buffer. Lifetime = bridge handle. */
struct i2c_adapter;
struct i2c_adapter *it930x_get_i2c_adapter(it930x_dev_t *dev, int bus);

#ifdef __cplusplus
}
#endif

#endif /* IT930X_IT930X_H */
