/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * it930x core: command framing, register access, firmware, GPIO,
 * bridge set-up and TS input port control.
 *
 * Port of the IT930x (chip_type 0x9306) path of
 * drivers/media/usb/dvb-usb-v2/af9035.c (torvalds/linux @ v7.3):
 *
 *   af9035_checksum / af9035_ctrl_msg  → frame_checksum / it930x_cmd
 *   af9035_{rd,wr}_regs, _wr_reg_mask  → it930x_{rd,wr}_regs, _wr_reg_mask
 *   af9035_identify_state (0x9306)     → it930x_identify, it930x_fw_version
 *   af9035_download_firmware{,_new}    → it930x_fw_download
 *   it930x_frontend_attach / it930x_init (register tables)
 *                                      → it930x_setup, it930x_ts_port_start
 *
 * Additions beyond upstream: request sequence check on replies, a
 * structural parser for the 0x03-block firmware format (upstream
 * scans for a byte pattern), the 20 ms settle after boot, reboot to
 * the cold state, the cascade / port-source registers, explicit
 * USB-output and TS-out pin set-up, and a TS port stop / rollback.
 *
 * Wire shape:
 *   request: [len-1] [cmd hi] [cmd lo] [seq] payload… [csum hi] [csum lo]
 *   reply:   [len-1] [seq] [status] payload… [csum hi] [csum lo]
 *   csum:    ones' complement of the big-endian 16-bit word sum of
 *            bytes 1 .. len-3 (an odd trailing byte is a high byte).
 */

#include "it930x_priv.h"

#include "dvb_handle/dvb_debug.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Per-transfer USB timeout. The vendor stack uses 500 ms; upstream
 * uses 2 s. Firmware boot is the slowest command we issue and
 * answers well inside 1 s. */
#define IT930X_USB_TIMEOUT_MS 1000

/* Replies to earlier, timed-out commands to skip while looking for the
 * reply to the current one. */
#define IT930X_MAX_STALE_REPLIES 8

const it930x_gpio_t it930x_gpio2  = { 0xd8b7, 0xd8b8, 0xd8b9 };
const it930x_gpio_t it930x_gpio11 = { 0xd8d3, 0xd8d4, 0xd8d5 };
const it930x_gpio_t it930x_gpio14 = { 0xd8e3, 0xd8e4, 0xd8e5 };

void it930x_msleep(unsigned ms) {
    if (!ms) return;
    struct timespec ts = {
        .tv_sec  = (time_t)(ms / 1000u),
        .tv_nsec = (long)((ms % 1000u) * 1000000u),
    };
    nanosleep(&ts, NULL);
}

/* ---- Framing ------------------------------------------------------- */

static uint16_t frame_checksum(const uint8_t *buf, size_t len) {
    uint16_t sum = 0;
    for (size_t i = 1; i < len; i++) {
        if (i % 2) sum = (uint16_t)(sum + (buf[i] << 8));
        else       sum = (uint16_t)(sum + buf[i]);
    }
    return (uint16_t)~sum;
}

/* Build a request frame into `frame`. Returns its length. */
static size_t build_frame(it930x_dev_t *dev, uint8_t *frame, uint16_t cmd,
                          const uint8_t *wbuf, size_t wlen, uint8_t *seq_out) {
    size_t total = 4 + wlen + 2;
    frame[0] = (uint8_t)(total - 1);
    frame[1] = (uint8_t)(cmd >> 8);
    frame[2] = (uint8_t)cmd;
    frame[3] = dev->seq++;
    if (wlen) memcpy(&frame[4], wbuf, wlen);
    uint16_t cs = frame_checksum(frame, total - 2);
    frame[total - 2] = (uint8_t)(cs >> 8);
    frame[total - 1] = (uint8_t)cs;
    if (seq_out) *seq_out = frame[3];
    return total;
}

static int send_frame(it930x_dev_t *dev, const uint8_t *frame, size_t len) {
    int rc = usbq_bulk_write(dev->usb, IT930X_EP_CMD_OUT, frame, len,
                             IT930X_USB_TIMEOUT_MS);
    if (rc < 0) return rc;
    if ((size_t)rc != len) return -ETIMEDOUT;
    return 0;
}

/* Read the reply to request `seq` into `reply` and return its length.
 *
 * A reply that arrives after its command timed out stays queued on the
 * endpoint. Taking it for the current command's reply would leave every
 * later command one reply behind, so intact replies with another
 * sequence number are dropped, whatever their length. */
