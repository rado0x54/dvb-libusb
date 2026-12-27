/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dvb_it930x — bridge lifecycle for IT930x-based DVB USB devices.
 *
 * Open path (one device, one frontend):
 *   usbq_open → claim interface 0
 *     → it930x_open, identify (chip type 0x9306)
 *     → firmware state: cold (version 0) or warm
 *     → board.power_up:       front-end reset pulse + power GPIO
 *     → clear cascade registers
 *     → firmware download + boot (cold only; preference list,
 *                              falling through only on "not found")
 *     → it930x_setup:         I²C speed, USB output, port-0 source
 *     → board.reset_frontend: second reset pulse
 *     → board.attach (demod + tuner) → fe->ops.init (one hard-reset
 *                              retry, as the vendor does)
 *     → usbq_stream_open(EP 0x84)
 *
 * Tune: TS port off → populate dtv_property_cache → set_frontend →
 * TS port on (configured, then enabled last; rolled back on failure)
 * → flush the ring. In-flight URBs are left alone so the 188-byte
 * framing of the stream is never cut.
 *
 * Mirrors the structure of dvb_cx231xx.c; chip knowledge lives in
 * boards.c and chips/cxd2878.
 */

#include "dvb_it930x/dvb_it930x.h"
#include "dvb_it930x_priv.h"

#include "dvb_handle/dvb_debug.h"
#include "it930x/it930x.h"
#include "usbq/usbq.h"
#include <linuxdvbkpi/linuxdvbkpi.h>
#include <linux/dvb/frontend.h>
#include <linux/firmware.h>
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
        fprintf(stderr, "[dvb_it930x] " __VA_ARGS__);                          \
        fprintf(stderr, "\n");                                                 \
    } while (0)

#define IT930X_STREAM_POOL_DEPTH 16

typedef struct dvb_it930x_dev dvb_it930x_dev_t;

typedef struct dvb_it930x_frontend {
    struct dvb_frontend  *fe;
    int                   fe_init_done;
    /* The TS port may be enabled: set before any enable attempt and
     * cleared only after a successful disable, so a stop after a
     * failed start still disables the port. */
    int                   port_on;
    uint32_t              tune_count;

    usbq_stream_t        *stream;
    int                   wake_pipe[2];

    dvb_it930x_dev_t     *dev;
    dvb_frontend_handle_t handle;
} dvb_it930x_frontend_t;

struct dvb_it930x_dev {
    usbq_dev_t             *usb;            /* owned */
    int                     iface_claimed;
    it930x_dev_t           *bridge;         /* owned */
    pthread_mutex_t         bridge_lock;
    const it930x_board_t   *board;
    dvb_it930x_frontend_t   frontend;

    dvb_it930x_dev_t       *next;
};

static dvb_it930x_dev_t *g_devices = NULL;
static int               g_usbq_inited = 0;

/* ---- TS port --------------------------------------------------- */

static int port_stop(dvb_it930x_frontend_t *fe) {
    if (!fe->port_on) return 0;
    int rc = it930x_ts_port_stop(fe->dev->bridge, fe->dev->board->ts_port);
    if (rc < 0) return rc;
    fe->port_on = 0;
    return 0;
}

static int port_start(dvb_it930x_frontend_t *fe) {
    fe->port_on = 1;
    int rc = it930x_ts_port_start(fe->dev->bridge, fe->dev->board->ts_port);
    /* On failure the bridge layer already tried to disable the port;
     * port_on stays set so capture_stop / the next tune retry it. */
    return rc;
}

/* ---- Vtable thunks ----------------------------------------------- */

