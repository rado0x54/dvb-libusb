/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * IT930x bridge test against a fake usbq — no hardware.
 *
 * The fake implements the two usbq calls the bridge uses
 * (usbq_bulk_write / usbq_bulk_read) and models the command framing,
 * the register space and the generic I²C commands. It can fail the
 * Nth command in three ways: the request never reaches the device, or
 * the device executes it and the reply is lost, or the reply arrives
 * after the host's read timed out and stays queued.
 *
 * Proves that:
 *   - a successful TS port start enables the port with its last write;
 *   - any failed start leaves the port disabled (rolled back), also
 *     when the enable write reached the device but its reply did not;
 *   - ts_port_stop disables the port;
 *   - a device-side I²C error is returned by i2c_transfer;
 *   - a failed write+read never leaves the bridge's no-STOP flag set;
 *   - late replies are skipped: the next command gets its own reply.
 */

#include "it930x/it930x.h"

#include <linuxdvbkpi/linuxdvbkpi.h>
#include <linux/i2c.h>

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ---- Fake usbq ------------------------------------------------------ */

enum fault { FAULT_NONE, FAULT_WRITE, FAULT_REPLY, FAULT_LATE };

static struct {
    uint8_t  regs[0x10000];
    int      cmds;            /* commands seen */
    int      fail_at;         /* 1-based command number to fail */
    enum fault mode;
    uint8_t  reply[64];
    int      reply_len;       /* 0 = nothing pending */
    uint8_t  late[16][64];    /* replies the host gave up on, oldest first */
    int      n_late;
    bool     time_out;        /* next read times out */
    uint16_t last_write_reg;
    bool     i2c_nak;         /* generic I²C commands answer status 1 */
} F;

static uint8_t saved_late[16][64];

static uint16_t csum(const uint8_t *b, size_t len) {
    uint16_t s = 0;
    for (size_t i = 1; i < len; i++)
        s = (uint16_t)(s + ((i % 2) ? b[i] << 8 : b[i]));
    return (uint16_t)~s;
}

static void make_reply(uint8_t seq, uint8_t status, const uint8_t *d, size_t n) {
    size_t total = 3 + n + 2;
    F.reply[0] = (uint8_t)(total - 1);
    F.reply[1] = seq;
    F.reply[2] = status;
    if (n) memcpy(&F.reply[3], d, n);
    uint16_t c = csum(F.reply, total - 2);
    F.reply[total - 2] = (uint8_t)(c >> 8);
    F.reply[total - 1] = (uint8_t)c;
    F.reply_len = (int)total;
}

int usbq_bulk_write(usbq_dev_t *dev, uint8_t ep, const void *buf, size_t len,
                    uint32_t timeout_ms) {
    (void)dev; (void)timeout_ms;
    const uint8_t *f = buf;
    if (ep != IT930X_EP_CMD_OUT || len < 6 || f[0] + 1u != len) return -EINVAL;
    F.cmds++;
    F.reply_len = 0;
    bool fail = F.fail_at && F.cmds == F.fail_at;
    if (fail && F.mode == FAULT_WRITE) return -EIO;

    const uint16_t cmd = (uint16_t)(f[1] << 8 | f[2]);
    const uint8_t seq = f[3];
    const uint8_t *p = &f[4];
    uint8_t out[64] = {0};

    switch (cmd & 0xff) {
    case 0x00: {   /* register read */
        uint16_t reg = (uint16_t)(p[4] << 8 | p[5]);
        for (int i = 0; i < p[0]; i++) out[i] = F.regs[(uint16_t)(reg + i)];
        make_reply(seq, 0, out, p[0]);
        break;
    }
    case 0x01: {   /* register write */
        uint16_t reg = (uint16_t)(p[4] << 8 | p[5]);
        for (int i = 0; i < p[0]; i++) F.regs[(uint16_t)(reg + i)] = p[6 + i];
        F.last_write_reg = (uint16_t)(reg + p[0] - 1);
        make_reply(seq, 0, NULL, 0);
        break;
    }
    case 0x2a:     /* generic I²C read */
        make_reply(seq, F.i2c_nak, out, F.i2c_nak ? 0 : p[0]);
        break;
    case 0x2b:     /* generic I²C write */
        make_reply(seq, F.i2c_nak, NULL, 0);
        break;
    default:
        make_reply(seq, 0, NULL, 0);
        break;
    }
    if (fail && F.mode == FAULT_REPLY) F.reply_len = 0;   /* reply lost */
    if (fail && F.mode == FAULT_LATE && F.n_late < 16) {
        memcpy(F.late[F.n_late++], F.reply, sizeof(F.reply));
        F.reply_len = 0;
        F.time_out = true;
    }
    return (int)len;
}

int usbq_bulk_read(usbq_dev_t *dev, uint8_t ep, void *buf, size_t len,
                   uint32_t timeout_ms) {
    (void)dev; (void)timeout_ms;
    if (ep != IT930X_EP_CMD_IN) return -EINVAL;
    if (F.time_out) { F.time_out = false; return 0; }
    if (F.n_late) {
        int l = F.late[0][0] + 1;
        memcpy(buf, F.late[0], (size_t)l);
        F.n_late--;
        memmove(F.late[0], F.late[1], (size_t)F.n_late * sizeof(F.late[0]));
        return l;
    }
    if (!F.reply_len) return 0;   /* timeout */
    int n = F.reply_len < (int)len ? F.reply_len : (int)len;
    memcpy(buf, F.reply, (size_t)n);
    F.reply_len = 0;
    return n;
}

/* ---- Test ------------------------------------------------------------ */

static int failures;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        if (!(cond)) {                                                      \
            failures++;                                                     \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);            \
            fprintf(stderr, __VA_ARGS__);                                   \
            fprintf(stderr, "\n");                                          \
        }                                                                   \
    } while (0)

