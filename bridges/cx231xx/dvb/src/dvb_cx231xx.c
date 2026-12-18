/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dvb_cx231xx — bridge lifecycle for cx231xx-based DVB USB devices.
 *
 * Open path (one device, one frontend):
 *   usbq_open → claim TS interface (2), alt 0 (bulk)
 *     → cx231xx_open
 *     → pre_card_setup:  tuner GPIO out/high, SIF GPIO out
 *     → dev_init subset: power mode ANALOG_TV (upstream's probe-time
 *                        default; the 955Q never leaves it — its
 *                        set_mode(DIGITAL) is a no-op), ctrl-pin status
 *     → dvb_init:        demod reset, board.attach (demod + tuner)
 *     → fe->ops.init / tuner_ops.init
 *     → usbq_stream_open(EP 0x81)
 *
 * Tune: populate dtv_property_cache → set_frontend → flush ring →
 * TS1 capture on (first time only).
 *
 * Mirrors the structure of dvb_em28xx.c; chip knowledge lives in
 * boards.c.
 */

#include "dvb_cx231xx/dvb_cx231xx.h"
#include "dvb_cx231xx_priv.h"

#include "dvb_handle/dvb_debug.h"
#include "cx231xx/cx231xx.h"
#include "usbq/usbq.h"
#include <linuxdvbkpi/linuxdvbkpi.h>
#include <linux/dvb/frontend.h>
#include <linux/i2c.h>
#include <media/dvb_frontend.h>

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ELOG(...)                                                              \
    do {                                                                       \
        fprintf(stderr, "[dvb_cx231xx] " __VA_ARGS__);                         \
        fprintf(stderr, "\n");                                                 \
    } while (0)

typedef struct dvb_cx231xx_dev dvb_cx231xx_dev_t;

typedef struct dvb_cx231xx_frontend {
    struct i2c_client    *demod_client;
    struct dvb_frontend  *fe;
    struct i2c_client    *tuner_client;
    int                   demod_init_done;
    int                   tuner_init_done;
    int                   capture_on;
    uint32_t              tune_count;

    usbq_stream_t        *stream;
    int                   wake_pipe[2];

    dvb_cx231xx_dev_t    *dev;
    dvb_frontend_handle_t handle;
} dvb_cx231xx_frontend_t;

struct dvb_cx231xx_dev {
    usbq_dev_t              *usb;            /* owned */
    unsigned                 ifaces_claimed;  /* bit n = interface n */
    cx231xx_dev_t           *bridge;         /* owned */
    pthread_mutex_t          bridge_lock;
    const cx231xx_board_t   *board;
    dvb_cx231xx_frontend_t   frontend;
    int                      frontend_ready;

    dvb_cx231xx_dev_t       *next;
};

static dvb_cx231xx_dev_t *g_devices = NULL;
static int                g_usbq_inited = 0;

/* ---- Vtable thunks ----------------------------------------------- */

static int board_supports_delsys(const cx231xx_board_t *b, uint32_t delsys) {
    for (size_t i = 0; i < b->supported_delsys_count; i++) {
        if (b->supported_delsys[i] == delsys) return 1;
    }
    return 0;
}

/* The lifted LGDT3306A ignores tuner_ops.set_params' return value
 * (upstream has the check under `#if 0`) and then caches the
 * frequency, so a tuner I²C failure looks like a successful tune and
 * a retry at the same frequency is skipped entirely. The Si2157
 * records the frequency only once its tune command succeeded (and
 * zeroes it on failure), so reading it back tells us whether the
 * tuner really moved. On mismatch, put the demod to sleep — its sleep
 * op drops the cached frequency first thing — so the next tune
 * re-programs both chips. */