static int it930x_v_tune(void *state, const dvb_tune_params_t *p) {
    dvb_it930x_frontend_t *fe = state;
    if (!fe || !fe->fe || !p) return -EINVAL;
    if (!dvb_handle_supports_delsys(&fe->handle, p->delsys)) {
        ELOG("%s: delivery system %u not supported",
             fe->dev->board->name, (unsigned)p->delsys);
        return -EINVAL;
    }
    /* Reject what the demod would reject before touching anything, so
     * that a bad request leaves a running capture alone. */
    if (!fe->fe->ops.set_frontend) return -ENOSYS;
    if (p->freq_hz < fe->fe->ops.info.frequency_min_hz ||
        p->freq_hz > fe->fe->ops.info.frequency_max_hz) {
        ELOG("%s: frequency %u Hz out of range",
             fe->dev->board->name, p->freq_hz);
        return -ERANGE;
    }

    fe->tune_count++;
    DVBDBG("it930x tune#%u: delsys=%u freq=%u bw=%u",
           fe->tune_count, p->delsys, p->freq_hz, p->bandwidth_hz);

    /* Gate the TS input off so nothing from the old channel (or from
     * the demod while it reacquires) enters the stream. */
    int rc = port_stop(fe);
    if (rc < 0) {
        ELOG("%s: TS port stop failed: %d", fe->dev->board->name, rc);
        return rc;
    }

    struct dtv_frontend_properties *c = &fe->fe->dtv_property_cache;
    c->delivery_system = (enum fe_delivery_system)p->delsys;
    c->frequency       = p->freq_hz;
    /* ATSC channels are always 6 MHz wide, whatever the caller asks. */
    c->bandwidth_hz    = 6000000u;
    c->symbol_rate     = p->symbol_rate;
    c->stream_id       = NO_STREAM_ID_FILTER;
    c->modulation      = VSB_8;
    c->inversion       = INVERSION_AUTO;

    rc = fe->fe->ops.set_frontend(fe->fe);
    DVBDBG("it930x tune#%u set_frontend rc=%d", fe->tune_count, rc);
    if (rc < 0) return rc;

    rc = port_start(fe);
    DVBDBG("it930x tune#%u ts_port_start rc=%d", fe->tune_count, rc);
    if (rc < 0) return rc;

    usbq_stream_flush(fe->stream);
    return 0;
}

static int it930x_v_read_ts(void *state, void *buf, size_t len,
                            uint32_t timeout_ms) {
    dvb_it930x_frontend_t *fe = state;
    if (!fe || !buf || len == 0) return -EINVAL;
    if (!fe->stream) return 0;
    return usbq_stream_read(fe->stream, buf, len, timeout_ms);
}

static int it930x_v_get_status(void *state, dvb_status_t *out) {
    dvb_it930x_frontend_t *fe = state;
    if (out) memset(out, 0, sizeof(*out));
    if (!fe || !out || !fe->fe || !fe->fe->ops.read_status) return -EINVAL;

    enum fe_status st = 0;
    int rc = fe->fe->ops.read_status(fe->fe, &st);
    if (rc < 0) return rc;
    out->has_signal  = !!(st & FE_HAS_SIGNAL);
    out->has_carrier = !!(st & FE_HAS_CARRIER);
    out->has_viterbi = !!(st & FE_HAS_VITERBI);
    out->has_sync    = !!(st & FE_HAS_SYNC);
    out->has_lock    = !!(st & FE_HAS_LOCK);

    struct dtv_frontend_properties *c = &fe->fe->dtv_property_cache;
    if (c->cnr.len > 0 && c->cnr.stat[0].scale == FE_SCALE_DECIBEL)
        out->cnr_db_x1000 = (int32_t)c->cnr.stat[0].svalue;
    DVBDBG("it930x status: 0x%02x cnr=%d strength=%lld mdBm",
           (unsigned)st, out->cnr_db_x1000,
           c->strength.stat[0].scale == FE_SCALE_DECIBEL
               ? (long long)c->strength.stat[0].svalue : 0LL);
    return 0;
}

static int it930x_v_event_fd(void *state) {
    dvb_it930x_frontend_t *fe = state;
    return fe ? fe->wake_pipe[0] : -1;
}

static int it930x_v_capture_stop(void *state) {
    dvb_it930x_frontend_t *fe = state;
    if (!fe) return -EINVAL;
    return port_stop(fe);
}

static void it930x_v_close(void *state) {
    (void)state;   /* teardown happens in dvb_it930x_shutdown() */
}

static const dvb_engine_vtable_t k_it930x_vtable = {
    it930x_v_tune,
    it930x_v_read_ts,
    it930x_v_get_status,
    it930x_v_event_fd,
    it930x_v_capture_stop,
    it930x_v_close,
};