static int read_reply(it930x_dev_t *dev, uint16_t cmd, uint8_t seq,
                      uint8_t *reply, size_t size) {
    for (int stale = 0; stale <= IT930X_MAX_STALE_REPLIES; stale++) {
        int got = usbq_bulk_read(dev->usb, IT930X_EP_CMD_IN, reply, size,
                                 IT930X_USB_TIMEOUT_MS);
        if (got < 0) return got;
        if (got == 0) return -ETIMEDOUT;
        if (got < 3 + 2 || reply[0] + 1 != got) {
            DVBDBG("it930x cmd 0x%04x: malformed reply, %d bytes", cmd, got);
            return -EIO;
        }
        uint16_t cs = frame_checksum(reply, (size_t)got - 2);
        uint16_t rcs = (uint16_t)(reply[got - 2] << 8 | reply[got - 1]);
        if (cs != rcs) {
            DVBDBG("it930x cmd 0x%04x: checksum mismatch %04x != %04x",
                   cmd, rcs, cs);
            return -EIO;
        }
        if (reply[1] == seq) return got;
        DVBDBG("it930x cmd 0x%04x: dropping stale reply, sequence %u != %u",
               cmd, reply[1], seq);
    }
    return -EIO;
}

int it930x_cmd(it930x_dev_t *dev, uint16_t cmd,
               const uint8_t *wbuf, size_t wlen,
               uint8_t *rbuf, size_t rlen) {
    if (!dev || (wlen && !wbuf) || (rlen && !rbuf)) return -EINVAL;
    if (wlen > IT930X_MAX_CMD_DATA || rlen > IT930X_MAX_REPLY_DATA)
        return -EINVAL;

    uint8_t frame[IT930X_MAX_FRAME + 1];
    /* Reply buffer sized to a full high-speed packet so a misbehaving
     * device cannot overflow the transfer. */
    uint8_t reply[512];
    const size_t want = 3 + rlen + 2;
    int ret;

    pthread_mutex_lock(&dev->cmd_lock);

    uint8_t seq;
    size_t flen = build_frame(dev, frame, cmd, wbuf, wlen, &seq);
    ret = send_frame(dev, frame, flen);
    if (ret < 0) goto out;

    int got = read_reply(dev, cmd, seq, reply, sizeof(reply));
    if (got < 0) { ret = got; goto out; }
    if (reply[2]) {
        DVBDBG("it930x cmd 0x%04x: device status 0x%02x", cmd, reply[2]);
        ret = -EIO;
        goto out;
    }
    if ((size_t)got != want) {
        DVBDBG("it930x cmd 0x%04x: reply length %d, expected %zu",
               cmd, got, want);
        ret = -EIO;
        goto out;
    }
    if (rlen) memcpy(rbuf, &reply[3], rlen);
    ret = 0;
out:
    pthread_mutex_unlock(&dev->cmd_lock);
    return ret;
}

int it930x_cmd_noreply(it930x_dev_t *dev, uint16_t cmd,
                       const uint8_t *wbuf, size_t wlen) {
    if (!dev || (wlen && !wbuf) || wlen > IT930X_MAX_CMD_DATA) return -EINVAL;
    uint8_t frame[IT930X_MAX_FRAME + 1];
    pthread_mutex_lock(&dev->cmd_lock);
    size_t flen = build_frame(dev, frame, cmd, wbuf, wlen, NULL);
    int ret = send_frame(dev, frame, flen);
    pthread_mutex_unlock(&dev->cmd_lock);
    return ret;
}

/* ---- Registers ----------------------------------------------------- */

static int rd_chunk(it930x_dev_t *dev, uint32_t reg, uint8_t *val, size_t len) {
    uint8_t w[6] = {
        (uint8_t)len, 2, 0, 0, (uint8_t)(reg >> 8), (uint8_t)reg,
    };
    return it930x_cmd(dev, IT930X_CMD_MEM_RD | ((reg >> 16) & 0xff) << 8,
                      w, sizeof(w), val, len);
}

static int wr_chunk(it930x_dev_t *dev, uint32_t reg, const uint8_t *val,
                    size_t len) {
    uint8_t w[6 + IT930X_MAX_REG_WR];
    w[0] = (uint8_t)len;
    w[1] = 2;
    w[2] = 0;
    w[3] = 0;
    w[4] = (uint8_t)(reg >> 8);
    w[5] = (uint8_t)reg;
    memcpy(&w[6], val, len);
    return it930x_cmd(dev, IT930X_CMD_MEM_WR | ((reg >> 16) & 0xff) << 8,
                      w, 6 + len, NULL, 0);
}