static int verify_tuner_frequency(dvb_cx231xx_frontend_t *fe, uint32_t want) {
    struct dvb_frontend *dfe = fe->fe;
    if (!dfe->ops.tuner_ops.get_frequency) return 0;
    u32 got = 0;
    int rc = dfe->ops.tuner_ops.get_frequency(dfe, &got);
    if (rc == 0 && got == want) return 0;
    ELOG("%s: tuner did not take %u Hz (rc=%d, reports %u Hz)",
         fe->dev->board->name, want, rc, (unsigned)got);
    if (dfe->ops.sleep) (void)dfe->ops.sleep(dfe);
    return -EIO;
}

static int cx231xx_v_tune(void *state, const dvb_tune_params_t *p) {
    dvb_cx231xx_frontend_t *fe = state;
    if (!fe || !fe->fe || !p) return -EINVAL;
    /* Reject what the board can't do rather than letting the chip
     * drivers half-configure for it (e.g. DVB-C Annex A sets the
     * Si2157 up differently from Annex B, and the demod's frequency
     * cache can then skip a following Annex B tune on the same
     * frequency). */
    if (!board_supports_delsys(fe->dev->board, p->delsys)) {
        ELOG("%s: delivery system %u not supported",
             fe->dev->board->name, (unsigned)p->delsys);
        return -EINVAL;
    }

    fe->tune_count++;
    DVBDBG("cx231xx tune#%u: delsys=%u freq=%u bw=%u sr=%u",
           fe->tune_count, p->delsys, p->freq_hz, p->bandwidth_hz,
           p->symbol_rate);

    struct dtv_frontend_properties *c = &fe->fe->dtv_property_cache;
    c->delivery_system = (enum fe_delivery_system)p->delsys;
    c->frequency       = p->freq_hz;
    /* ATSC / North-American QAM channels are always 6 MHz wide. */
    c->bandwidth_hz    = p->bandwidth_hz ? p->bandwidth_hz : 6000000u;
    c->symbol_rate     = p->symbol_rate;
    c->stream_id       = NO_STREAM_ID_FILTER;
    /* LGDT3306A picks VSB vs. QAM from `modulation`, not from
     * delivery_system: ATSC over the air is always 8-VSB; for
     * DVBC_ANNEX_B let the demod auto-detect QAM64/QAM256. */
    c->modulation      = (p->delsys == SYS_ATSC) ? VSB_8 : QAM_AUTO;
    c->inversion       = INVERSION_AUTO;

    if (!fe->fe->ops.set_frontend) return -ENOSYS;
    int rc = fe->fe->ops.set_frontend(fe->fe);
    DVBDBG("cx231xx tune#%u set_frontend rc=%d", fe->tune_count, rc);
    if (rc < 0) return rc;
    rc = verify_tuner_frequency(fe, p->freq_hz);
    if (rc < 0) return rc;

    usbq_stream_flush(fe->stream);

    if (!fe->capture_on) {
        rc = cx231xx_ts1_capture(fe->dev->bridge, 1);
        DVBDBG("cx231xx ts1_capture(1) rc=%d", rc);
        if (rc < 0) return rc;
        fe->capture_on = 1;
    }
    return 0;
}

static int cx231xx_v_read_ts(void *state, void *buf, size_t len,
                             uint32_t timeout_ms) {
    dvb_cx231xx_frontend_t *fe = state;
    if (!fe || !buf || len == 0) return -EINVAL;
    if (!fe->stream) return 0;
    return usbq_stream_read(fe->stream, buf, len, timeout_ms);
}