/* ---- Bring-up ---------------------------------------------------- */

static const it930x_board_t *find_board_by_vidpid(const char *vidpid) {
    if (!vidpid) return NULL;
    for (const it930x_board_t *b = it930x_board_table; b->name; b++) {
        for (int i = 0; b->vidpids[i]; i++) {
            if (strcmp(b->vidpids[i], vidpid) == 0) return b;
        }
    }
    return NULL;
}

static int load_firmware(dvb_it930x_dev_t *dev) {
    const it930x_board_t *b = dev->board;
    int rc = -ENOENT;
    for (int i = 0; b->firmware[i]; i++) {
        const struct firmware *fw = NULL;
        rc = request_firmware(&fw, b->firmware[i], NULL);
        if (rc == -ENOENT) {
            DVBDBG("it930x firmware %s not found", b->firmware[i]);
            continue;
        }
        if (rc < 0) {
            ELOG("%s: loading firmware %s failed: %d", b->name,
                 b->firmware[i], rc);
            return rc;
        }
        uint32_t ver = 0;
        rc = it930x_fw_download(dev->bridge, fw->data, fw->size, &ver);
        release_firmware(fw);
        if (rc < 0) {
            ELOG("%s: firmware %s download failed: %d", b->name,
                 b->firmware[i], rc);
            return rc;
        }
        ELOG("%s: firmware %s running, version %u.%u.%u.%u", b->name,
             b->firmware[i], ver >> 24, (ver >> 16) & 0xff,
             (ver >> 8) & 0xff, ver & 0xff);
        return 0;
    }
    ELOG("%s: no firmware found (tried", b->name);
    for (int i = 0; b->firmware[i]; i++) ELOG("  %s", b->firmware[i]);
    ELOG(") — set FIRMWARE_DIR");
    return rc;
}

static int bridge_bringup(dvb_it930x_dev_t *dev) {
    const it930x_board_t *b = dev->board;
    it930x_dev_t *br = dev->bridge;
    uint16_t chip_type = 0;
    uint8_t chip_ver = 0;
    uint32_t fw_ver = 0;
    int rc;

    if ((rc = it930x_identify(br, &chip_type, &chip_ver)) < 0) {
        ELOG("%s: identify failed: %d", b->name, rc);
        return rc;
    }
    if (chip_type != IT930X_CHIP_IT9303) {
        ELOG("%s: unexpected bridge chip type 0x%04x", b->name, chip_type);
        return -ENODEV;
    }
    if ((rc = it930x_fw_version(br, &fw_ver)) < 0) {
        ELOG("%s: firmware query failed: %d", b->name, rc);
        return rc;
    }
    const int warm = fw_ver != 0;
    DVBDBG("it930x chip 0x%04x ver %u, %s (fw %08x)", chip_type, chip_ver,
           warm ? "warm" : "cold", fw_ver);
    if (warm) {
        ELOG("%s: firmware already running, version %u.%u.%u.%u", b->name,
             fw_ver >> 24, (fw_ver >> 16) & 0xff, (fw_ver >> 8) & 0xff,
             fw_ver & 0xff);
        /* Keep the TS-out pins quiet while re-initialising. */
        if ((rc = it930x_wr_reg(br, 0xda05, 0x01)) < 0) return rc;
    }

    if ((rc = b->power_up(br)) < 0) {
        ELOG("%s: front-end power-up failed: %d", b->name, rc);
        return rc;
    }
    if ((rc = it930x_clear_cascade(br)) < 0) return rc;
    if (!warm && (rc = load_firmware(dev)) < 0) return rc;
    if ((rc = it930x_setup(br, b->usb_frame_bytes)) < 0) {
        ELOG("%s: bridge set-up failed: %d", b->name, rc);
        return rc;
    }
    if ((rc = b->reset_frontend(br)) < 0) {
        ELOG("%s: front-end reset failed: %d", b->name, rc);
        return rc;
    }
    /* Ignore TS-fail on all ports before the demod is touched. */
    return it930x_wr_reg(br, 0xda5a, 0x1f);
}