int it930x_rd_regs(it930x_dev_t *dev, uint32_t reg, uint8_t *val, size_t len) {
    if (!dev || !val || !len) return -EINVAL;
    while (len) {
        size_t n = len > IT930X_MAX_REPLY_DATA ? IT930X_MAX_REPLY_DATA : len;
        int ret = rd_chunk(dev, reg, val, n);
        if (ret < 0) return ret;
        reg += (uint32_t)n;
        val += n;
        len -= n;
    }
    return 0;
}

int it930x_wr_regs(it930x_dev_t *dev, uint32_t reg, const uint8_t *val,
                   size_t len) {
    if (!dev || !val || !len) return -EINVAL;
    while (len) {
        size_t n = len > IT930X_MAX_REG_WR ? IT930X_MAX_REG_WR : len;
        int ret = wr_chunk(dev, reg, val, n);
        if (ret < 0) return ret;
        reg += (uint32_t)n;
        val += n;
        len -= n;
    }
    return 0;
}

int it930x_rd_reg(it930x_dev_t *dev, uint32_t reg, uint8_t *val) {
    return it930x_rd_regs(dev, reg, val, 1);
}

int it930x_wr_reg(it930x_dev_t *dev, uint32_t reg, uint8_t val) {
    return it930x_wr_regs(dev, reg, &val, 1);
}

int it930x_wr_reg_mask(it930x_dev_t *dev, uint32_t reg, uint8_t val,
                       uint8_t mask) {
    if (mask != 0xff) {
        uint8_t tmp;
        int ret = it930x_rd_reg(dev, reg, &tmp);
        if (ret < 0) return ret;
        val = (uint8_t)((val & mask) | (tmp & ~mask));
    }
    return it930x_wr_reg(dev, reg, val);
}

/* ---- Identification / firmware ------------------------------------ */

int it930x_identify(it930x_dev_t *dev, uint16_t *chip_type,
                    uint8_t *chip_version) {
    uint8_t b[3];
    int ret = it930x_rd_regs(dev, 0x1222, b, sizeof(b));
    if (ret < 0) return ret;
    if (chip_version) *chip_version = b[0];
    if (chip_type) *chip_type = (uint16_t)(b[2] << 8 | b[1]);
    return 0;
}

int it930x_fw_version(it930x_dev_t *dev, uint32_t *version) {
    const uint8_t w[1] = { 1 };
    uint8_t r[4];
    int ret = it930x_cmd(dev, IT930X_CMD_FW_QUERYINFO, w, sizeof(w),
                         r, sizeof(r));
    if (ret < 0) return ret;
    if (version)
        *version = (uint32_t)r[0] << 24 | (uint32_t)r[1] << 16 |
                   (uint32_t)r[2] << 8 | r[3];
    return 0;
}

/* Firmware image: a sequence of blocks
 *     0x03, flag (0/1), 0x00, n,
 *     n × { addr hi, addr lo, length },
 *     the n segments' data back to back.
 * Each block goes to the bridge verbatim as one scatter-write
 * command. Returns the block length, or -EINVAL if the image is
 * malformed at `off`. */
static long fw_block_len(const uint8_t *d, size_t size, size_t off) {
    if (size - off < 4 || d[off] != 0x03 || d[off + 2] != 0x00) return -EINVAL;
    size_t nseg = d[off + 3];
    size_t len = 4 + 3 * nseg;
    if (nseg == 0 || size - off < len) return -EINVAL;
    for (size_t s = 0; s < nseg; s++) len += d[off + 4 + 3 * s + 2];
    if (len > IT930X_MAX_CMD_DATA || size - off < len) return -EINVAL;
    return (long)len;
}