int main(void) {
    static int dummy;
    it930x_dev_t *dev = it930x_open((usbq_dev_t *)&dummy);
    CHECK(dev != NULL, "open");
    if (!dev) return 1;

    for (int port = 0; port < 2; port++) {
        const uint16_t en = (uint16_t)(0xda4c + port);

        /* Clean start: enable is the last register written. */
        memset(F.regs, 0, sizeof(F.regs));
        F.fail_at = 0;
        int base = F.cmds;
        CHECK(it930x_ts_port_start(dev, port) == 0, "start port %d", port);
        const int n = F.cmds - base;
        CHECK(F.regs[en] == 1, "port %d not enabled", port);
        CHECK(F.last_write_reg == en, "port %d: last write 0x%04x, not the enable",
              port, F.last_write_reg);
        CHECK(F.regs[0xda51 + port] == 188 && F.regs[0xda78 + port] == 0x47,
              "port %d config", port);

        CHECK(it930x_ts_port_stop(dev, port) == 0 && F.regs[en] == 0,
              "stop port %d", port);

        /* Every command of the start failing, every way. */
        for (int mode = FAULT_WRITE; mode <= FAULT_LATE; mode++) {
            for (int k = 1; k <= n; k++) {
                F.regs[en] = 0;
                F.mode = (enum fault)mode;
                F.fail_at = F.cmds + k;
                int rc = it930x_ts_port_start(dev, port);
                F.fail_at = 0;
                CHECK(rc < 0, "port %d mode %d cmd %d/%d: start returned %d",
                      port, mode, k, n, rc);
                CHECK(F.regs[en] == 0, "port %d mode %d cmd %d/%d: port left enabled",
                      port, mode, k, n);
            }
        }
    }

    /* Port already enabled, stop's own command fails: reported. */
    F.regs[0xda4c] = 1;
    F.mode = FAULT_WRITE;
    F.fail_at = F.cmds + 1;
    CHECK(it930x_ts_port_stop(dev, 0) < 0, "failed stop reported success");
    F.fail_at = 0;
    CHECK(it930x_ts_port_stop(dev, 0) == 0 && F.regs[0xda4c] == 0, "stop retry");

    /* I²C: device-side NAK and lost USB transfers are errors. */
    struct i2c_adapter *adap = it930x_get_i2c_adapter(dev, 3);
    CHECK(adap != NULL, "i2c adapter");
    if (adap) {
        u8 reg = 0x00, val = 0;
        struct i2c_msg rd[2] = {
            { .addr = 0x6e, .flags = 0,        .len = 1, .buf = &reg },
            { .addr = 0x6e, .flags = I2C_M_RD, .len = 1, .buf = &val },
        };
        u8 wbuf[2] = { 0x08, 0x01 };
        struct i2c_msg wr = { .addr = 0x6e, .flags = 0, .len = 2, .buf = wbuf };

        CHECK(i2c_transfer(adap, &wr, 1) == 1, "i2c write");
        CHECK(i2c_transfer(adap, rd, 2) == 2, "i2c write+read");
        F.i2c_nak = true;
        CHECK(i2c_transfer(adap, &wr, 1) < 0, "i2c write NAK not reported");
        CHECK(i2c_transfer(adap, rd, 2) < 0, "i2c read NAK not reported");
        F.i2c_nak = false;
        for (int mode = FAULT_WRITE; mode <= FAULT_LATE; mode++) {
            F.mode = (enum fault)mode;
            F.fail_at = F.cmds + 1;
            CHECK(i2c_transfer(adap, &wr, 1) < 0, "i2c write mode %d", mode);
            for (int k = 1; k <= 4; k++) {   /* repeated-start sequence */
                F.fail_at = F.cmds + k;
                int rc = i2c_transfer(adap, rd, 2);
                CHECK(rc < 0, "i2c write+read mode %d cmd %d returned %d", mode, k, rc);
                CHECK(F.regs[0xf424] == 0,
                      "mode %d cmd %d: repeated-start flag left set", mode, k);
            }
            F.fail_at = 0;
        }
        CHECK(i2c_transfer(adap, rd, 2) == 2, "i2c after errors");
    }

    /* Late replies, also several and of another length than the reply
     * waited for, don't put later commands out of step. */
    F.regs[0x1000] = 0xaa;
    F.regs[0x1001] = 0xbb;
    for (int n = 1; n <= 8; n++) {
        uint8_t v[2] = {0};
        F.mode = FAULT_LATE;
        for (int i = 0; i < n; i++) {
            /* Leave the earlier late replies queued. */
            int queued = F.n_late;
            CHECK(queued < 15, "late replies are never drained");
            if (queued >= 15) break;
            F.n_late = 0;
            F.fail_at = F.cmds + 1;
            CHECK(it930x_rd_regs(dev, 0x1000, v, 1 + (size_t)(i & 1)) < 0,
                  "late reply not reported as an error");
            if (queued) {
                memcpy(F.late[queued], F.late[0], sizeof(F.late[0]));
                memcpy(F.late[0], saved_late, (size_t)queued * sizeof(F.late[0]));
            }
            F.n_late = queued + 1;
            memcpy(saved_late, F.late, sizeof(F.late));
        }
        F.fail_at = 0;
        for (int i = 0; i < 3; i++) {
            uint8_t b = 0;
            int rc = it930x_rd_reg(dev, 0x1001, &b);
            CHECK(rc == 0 && b == 0xbb,
                  "%d late: command %d returned %d, value 0x%02x", n, i + 1, rc, b);
        }
    }

    it930x_close(dev);

    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("it930x TS port / I2C fault tests passed\n");
    return 0;
}