static int cx231xx_v_get_status(void *state, dvb_status_t *out) {
    dvb_cx231xx_frontend_t *fe = state;
    if (!fe || !out || !fe->fe || !fe->fe->ops.read_status) {
        if (out) memset(out, 0, sizeof(*out));
        return -EINVAL;
    }
    enum fe_status st = 0;
    int rc = fe->fe->ops.read_status(fe->fe, &st);
    if (rc < 0) return rc;
    out->has_signal  = !!(st & FE_HAS_SIGNAL);
    out->has_carrier = !!(st & FE_HAS_CARRIER);
    out->has_viterbi = !!(st & FE_HAS_VITERBI);
    out->has_sync    = !!(st & FE_HAS_SYNC);
    out->has_lock    = !!(st & FE_HAS_LOCK);

    out->cnr_db_x1000 = 0;
    struct dtv_frontend_properties *c = &fe->fe->dtv_property_cache;
    if (c->cnr.len > 0 && c->cnr.stat[0].scale == FE_SCALE_DECIBEL) {
        out->cnr_db_x1000 = (int32_t)c->cnr.stat[0].svalue;
    }
    DVBDBG("cx231xx status: 0x%02x cnr=%d", (unsigned)st, out->cnr_db_x1000);
    return 0;
}

static int cx231xx_v_event_fd(void *state) {
    dvb_cx231xx_frontend_t *fe = state;
    return fe ? fe->wake_pipe[0] : -1;
}

static int cx231xx_v_capture_stop(void *state) {
    dvb_cx231xx_frontend_t *fe = state;
    if (!fe) return -EINVAL;
    if (!fe->capture_on) return 0;
    int rc = cx231xx_ts1_capture(fe->dev->bridge, 0);
    if (rc < 0) return rc;
    fe->capture_on = 0;
    return 0;
}

static void cx231xx_v_close(void *state) {
    (void)state;   /* teardown happens in dvb_cx231xx_shutdown() */
}

static const dvb_engine_vtable_t k_cx231xx_vtable = {
    cx231xx_v_tune,
    cx231xx_v_read_ts,
    cx231xx_v_get_status,
    cx231xx_v_event_fd,
    cx231xx_v_capture_stop,
    cx231xx_v_close,
};

/* ---- Bring-up ---------------------------------------------------- */

static const cx231xx_board_t *find_board_by_vidpid(const char *vidpid) {
    if (!vidpid) return NULL;
    for (const cx231xx_board_t *b = cx231xx_board_table; b->name; b++) {
        for (int i = 0; b->vidpids[i]; i++) {
            if (strcmp(b->vidpids[i], vidpid) == 0) return b;
        }
    }
    return NULL;
}

/* Bridge-side bring-up (pre_card_setup + dev_init subset). */
static int bridge_bringup(dvb_cx231xx_dev_t *dev) {
    const cx231xx_board_t *b = dev->board;
    cx231xx_dev_t *br = dev->bridge;
    int rc;

    if (b->tuner_gpio_bit >= 0) {
        if ((rc = cx231xx_gpio_set_direction(br, b->tuner_gpio_bit, 1)) < 0) return rc;
        if ((rc = cx231xx_gpio_set_value    (br, b->tuner_gpio_bit, 1)) < 0) return rc;
    }
    if (b->tuner_sif_gpio >= 0) {
        if ((rc = cx231xx_gpio_set_direction(br, b->tuner_sif_gpio, 1)) < 0) return rc;
    }

    if ((rc = cx231xx_set_power_mode(br, CX231XX_AVMODE_ANALOG_TV)) < 0) {
        ELOG("%s: set_power_mode failed: %d", b->name, rc);
        return rc;
    }
    /* PIN_CTRL lives in the analog video block (master 0, 0x88). The
     * Xbox One Digital TV Tuner OEM variant of the 955Q has no video
     * block on that bus at all (the read stalls the control pipe), and
     * the digital path doesn't depend on it — so a failure here is
     * logged, not fatal. Upstream would abort probe on such a unit. */
    if ((rc = cx231xx_init_ctrl_pin_status(br, b->ctl_pin_status_mask)) < 0) {
        DVBDBG("cx231xx %s: init_ctrl_pin_status failed (%d) — no analog "
               "video block, continuing", b->name, rc);
    }

    /* dvb_init: set_mode(DIGITAL) is a no-op for this board family,
     * then the demod gets reset before attach. */
    if ((rc = cx231xx_demod_reset(br)) < 0) {
        ELOG("%s: demod_reset failed: %d", b->name, rc);
        return rc;
    }
    return 0;
}