int it930x_fw_download(it930x_dev_t *dev, const uint8_t *data, size_t size,
                       uint32_t *version_out) {
    if (!dev || !data || !size) return -EINVAL;
    int ret;

    /* Validate the whole image before sending any of it. */
    for (size_t off = 0; off < size;) {
        long n = fw_block_len(data, size, off);
        if (n < 0) {
            fprintf(stderr, "[it930x] firmware image malformed at offset %zu\n",
                    off);
            return -EINVAL;
        }
        off += (size_t)n;
    }

    /* I²C bus 1/3 speed, as the vendor sets it before downloading. */
    if ((ret = it930x_wr_reg(dev, 0xf103, 0x07)) < 0) return ret;

    size_t blocks = 0;
    for (size_t off = 0; off < size; blocks++) {
        size_t n = (size_t)fw_block_len(data, size, off);
        ret = it930x_cmd(dev, IT930X_CMD_FW_SCATTER_WR, &data[off], n, NULL, 0);
        if (ret < 0) {
            DVBDBG("it930x fw block %zu @%zu failed: %d", blocks, off, ret);
            return ret;
        }
        off += n;
    }
    DVBDBG("it930x fw: %zu blocks, %zu bytes sent", blocks, size);

    ret = it930x_cmd(dev, IT930X_CMD_FW_BOOT, NULL, 0, NULL, 0);
    if (ret < 0) return ret;
    it930x_msleep(20);

    uint32_t ver = 0;
    ret = it930x_fw_version(dev, &ver);
    if (ret < 0) return ret;
    if (ver == 0) {
        fprintf(stderr, "[it930x] firmware did not start\n");
        return -ENODEV;
    }
    if (version_out) *version_out = ver;
    return 0;
}

int it930x_reboot(it930x_dev_t *dev) {
    uint32_t ver = 0;
    int ret = it930x_fw_version(dev, &ver);
    if (ret < 0) return ret;
    if (ver == 0 || ver == 0xffffffffu) return 0;   /* nothing running */

    ret = it930x_cmd_noreply(dev, IT930X_CMD_FW_BOOT, NULL, 0);
    if (ret < 0) return ret;
    it930x_msleep(10);

    /* The bridge drops off the bus and comes back cold. A version
     * that still answers on the very first poll means it did not
     * reboot. */
    for (int i = 0; i < 30; i++) {
        ret = it930x_fw_version(dev, &ver);
        if (ret < 0 || ver == 0) return 0;
        if (i == 0) return -EIO;
        it930x_msleep(10);
    }
    return -EIO;
}

/* ---- GPIO ---------------------------------------------------------- */

int it930x_gpio_set(it930x_dev_t *dev, const it930x_gpio_t *g, int value) {
    return it930x_wr_reg(dev, g->val, value ? 1 : 0);
}

int it930x_gpio_out(it930x_dev_t *dev, const it930x_gpio_t *g, int value) {
    int ret;
    if ((ret = it930x_gpio_set(dev, g, value)) < 0) return ret;
    if ((ret = it930x_wr_reg(dev, g->en, 1)) < 0) return ret;
    return it930x_wr_reg(dev, g->on, 1);
}

/* ---- Bridge set-up ------------------------------------------------- */

struct reg_val_mask {
    uint16_t reg;
    uint8_t  val;
    uint8_t  mask;
};

static int write_table(it930x_dev_t *dev, const struct reg_val_mask *t,
                       size_t n) {
    for (size_t i = 0; i < n; i++) {
        int ret = it930x_wr_reg_mask(dev, t[i].reg, t[i].val, t[i].mask);
        if (ret < 0) {
            DVBDBG("it930x write 0x%04x failed: %d", t[i].reg, ret);
            return ret;
        }
    }
    return 0;
}

int it930x_clear_cascade(it930x_dev_t *dev) {
    static const struct reg_val_mask tab[] = {
        { 0x4976, 0x00, 0xff },   /* this chip is not the last one yet */
        { 0x4bfb, 0x00, 0xff },   /* next-chip I²C address */
        { 0x4978, 0x00, 0xff },
        { 0x4977, 0x00, 0xff },
    };
    return write_table(dev, tab, sizeof(tab) / sizeof(tab[0]));
}

/* I²C speed register = 1e9 / (24.4 * 16 * speed); 7 ≈ 366 kbit/s. */
#define IT930X_I2C_SPEED_366K 7