static int frontend_init(dvb_it930x_dev_t *dev) {
    dvb_it930x_frontend_t *fe = &dev->frontend;
    if (!fe->fe->ops.init) return 0;
    int rc = fe->fe->ops.init(fe->fe);
    if (rc < 0) {
        /* One retry after a front-end hard reset. */
        ELOG("%s: demod init failed (%d), resetting and retrying",
             dev->board->name, rc);
        rc = dev->board->reset_frontend(dev->bridge);
        if (rc == 0) rc = fe->fe->ops.init(fe->fe);
        if (rc < 0) {
            ELOG("%s: demod init failed: %d", dev->board->name, rc);
            return rc;
        }
    }
    fe->fe_init_done = 1;
    return 0;
}

static int frontend_open(dvb_it930x_dev_t *dev) {
    dvb_it930x_frontend_t *fe = &dev->frontend;
    fe->dev          = dev;
    fe->wake_pipe[0] = -1;
    fe->wake_pipe[1] = -1;

    if (pipe(fe->wake_pipe) < 0) return -errno;
    fcntl(fe->wake_pipe[0], F_SETFL,
          fcntl(fe->wake_pipe[0], F_GETFL) | O_NONBLOCK);
    fcntl(fe->wake_pipe[1], F_SETFL,
          fcntl(fe->wake_pipe[1], F_GETFL) | O_NONBLOCK);

    int rc = dev->board->attach(dev->bridge, &fe->fe);
    if (rc < 0) {
        ELOG("%s: board attach failed: %d", dev->board->name, rc);
        return rc;
    }
    if ((rc = frontend_init(dev)) < 0) return rc;

    usbq_stream_cfg_t scfg = {
        .endpoint   = IT930X_EP_TS,
        .buf_size   = dev->board->usb_frame_bytes,
        .pool_depth = IT930X_STREAM_POOL_DEPTH,
        .wake_fd    = fe->wake_pipe[1],
    };
    fe->stream = usbq_stream_open(dev->usb, &scfg);
    if (!fe->stream) {
        ELOG("%s: usbq_stream_open(ep=0x%02x) failed",
             dev->board->name, IT930X_EP_TS);
        return -EIO;
    }

    fe->handle.display_name           = strdup(dev->board->name);
    fe->handle.ops                    = &k_it930x_vtable;
    fe->handle.engine_state           = fe;
    fe->handle.bridge_lock            = &dev->bridge_lock;
    fe->handle.supported_delsys       = dev->board->supported_delsys;
    fe->handle.supported_delsys_count = dev->board->supported_delsys_count;
    (void)usbq_get_bus_devaddr(dev->usb, &fe->handle.bus_number,
                               &fe->handle.device_address);
    return 0;
}

static void frontend_teardown(dvb_it930x_frontend_t *fe) {
    if (fe->dev && fe->dev->bridge) (void)port_stop(fe);
    if (fe->stream) {
        usbq_stream_close(fe->stream);
        fe->stream = NULL;
    }
    if (fe->fe) {
        if (fe->fe_init_done && fe->fe->ops.sleep)
            (void)fe->fe->ops.sleep(fe->fe);
        if (fe->fe->ops.release) fe->fe->ops.release(fe->fe);
        fe->fe = NULL;
    }
    fe->fe_init_done = 0;
    if (fe->wake_pipe[1] >= 0) { close(fe->wake_pipe[1]); fe->wake_pipe[1] = -1; }
    if (fe->wake_pipe[0] >= 0) { close(fe->wake_pipe[0]); fe->wake_pipe[0] = -1; }
    free((void *)fe->handle.display_name);
    fe->handle.display_name = NULL;
}

static void dev_free(dvb_it930x_dev_t *dev) {
    if (dev->frontend.dev) frontend_teardown(&dev->frontend);
    if (dev->bridge) it930x_close(dev->bridge);
    if (dev->usb) {
        if (dev->iface_claimed) usbq_release_interface(dev->usb, IT930X_IFACE);
        usbq_close(dev->usb);
    }
    pthread_mutex_destroy(&dev->bridge_lock);
    free(dev);
}