static int frontend_open(dvb_cx231xx_dev_t *dev) {
    dvb_cx231xx_frontend_t *fe = &dev->frontend;
    fe->dev          = dev;
    fe->wake_pipe[0] = -1;
    fe->wake_pipe[1] = -1;

    if (pipe(fe->wake_pipe) < 0) return -errno;
    fcntl(fe->wake_pipe[0], F_SETFL,
          fcntl(fe->wake_pipe[0], F_GETFL) | O_NONBLOCK);
    fcntl(fe->wake_pipe[1], F_SETFL,
          fcntl(fe->wake_pipe[1], F_GETFL) | O_NONBLOCK);

    int rc = dev->board->attach(dev->bridge, &fe->demod_client, &fe->fe,
                                &fe->tuner_client);
    if (rc < 0) {
        ELOG("%s: board attach failed: %d", dev->board->name, rc);
        return rc;
    }

    if (fe->fe->ops.init) {
        rc = fe->fe->ops.init(fe->fe);
        if (rc < 0) {
            ELOG("%s: demod init failed: %d", dev->board->name, rc);
            return rc;
        }
        fe->demod_init_done = 1;
    }
    if (fe->fe->ops.tuner_ops.init) {
        rc = fe->fe->ops.tuner_ops.init(fe->fe);
        if (rc < 0) {
            ELOG("%s: tuner init failed: %d", dev->board->name, rc);
            return rc;
        }
        fe->tuner_init_done = 1;
    }

    usbq_stream_cfg_t scfg = {
        .endpoint = CX231XX_TS1_EP,
        .wake_fd  = fe->wake_pipe[1],
    };
    fe->stream = usbq_stream_open(dev->usb, &scfg);
    if (!fe->stream) {
        ELOG("%s: usbq_stream_open(ep=0x%02x) failed",
             dev->board->name, CX231XX_TS1_EP);
        return -EIO;
    }

    fe->handle.display_name           = strdup(dev->board->name);
    fe->handle.ops                    = &k_cx231xx_vtable;
    fe->handle.engine_state           = fe;
    fe->handle.bridge_lock            = &dev->bridge_lock;
    fe->handle.supported_delsys       = dev->board->supported_delsys;
    fe->handle.supported_delsys_count = dev->board->supported_delsys_count;
    (void)usbq_get_bus_devaddr(dev->usb, &fe->handle.bus_number,
                               &fe->handle.device_address);
    return 0;
}

static void frontend_teardown(dvb_cx231xx_frontend_t *fe) {
    if (!fe) return;
    if (fe->capture_on && fe->dev && fe->dev->bridge) {
        cx231xx_ts1_capture(fe->dev->bridge, 0);
        fe->capture_on = 0;
    }
    if (fe->stream) {
        usbq_stream_close(fe->stream);
        fe->stream = NULL;
    }
    if (fe->fe) {
        if (fe->tuner_init_done && fe->fe->ops.tuner_ops.sleep)
            (void)fe->fe->ops.tuner_ops.sleep(fe->fe);
        if (fe->demod_init_done && fe->fe->ops.sleep)
            (void)fe->fe->ops.sleep(fe->fe);
    }
    if (fe->tuner_client) i2c_unregister_device(fe->tuner_client);
    if (fe->demod_client) i2c_unregister_device(fe->demod_client);
    fe->tuner_client = NULL;
    fe->demod_client = NULL;
    fe->fe = NULL;
    if (fe->wake_pipe[1] >= 0) { close(fe->wake_pipe[1]); fe->wake_pipe[1] = -1; }
    if (fe->wake_pipe[0] >= 0) { close(fe->wake_pipe[0]); fe->wake_pipe[0] = -1; }
    free((void *)fe->handle.display_name);
    fe->handle.display_name = NULL;
}