int it930x_setup(it930x_dev_t *dev, uint32_t frame_bytes) {
    if (!dev || !frame_bytes || (frame_bytes & 3) || frame_bytes / 4 > 0xffff)
        return -EINVAL;
    const uint16_t words = (uint16_t)(frame_bytes / 4);
    const struct reg_val_mask tab[] = {
        { 0xf6a7, IT930X_I2C_SPEED_366K, 0xff }, /* I²C bus 2 speed */
        { 0xf103, IT930X_I2C_SPEED_366K, 0xff }, /* I²C bus 1/3 speed */
        { 0xda1a, 0x00, 0x01 },        /* do not ignore the sync byte */
        /* Output type: USB. */
        { 0xf41f, 0x04, 0x04 },        /* dvbt_inten */
        { 0xda10, 0x00, 0x01 },        /* mpeg_full_speed off */
        { 0xf41a, 0x01, 0x01 },        /* dvbt_en */
        /* EP 0x84 set-up, MPEG2 block held in reset meanwhile. */
        { 0xda1d, 0x01, 0x01 },        /* mp2_sw_rst */
        { 0xdd11, 0x00, 0x20 },        /* EP4 tx off */
        { 0xdd13, 0x00, 0x20 },        /* EP4 NAK off */
        { 0xdd11, 0x20, 0x20 },        /* EP4 tx on */
        { 0xdd11, 0x00, 0x40 },        /* EP5 tx off (single input) */
        { 0xdd13, 0x00, 0x40 },        /* EP5 NAK off */
        { 0xdd88, (uint8_t)words, 0xff },         /* EP4 frame size, words */
        { 0xdd89, (uint8_t)(words >> 8), 0xff },
        { 0xdd0c, 512 / 4, 0xff },     /* EP4 max packet, high speed */
        { 0xda05, 0x00, 0xff },        /* serial TS-out pins off */
        { 0xda06, 0x00, 0xff },        /* parallel TS-out pins off */
        { 0xda1d, 0x00, 0x01 },        /* release mp2_sw_rst */
        { 0xd920, 0x00, 0xff },
        /* Pad slew rate / drive. */
        { 0xd833, 0x01, 0xff },
        { 0xd830, 0x00, 0xff },
        { 0xd831, 0x01, 0xff },
        { 0xd832, 0x00, 0xff },
        /* Single chip: this one is the last in the chain. */
        { 0x4976, 0x01, 0xff },
        /* TS input port 0 source: slave 0x38 on I²C bus 3. */
        { 0x4975, 0x38, 0xff },
        { 0x4971, 0x03, 0xff },
    };
    int ret = write_table(dev, tab, sizeof(tab) / sizeof(tab[0]));
    if (ret < 0) return ret;
    /* GPIO11 high, as every IT930x bring-up does. */
    return it930x_gpio_out(dev, &it930x_gpio11, 1);
}

/* ---- TS input port ------------------------------------------------- */

#define IT930X_NUM_TS_PORTS 5

int it930x_ts_port_stop(it930x_dev_t *dev, int port) {
    if (!dev || port < 0 || port >= IT930X_NUM_TS_PORTS) return -EINVAL;
    return it930x_wr_reg(dev, 0xda4c + (uint32_t)port, 0x00);
}

int it930x_ts_port_start(it930x_dev_t *dev, int port) {
    if (!dev || port < 0 || port >= IT930X_NUM_TS_PORTS) return -EINVAL;
    const uint32_t p = (uint32_t)port;
    int ret = 0;

    if (port <= 1) {   /* serial input; ports 2+ have no type register */
        ret = it930x_wr_reg_mask(dev, 0xda58 + p, 0x00, 0x01);
        if (ret < 0) goto fail;
    }
    const struct reg_val_mask tab[] = {
        { (uint16_t)(0xda51 + p), 188,  0xff },  /* input packet length */
        { (uint16_t)(0xda73 + p), 0x01, 0xff },  /* sync-byte aggregation */
        { (uint16_t)(0xda78 + p), 0x47, 0xff },  /* sync byte */
        { 0xda34,                 0x00, 0xff },  /* output packets: 188 */
        { 0xda5a,                 0x1f, 0xff },  /* ignore TS-fail, all ports */
    };
    ret = write_table(dev, tab, sizeof(tab) / sizeof(tab[0]));
    if (ret < 0) goto fail;

    ret = it930x_wr_reg(dev, 0xda4c + p, 0x01);   /* enable: last */
    if (ret < 0) goto fail;
    return 0;

fail:
    /* The enable write may have reached the device even if its reply
     * did not; disable unconditionally. */
    (void)it930x_ts_port_stop(dev, port);
    return ret;
}

/* ---- Lifecycle ----------------------------------------------------- */

it930x_dev_t *it930x_open(usbq_dev_t *usb) {
    if (!usb) return NULL;
    it930x_dev_t *dev = calloc(1, sizeof(*dev));
    if (!dev) return NULL;
    dev->usb = usb;
    pthread_mutex_init(&dev->cmd_lock, NULL);
    pthread_mutex_init(&dev->i2c_lock, NULL);
    return dev;
}

void it930x_close(it930x_dev_t *dev) {
    if (!dev) return;
    pthread_mutex_destroy(&dev->i2c_lock);
    pthread_mutex_destroy(&dev->cmd_lock);
    free(dev);
}

usbq_dev_t *it930x_usb_handle(it930x_dev_t *dev) {
    return dev ? dev->usb : NULL;
}