/* Takes ownership of `usb` (opened, not yet claimed). */
static int open_device_from_usb(const it930x_board_t *board, usbq_dev_t *usb,
                                dvb_frontend_handle_t **out_handles,
                                int max_out) {
    if (max_out < 1) {
        usbq_close(usb);
        return 0;
    }
    dvb_it930x_dev_t *dev = calloc(1, sizeof(*dev));
    if (!dev) {
        usbq_close(usb);
        return 0;
    }
    pthread_mutex_init(&dev->bridge_lock, NULL);
    dev->usb   = usb;
    dev->board = board;

    (void)usbq_disconnect_kernel_driver(usb);
    int rc = usbq_claim_interface(usb, IT930X_IFACE);
    if (rc < 0) {
        ELOG("%s: usbq_claim_interface(%d) failed: %d",
             board->name, IT930X_IFACE, rc);
        goto fail;
    }
    dev->iface_claimed = 1;

    dev->bridge = it930x_open(usb);
    if (!dev->bridge) goto fail;
    if (bridge_bringup(dev) < 0) goto fail;
    if (frontend_open(dev) < 0) goto fail;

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

int dvb_it930x_open(const char *vidpid,
                    dvb_frontend_handle_t **handles, int max) {
    if (!vidpid || !handles || max <= 0) return 0;
    if (ensure_usbq() < 0) return 0;
    const it930x_board_t *board = find_board_by_vidpid(vidpid);
    if (!board) {
        ELOG("no it930x board record for %s", vidpid);
        return 0;
    }
    usbq_dev_t *usb = usbq_open(vidpid);
    if (!usb) return 0;
    return open_device_from_usb(board, usb, handles, max);
}

int dvb_it930x_open_by_addr(uint8_t bus_number, uint8_t device_address,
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
    const it930x_board_t *board = find_board_by_vidpid(vidpid);
    if (!board) {
        ELOG("no it930x board record for %s @ bus %u devaddr %u",
             vidpid, (unsigned)bus_number, (unsigned)device_address);
        usbq_close(usb);
        return 0;
    }
    return open_device_from_usb(board, usb, handles, max);
}

int dvb_it930x_discover_all(dvb_frontend_handle_t **handles, int max) {
    if (!handles || max <= 0) return 0;
    if (ensure_usbq() < 0) return 0;
    int published = 0;
    for (const it930x_board_t *b = it930x_board_table; b->name; b++) {
        for (int i = 0; b->vidpids[i] && published < max; i++) {
            /* Open by address: opening by VID:PID always returns the
             * first match, which hides further identical sticks. */
            usbq_device_info_t devs[16];
            int dn = usbq_enumerate(b->vidpids[i], devs,
                                    (int)(sizeof(devs) / sizeof(devs[0])));
            for (int k = 0; k < dn && published < max; k++) {
                published += dvb_it930x_open_by_addr(
                    devs[k].bus_number, devs[k].device_address,
                    &handles[published], max - published);
            }
        }
    }
    return published;
}

const dvb_supported_board_t *dvb_it930x_supported_boards(int *count_out) {
    static dvb_supported_board_t cache[16];
    static int                   cache_count = -1;
    if (cache_count < 0) {
        int n = 0;
        for (const it930x_board_t *b = it930x_board_table;
             b->name && n < (int)(sizeof(cache) / sizeof(cache[0])); b++) {
            cache[n].bridge        = "it930x";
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

int dvb_it930x_scan_present(dvb_present_board_t *out, int max) {
    if (!out || max <= 0) return 0;
    int n = 0;
    for (const it930x_board_t *b = it930x_board_table;
         b->name && n < max; b++) {
        for (int i = 0; b->vidpids[i] && n < max; i++) {
            usbq_device_info_t devs[16];
            int dn = usbq_enumerate(b->vidpids[i], devs,
                                    (int)(sizeof(devs) / sizeof(devs[0])));
            for (int k = 0; k < dn && n < max; k++) {
                out[n].bridge         = "it930x";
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

void dvb_it930x_shutdown(void) {
    while (g_devices) {
        dvb_it930x_dev_t *dev = g_devices;
        g_devices = dev->next;
        dev_free(dev);
    }
    if (g_usbq_inited) {
        usbq_shutdown();
        g_usbq_inited = 0;
    }
}