/* Interfaces we claim, in order.
 *
 *   1 — the AV/control interface. Linux's cx231xx driver binds here
 *       (cx231xx_usb_probe rejects every other ifnum) and drives the
 *       whole bridge from it, even though the TS endpoint sits on
 *       interface 2. libusb's auto-detach (enabled by usbq) only
 *       detaches the kernel driver from interfaces we claim, so
 *       claiming 1 is what actually gets the kernel driver out of the
 *       way; claiming only 2 would leave it bound and competing for
 *       the bridge. Released (and the driver re-attached) on close.
 *   2 — TS1 (bulk EP 0x81), needed for the stream URBs.
 *
 * Interface 0 (IR, mceusb upstream) is left alone. */
static const int    k_claim_ifaces[]  = { 1, CX231XX_TS1_IFACE };
static const size_t k_claim_ifaces_n  =
    sizeof(k_claim_ifaces) / sizeof(k_claim_ifaces[0]);

static void dev_free(dvb_cx231xx_dev_t *dev) {
    if (dev->frontend_ready || dev->frontend.dev) frontend_teardown(&dev->frontend);
    if (dev->bridge) cx231xx_close(dev->bridge);
    if (dev->usb) {
        for (int i = (int)k_claim_ifaces_n - 1; i >= 0; i--) {
            if (dev->ifaces_claimed & (1u << k_claim_ifaces[i]))
                usbq_release_interface(dev->usb, k_claim_ifaces[i]);
        }
        usbq_close(dev->usb);
    }
    pthread_mutex_destroy(&dev->bridge_lock);
    free(dev);
}

/* Takes ownership of `usb` (opened, not yet claimed). */
static int open_device_from_usb(const cx231xx_board_t *board, usbq_dev_t *usb,
                                dvb_frontend_handle_t **out_handles,
                                int max_out) {
    if (max_out < 1) {
        usbq_close(usb);
        return 0;
    }
    dvb_cx231xx_dev_t *dev = calloc(1, sizeof(*dev));
    if (!dev) {
        usbq_close(usb);
        return 0;
    }
    pthread_mutex_init(&dev->bridge_lock, NULL);
    dev->usb   = usb;
    dev->board = board;

    (void)usbq_disconnect_kernel_driver(usb);
    for (size_t i = 0; i < k_claim_ifaces_n; i++) {
        int rc = usbq_claim_interface(usb, k_claim_ifaces[i]);
        if (rc < 0) {
            ELOG("%s: usbq_claim_interface(%d) failed: %d",
                 board->name, k_claim_ifaces[i], rc);
            goto fail;
        }
        dev->ifaces_claimed |= 1u << k_claim_ifaces[i];
    }
    /* Upstream (bulk mode): cx231xx_set_alt_setting(INDEX_TS1, 0). */
    if (usbq_set_interface(usb, CX231XX_TS1_IFACE, 0) < 0) {
        ELOG("%s: set_interface(%d, 0) failed", board->name, CX231XX_TS1_IFACE);
        goto fail;
    }

    dev->bridge = cx231xx_open(usb);
    if (!dev->bridge) goto fail;
    if (bridge_bringup(dev) < 0) goto fail;
    if (frontend_open(dev) < 0) goto fail;
    dev->frontend_ready = 1;

    out_handles[0] = &dev->frontend.handle;
    dev->next = g_devices;
    g_devices = dev;
    ELOG("%s: 1 frontend ready", board->name);
    return 1;

fail:
    dev_free(dev);
    return 0;
}

static int ensure_usbq(void) {
    if (!g_usbq_inited) {
        if (usbq_init() != 0) return -1;
        g_usbq_inited = 1;
    }
    return 0;
}

/* ---- Public API -------------------------------------------------- */

int dvb_cx231xx_open(const char *vidpid,
                     dvb_frontend_handle_t **handles, int max) {
    if (!vidpid || !handles || max <= 0) return 0;
    if (ensure_usbq() < 0) return 0;
    const cx231xx_board_t *board = find_board_by_vidpid(vidpid);
    if (!board) {
        ELOG("no cx231xx board record for %s", vidpid);
        return 0;
    }
    usbq_dev_t *usb = usbq_open(vidpid);
    if (!usb) return 0;
    return open_device_from_usb(board, usb, handles, max);
}

int dvb_cx231xx_open_by_addr(uint8_t bus_number, uint8_t device_address,
                             dvb_frontend_handle_t **handles, int max) {
    if (!handles || max <= 0) return 0;
    if (ensure_usbq() < 0) return 0;

    usbq_dev_t *usb = usbq_open_by_addr(bus_number, device_address);
    if (!usb) return 0;

    uint16_t vid = 0, pid = 0;
    if (usbq_get_vidpid(usb, &vid, &pid) != 0) {
        usbq_close(usb);
        return 0;
    }
    char vidpid[16];
    snprintf(vidpid, sizeof(vidpid), "%04x:%04x", vid, pid);
    const cx231xx_board_t *board = find_board_by_vidpid(vidpid);
    if (!board) {
        ELOG("no cx231xx board record for %s @ bus %u devaddr %u",
             vidpid, (unsigned)bus_number, (unsigned)device_address);
        usbq_close(usb);
        return 0;
    }
    return open_device_from_usb(board, usb, handles, max);
}

int dvb_cx231xx_discover_all(dvb_frontend_handle_t **handles, int max) {
    if (!handles || max <= 0) return 0;
    if (ensure_usbq() < 0) return 0;
    int published = 0;
    for (const cx231xx_board_t *b = cx231xx_board_table; b->name; b++) {
        for (int i = 0; b->vidpids[i] && published < max; i++) {
            usbq_dev_t *usb = usbq_open(b->vidpids[i]);
            if (!usb) continue;
            published += open_device_from_usb(b, usb, &handles[published],
                                               max - published);
        }
    }
    return published;
}

const dvb_supported_board_t *dvb_cx231xx_supported_boards(int *count_out) {
    static dvb_supported_board_t cache[16];
    static int                   cache_count = -1;
    if (cache_count < 0) {
        int n = 0;
        for (const cx231xx_board_t *b = cx231xx_board_table;
             b->name && n < (int)(sizeof(cache) / sizeof(cache[0])); b++) {
            cache[n].bridge        = "cx231xx";
            cache[n].name          = b->name;
            cache[n].vidpids       = b->vidpids;
            cache[n].num_frontends = 1;
            n++;
        }
        cache_count = n;
    }
    if (count_out) *count_out = cache_count;
    return cache;
}

int dvb_cx231xx_scan_present(dvb_present_board_t *out, int max) {
    if (!out || max <= 0) return 0;
    /* usbq_enumerate manages its own libusb-context reference. */
    int n = 0;
    for (const cx231xx_board_t *b = cx231xx_board_table;
         b->name && n < max; b++) {
        for (int i = 0; b->vidpids[i] && n < max; i++) {
            usbq_device_info_t devs[16];
            int dn = usbq_enumerate(b->vidpids[i], devs,
                                    (int)(sizeof(devs) / sizeof(devs[0])));
            for (int k = 0; k < dn && n < max; k++) {
                out[n].bridge         = "cx231xx";
                out[n].name           = b->name;
                out[n].vidpid         = b->vidpids[i];
                out[n].num_frontends  = 1;
                out[n].bus_number     = devs[k].bus_number;
                out[n].device_address = devs[k].device_address;
                n++;
            }
        }
    }
    return n;
}

void dvb_cx231xx_shutdown(void) {
    while (g_devices) {
        dvb_cx231xx_dev_t *dev = g_devices;
        g_devices = dev->next;
        dev_free(dev);
    }
    if (g_usbq_inited) {
        usbq_shutdown();
        g_usbq_inited = 0;
    }
}
