/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * usbq — libusb wrapper. Single-file implementation: the device
 * surface (open/claim/control/bulk_read/bulk_write) plus the async
 * streaming layer (URB pool + ring buffer + wake_fd) all live here
 * because there's only one backend and the URB completion handler
 * pushes directly into the ring (no dispatcher indirection).
 *
 * The libusb event-handling thread is a singleton, refcounted by the
 * number of open async streams. First stream_open spawns it; last
 * stream_close joins it. Sync transfers don't need it (libusb drives
 * its own events on the calling thread for those).
 */

#include "usbq/usbq.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <libusb.h>

/* ---- library lifecycle ------------------------------------------- *
 *
 * usbq_init / usbq_shutdown are refcounted because multiple DVB
 * engines (em28xx, dib0700, …) each call them independently as part
 * of their own discover/shutdown lifecycle. Without the refcount,
 * the first engine to tear down would call libusb_exit() while
 * other engines still hold open device handles — libusb's darwin
 * backend then logs "device still referenced at libusb_exit" and
 * asserts inside its pthread_mutex_destroy() pass.
 *
 * Mutex around the counter so multi-threaded consumers (engine
 * threads, status pollers) don't race on the 0↔1 transitions that
 * call into libusb_init/exit.
 *
 * Ownership: every usbq_init() is paired with exactly one
 * usbq_shutdown(). Inside usbq that means an open usbq_dev_t holds
 * one reference from usbq_open*() until usbq_close(), and
 * usbq_enumerate() holds one only for the duration of the call. So
 * the context outlives every open handle, and is freed once the last
 * engine has shut down and the last handle is closed. */

static libusb_context *g_ctx;
static int             g_init_refcount;
static pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;

int usbq_init(void) {
    pthread_mutex_lock(&g_init_lock);
    int rc = 0;
    if (g_init_refcount == 0) {
        rc = libusb_init(&g_ctx);
        if (rc != 0) {
            pthread_mutex_unlock(&g_init_lock);
            return rc;
        }
    }
    g_init_refcount++;
    pthread_mutex_unlock(&g_init_lock);
    return 0;
}

void usbq_shutdown(void) {
    pthread_mutex_lock(&g_init_lock);
    if (g_init_refcount == 0) {
        pthread_mutex_unlock(&g_init_lock);
        return;
    }
    if (--g_init_refcount == 0 && g_ctx) {
        libusb_exit(g_ctx);
        g_ctx = NULL;
    }
    pthread_mutex_unlock(&g_init_lock);
}

/* ---- per-device state -------------------------------------------- */

struct usbq_dev {
    libusb_device_handle           *handle;
    libusb_device                  *device;
    struct libusb_device_descriptor desc;
    int                             auto_detach;
};

static int parse_vidpid(const char *path, uint16_t *vid_out, uint16_t *pid_out) {
    unsigned vid = 0, pid = 0;
    char extra = 0;
    if (!path) return -1;
    int n = sscanf(path, "%x:%x%c", &vid, &pid, &extra);
    if ((n != 2 && !(n == 3 && extra == '\0')) ||
        vid > 0xFFFF || pid > 0xFFFF) {
        return -1;
    }
    *vid_out = (uint16_t)vid;
    *pid_out = (uint16_t)pid;
    return 0;
}

/* Wrap an opened libusb_device_handle into a usbq_dev_t. Takes
 * ownership of `h` — closes it on failure. */
static usbq_dev_t *usbq_dev_wrap(libusb_device_handle *h) {
    usbq_dev_t *d = calloc(1, sizeof(*d));
    if (!d) { libusb_close(h); return NULL; }
    d->handle = h;
    d->device = libusb_get_device(h);
    if (libusb_get_device_descriptor(d->device, &d->desc) != 0) {
        libusb_close(h);
        free(d);
        return NULL;
    }
    int rc = libusb_set_auto_detach_kernel_driver(h, 1);
    d->auto_detach = (rc == 0);
    return d;
}

usbq_dev_t *usbq_open(const char *vidpid) {
    uint16_t vid, pid;
    if (parse_vidpid(vidpid, &vid, &pid) != 0) return NULL;
    if (usbq_init() != 0) return NULL;

    libusb_device_handle *h =
        libusb_open_device_with_vid_pid(g_ctx, vid, pid);
    usbq_dev_t *d = h ? usbq_dev_wrap(h) : NULL;
    if (!d) usbq_shutdown();       /* no handle to carry the reference */
    return d;
}

usbq_dev_t *usbq_open_by_addr(uint8_t bus, uint8_t devaddr) {
    if (usbq_init() != 0) return NULL;

    libusb_device **list;
    ssize_t n = libusb_get_device_list(g_ctx, &list);
    if (n < 0) {
        usbq_shutdown();
        return NULL;
    }

    libusb_device_handle *h = NULL;
    for (ssize_t i = 0; i < n; i++) {
        if (libusb_get_bus_number    (list[i]) != bus    ) continue;
        if (libusb_get_device_address(list[i]) != devaddr) continue;
        if (libusb_open(list[i], &h) != 0) h = NULL;
        break;
    }
    libusb_free_device_list(list, 1);
    usbq_dev_t *d = h ? usbq_dev_wrap(h) : NULL;
    if (!d) usbq_shutdown();       /* no handle to carry the reference */
    return d;
}

int usbq_get_vidpid(usbq_dev_t *d, uint16_t *vid_out, uint16_t *pid_out) {
    if (!d) return -EINVAL;
    if (vid_out) *vid_out = d->desc.idVendor;
    if (pid_out) *pid_out = d->desc.idProduct;
    return 0;
}

int usbq_get_bus_devaddr(usbq_dev_t *d, uint8_t *bus_out, uint8_t *devaddr_out) {
    if (!d || !d->device) return -EINVAL;
    if (bus_out)     *bus_out     = libusb_get_bus_number    (d->device);
    if (devaddr_out) *devaddr_out = libusb_get_device_address(d->device);
    return 0;
}

void usbq_close(usbq_dev_t *d) {
    if (!d) return;
    if (d->handle) libusb_close(d->handle);
    free(d);
    usbq_shutdown();               /* reference taken in usbq_open*() */
}

int usbq_reset(usbq_dev_t *d) {
    return d ? libusb_reset_device(d->handle) : -EINVAL;
}

int usbq_enumerate(const char *vidpid, usbq_device_info_t *out, int max) {
    if (!out || max <= 0) return -EINVAL;
    uint16_t want_vid = 0, want_pid = 0;
    int filter = 0;
    if (vidpid) {
        if (parse_vidpid(vidpid, &want_vid, &want_pid) != 0) return -EINVAL;
        filter = 1;
    }
    if (usbq_init() != 0) return -EIO;

    libusb_device **list;
    ssize_t n = libusb_get_device_list(g_ctx, &list);
    if (n < 0) {
        usbq_shutdown();
        return (int)n;
    }

    int written = 0;
    for (ssize_t i = 0; i < n && written < max; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0) continue;
        if (filter && (desc.idVendor != want_vid || desc.idProduct != want_pid))
            continue;
        snprintf(out[written].vidpid, sizeof(out[written].vidpid),
                 "%04x:%04x", desc.idVendor, desc.idProduct);
        out[written].bus_number     = libusb_get_bus_number(list[i]);
        out[written].device_address = libusb_get_device_address(list[i]);
        written++;
    }
    libusb_free_device_list(list, 1);
    usbq_shutdown();
    return written;
}

/* ---- descriptor probes ------------------------------------------- */

int usbq_get_device_descriptor(usbq_dev_t *d, void *out, size_t len) {
    if (!d) return -EINVAL;
    return libusb_control_transfer(d->handle,
        LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_STANDARD |
        LIBUSB_RECIPIENT_DEVICE,
        LIBUSB_REQUEST_GET_DESCRIPTOR,
        (uint16_t)(LIBUSB_DT_DEVICE << 8) | 0,
        0, out, (uint16_t)len, 1000);
}

int usbq_get_configspace(usbq_dev_t *d, void *out, size_t len) {
    if (!d) return -EINVAL;
    return libusb_control_transfer(d->handle,
        LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_STANDARD |
        LIBUSB_RECIPIENT_DEVICE,
        LIBUSB_REQUEST_GET_DESCRIPTOR,
        (uint16_t)(LIBUSB_DT_CONFIG << 8) | 0,
        0, out, (uint16_t)len, 1000);
}

int usbq_get_string_descriptor_ascii(usbq_dev_t *d, uint8_t index,
                                     char *out, size_t len) {
    if (!d) return -EINVAL;
    if (len == 0) return LIBUSB_ERROR_INVALID_PARAM;
    if (index == 0) { out[0] = '\0'; return 0; }
    int rc = libusb_get_string_descriptor_ascii(
        d->handle, index, (unsigned char *)out, (int)len);
    if (rc < 0) out[0] = '\0';
    return rc;
}

/* ---- interface management ---------------------------------------- */

int usbq_claim_interface(usbq_dev_t *d, int iface) {
    return d ? libusb_claim_interface(d->handle, iface) : -EINVAL;
}

int usbq_release_interface(usbq_dev_t *d, int iface) {
    return d ? libusb_release_interface(d->handle, iface) : -EINVAL;
}

int usbq_set_interface(usbq_dev_t *d, int iface, int alt) {
    return d ? libusb_set_interface_alt_setting(d->handle, iface, alt)
             : -EINVAL;
}

int usbq_disconnect_kernel_driver(usbq_dev_t *d) {
    if (!d) return -EINVAL;
    if (d->auto_detach) return 0;
    int rc = libusb_kernel_driver_active(d->handle, 0);
    if (rc == 1) {
        return libusb_detach_kernel_driver(d->handle, 0);
    }
    return 0;
}

/* ---- sync transfers ---------------------------------------------- */

int usbq_control(usbq_dev_t *d,
                 uint8_t bmRequestType, uint8_t bRequest,
                 uint16_t wValue, uint16_t wIndex,
                 void *buf, uint16_t wLength,
                 uint32_t timeout_ms) {
    if (!d) return -EINVAL;
    return libusb_control_transfer(d->handle,
        bmRequestType, bRequest, wValue, wIndex,
        (unsigned char *)buf, wLength, timeout_ms);
}

int usbq_bulk_read(usbq_dev_t *d, uint8_t ep,
                   void *buf, size_t len, uint32_t timeout_ms) {
    if (!d) return -EINVAL;
    if (len > INT32_MAX) return LIBUSB_ERROR_INVALID_PARAM;
    int actual = 0;
    int rc = libusb_bulk_transfer(d->handle, ep,
        (unsigned char *)buf, (int)len, &actual, timeout_ms);
    if (rc < 0 && rc != LIBUSB_ERROR_TIMEOUT) return rc;
    return actual;
}

int usbq_bulk_write(usbq_dev_t *d, uint8_t ep,
                    const void *buf, size_t len, uint32_t timeout_ms) {
    if (!d) return -EINVAL;
    if (len > INT32_MAX) return LIBUSB_ERROR_INVALID_PARAM;
    int actual = 0;
    int rc = libusb_bulk_transfer(d->handle, ep,
        (unsigned char *)(uintptr_t)buf, (int)len, &actual, timeout_ms);
    if (rc < 0 && rc != LIBUSB_ERROR_TIMEOUT) return rc;
    return actual;
}

int usbq_request_access(usbq_dev_t *d) {
    (void)d;
    return 0;
}

/* ---- async streaming: singleton event thread + URB pool ---------- */

/* Lifecycle of the event worker, all fields under `mu` except `stop`
 * (read lock-free by the worker):
 *
 *   refcount  — holders (open streams + hotplug).
 *   alive     — a worker thread exists and has not been joined.
 *   joining   — the last holder dropped out and is joining the worker
 *               with `mu` released (the join can take up to one
 *               libusb poll interval, ~100 ms).
 *
 * usbq_evt_acquire must not start a new worker while a join is in
 * flight: it would reset `stop` under the old worker, and the
 * releaser would then clear `alive` for the *new* worker, so the new
 * worker's own release skips its join and it keeps polling a context
 * that the final usbq_shutdown() destroys. Acquire therefore waits on
 * `joined` until the previous join has finished. */
static struct {
    pthread_mutex_t mu;
    pthread_cond_t  joined;
    pthread_t       tid;
    int             refcount;
    int             alive;
    int             joining;
    int             stop;
} g_evt = { .mu = PTHREAD_MUTEX_INITIALIZER, .joined = PTHREAD_COND_INITIALIZER };

static void *evt_thread_main(void *unused) {
    (void)unused;
    while (!__atomic_load_n(&g_evt.stop, __ATOMIC_ACQUIRE)) {
        struct timeval tv = { 0, 100 * 1000 };
        (void)libusb_handle_events_timeout_completed(g_ctx, &tv, NULL);
    }
    return NULL;
}

struct libusb_context *usbq_libusb_context(void) {
    return g_ctx;
}

int usbq_evt_acquire(void) {
    pthread_mutex_lock(&g_evt.mu);
    while (g_evt.joining) {
        pthread_cond_wait(&g_evt.joined, &g_evt.mu);
    }
    if (g_evt.refcount++ == 0) {
        __atomic_store_n(&g_evt.stop, 0, __ATOMIC_RELEASE);
        int rc = pthread_create(&g_evt.tid, NULL, evt_thread_main, NULL);
        if (rc != 0) {
            g_evt.refcount = 0;
            pthread_mutex_unlock(&g_evt.mu);
            return LIBUSB_ERROR_OTHER;
        }
        g_evt.alive = 1;
    }
    pthread_mutex_unlock(&g_evt.mu);
    return 0;
}

void usbq_evt_release(void) {
    pthread_mutex_lock(&g_evt.mu);
    if (g_evt.refcount > 0 && --g_evt.refcount == 0 && g_evt.alive) {
        __atomic_store_n(&g_evt.stop, 1, __ATOMIC_RELEASE);
        pthread_t tid = g_evt.tid;
        g_evt.joining = 1;
        pthread_mutex_unlock(&g_evt.mu);
        pthread_join(tid, NULL);
        pthread_mutex_lock(&g_evt.mu);
        g_evt.alive   = 0;
        g_evt.joining = 0;
        pthread_cond_broadcast(&g_evt.joined);
    }
    pthread_mutex_unlock(&g_evt.mu);
}

typedef struct urb_slot {
    struct libusb_transfer *xfer;
    uint8_t                *buf;
    usbq_stream_t          *stream;
    int                     in_flight;   /* submitted, final callback not done */
} urb_slot_t;

/* Report a drain that takes longer than this (seconds). */
#define USBQ_STREAM_DRAIN_WARN_S 5

struct usbq_stream {
    /* libusb URB pool */
    urb_slot_t      *urbs;
    uint32_t         pool_depth;
    uint32_t         in_flight;      /* slots with in_flight set */
    int              draining;       /* cancelling the pool: don't resubmit */
    int              stopping;

    /* ring buffer + reader API */
    pthread_mutex_t  mu;
    pthread_cond_t   cv;
    uint8_t         *ring;
    size_t           ring_cap;
    size_t           ring_head;
    size_t           ring_tail;
    size_t           ring_used;
    uint64_t         overflow_bytes;
    int              wake_fd;        /* -1 = disabled */
};

/* Wake select()/poll() consumers on stream-stop transitions.
 *
 * The success branch in stream_xfer_cb already writes wake_fd on each
 * data push. But every code path that flips s->stopping while
 * select-based readers are blocked on wake_fd has to wake them too —
 * otherwise an unplug leaves them stuck until their next poll timeout.
 * The condvar broadcast wakes blocking usbq_stream_read callers; this
 * helper covers the select-based ones. Non-blocking; if the pipe is
 * already readable, dropping the byte is harmless (the consumer will
 * see exactly one wake either way).
 *
 * Must be called with s->mu unlocked — write(2) can block on a full
 * pipe (shouldn't here since it's non-blocking, but discipline). */
static void stream_wake_select(usbq_stream_t *s) {
    int fd;
    pthread_mutex_lock(&s->mu);
    fd = s->wake_fd;
    pthread_mutex_unlock(&s->mu);
    if (fd < 0) return;
    const char zero = 0;
    ssize_t w = write(fd, &zero, 1);
    (void)w;
}

static void ring_push_locked(usbq_stream_t *s, const uint8_t *src, size_t len) {
    if (len == 0) return;
    if (len > s->ring_cap) {
        s->overflow_bytes += (len - s->ring_cap);
        src += (len - s->ring_cap);
        len  = s->ring_cap;
    }
    if (s->ring_used + len > s->ring_cap) {
        size_t drop = (s->ring_used + len) - s->ring_cap;
        if (drop > s->ring_used) drop = s->ring_used;
        s->ring_head = (s->ring_head + drop) % s->ring_cap;
        s->ring_used -= drop;
        s->overflow_bytes += drop;
    }
    size_t first = s->ring_cap - s->ring_tail;
    if (first > len) first = len;
    memcpy(s->ring + s->ring_tail, src, first);
    if (first < len) {
        memcpy(s->ring, src + first, len - first);
    }
    s->ring_tail = (s->ring_tail + len) % s->ring_cap;
    s->ring_used += len;
}

/* URB ownership: a slot is in flight from a successful submit until its
 * callback has decided not to resubmit, whatever status the transfer
 * ended with. Submits, the resubmit decision and cancels all happen
 * under s->mu, so once s->in_flight is 0 with draining or stopping set,
 * libusb holds no transfer of the pool and no callback will touch the
 * stream again. Only then may the pool be freed or resubmitted. */

static int stream_submit_locked(urb_slot_t *u) {
    int rc = libusb_submit_transfer(u->xfer);
    if (rc == 0 && !u->in_flight) {
        u->in_flight = 1;
        u->stream->in_flight++;
    }
    return rc;
}

static void LIBUSB_CALL stream_xfer_cb(struct libusb_transfer *xfer) {
    urb_slot_t    *u = xfer->user_data;
    usbq_stream_t *s = u->stream;

    /* Success path: push bytes into the ring + signal readers + wake fd. */
    if ((xfer->status == LIBUSB_TRANSFER_COMPLETED ||
         xfer->status == LIBUSB_TRANSFER_TIMED_OUT) &&
        xfer->actual_length > 0) {
        pthread_mutex_lock(&s->mu);
        int push = !s->stopping;
        if (push) {
            ring_push_locked(s, u->buf, (size_t)xfer->actual_length);
            pthread_cond_broadcast(&s->cv);
        }
        pthread_mutex_unlock(&s->mu);
        if (push) stream_wake_select(s);
    }

    pthread_mutex_lock(&s->mu);
    if (!s->stopping && !s->draining &&
        xfer->status != LIBUSB_TRANSFER_CANCELLED) {
        if (stream_submit_locked(u) == 0) {
            pthread_mutex_unlock(&s->mu);
            return;
        }
        /* Resubmit failure (typically NO_DEVICE after unplug) — flip
         * stopping so the rest of the pool doesn't try to keep going.
         * This slot still counts as in flight, so the stream can't be
         * freed while we wake the readers. */
        s->stopping = 1;
        pthread_cond_broadcast(&s->cv);
        pthread_mutex_unlock(&s->mu);
        stream_wake_select(s);
        pthread_mutex_lock(&s->mu);
    }
    u->in_flight = 0;
    if (--s->in_flight == 0) {
        pthread_cond_broadcast(&s->cv);
    }
    /* A drain may free the stream as soon as we unlock. */
    pthread_mutex_unlock(&s->mu);
}

/* Cancel the whole pool and wait until every transfer has finished.
 *
 * The cancel result doesn't matter: NOT_FOUND means the transfer has
 * already completed, and then its callback is still to come (or is
 * waiting for s->mu) and clears in_flight like any other.
 *
 * There is no give-up timeout, because returning early would let the
 * caller free buffers libusb still writes to. A drain that takes
 * unusually long is reported once instead. */
static void stream_drain_locked(usbq_stream_t *s) {
    s->draining = 1;
    for (uint32_t i = 0; i < s->pool_depth; i++) {
        if (s->urbs[i].in_flight) {
            (void)libusb_cancel_transfer(s->urbs[i].xfer);
        }
    }

    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += USBQ_STREAM_DRAIN_WARN_S;
    int warned = 0;
    while (s->in_flight > 0) {
        if (warned) {
            pthread_cond_wait(&s->cv, &s->mu);
        } else if (pthread_cond_timedwait(&s->cv, &s->mu, &deadline) == ETIMEDOUT &&
                   s->in_flight > 0) {
            fprintf(stderr, "usbq: still waiting for %u cancelled transfer(s) "
                            "after %d s\n",
                    (unsigned)s->in_flight, USBQ_STREAM_DRAIN_WARN_S);
            warned = 1;
        }
    }
    s->draining = 0;
}

usbq_stream_t *usbq_stream_open(usbq_dev_t *dev, const usbq_stream_cfg_t *cfg) {
    if (!dev || !cfg || (cfg->endpoint & 0x80) == 0) {
        return NULL;
    }
    uint32_t buf_size = cfg->buf_size      ? cfg->buf_size      : USBQ_STREAM_DEFAULT_BUF_SIZE;
    uint32_t depth    = cfg->pool_depth    ? cfg->pool_depth    : USBQ_STREAM_DEFAULT_POOL_DEPTH;
    uint32_t ring_cap = cfg->ring_capacity ? cfg->ring_capacity : USBQ_STREAM_DEFAULT_RING_BYTES;

    usbq_stream_t *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, NULL);
    s->pool_depth = depth;
    s->ring_cap   = ring_cap;
    s->wake_fd    = cfg->wake_fd > 0 ? cfg->wake_fd : -1;

    s->ring = malloc(ring_cap);
    if (!s->ring) goto fail;

    s->urbs = calloc(depth, sizeof(*s->urbs));
    if (!s->urbs) goto fail;
    for (uint32_t i = 0; i < depth; i++) {
        s->urbs[i].buf    = malloc(buf_size);
        s->urbs[i].xfer   = libusb_alloc_transfer(0);
        s->urbs[i].stream = s;
        if (!s->urbs[i].buf || !s->urbs[i].xfer) goto fail;
    }
    if (usbq_evt_acquire() != 0) goto fail;

    /* A process killed while streaming can leave the endpoint halted,
     * and every submit then fails. Start from a clean endpoint, as a
     * kernel driver does after a fresh probe. Best effort: if the
     * device is really gone, the submits below report it. */
    (void)libusb_clear_halt(dev->handle, cfg->endpoint);

    for (uint32_t i = 0; i < depth; i++) {
        libusb_fill_bulk_transfer(s->urbs[i].xfer,
            dev->handle, cfg->endpoint,
            s->urbs[i].buf, (int)buf_size,
            stream_xfer_cb, &s->urbs[i],
            /*timeout=*/0);
        pthread_mutex_lock(&s->mu);
        int rc = stream_submit_locked(&s->urbs[i]);
        if (rc < 0) {
            s->stopping = 1;
            stream_drain_locked(s);
            pthread_mutex_unlock(&s->mu);
            stream_wake_select(s);
            usbq_evt_release();
            goto fail;
        }
        pthread_mutex_unlock(&s->mu);
    }
    return s;

fail:
    if (s->urbs) {
        for (uint32_t i = 0; i < depth; i++) {
            if (s->urbs[i].xfer) libusb_free_transfer(s->urbs[i].xfer);
            free(s->urbs[i].buf);
        }
        free(s->urbs);
    }
    free(s->ring);
    pthread_mutex_destroy(&s->mu);
    pthread_cond_destroy(&s->cv);
    free(s);
    return NULL;
}

void usbq_stream_close(usbq_stream_t *s) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    s->stopping = 1;
    stream_drain_locked(s);
    pthread_mutex_unlock(&s->mu);

    for (uint32_t i = 0; i < s->pool_depth; i++) {
        libusb_free_transfer(s->urbs[i].xfer);
        free(s->urbs[i].buf);
    }
    free(s->urbs);
    free(s->ring);
    pthread_mutex_destroy(&s->mu);
    pthread_cond_destroy(&s->cv);
    free(s);

    usbq_evt_release();
}

int usbq_stream_read(usbq_stream_t *s, void *buf, size_t cap, uint32_t timeout_ms) {
    if (!s || !buf || cap == 0) return -EINVAL;
    pthread_mutex_lock(&s->mu);
    if (s->ring_used == 0 && timeout_ms > 0 && !s->stopping) {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec  += timeout_ms / 1000;
        deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }
        while (s->ring_used == 0 && !s->stopping) {
            int rc = pthread_cond_timedwait(&s->cv, &s->mu, &deadline);
            if (rc != 0) break;
        }
    }
    size_t want = cap;
    if (want > s->ring_used) want = s->ring_used;
    if (want == 0) {
        /* No bytes left and the stream is stopping: surface a hard
         * dead-device error so callers can distinguish unplug from a
         * transient gap (which still returns 0). */
        int stopping = s->stopping;
        pthread_mutex_unlock(&s->mu);
        return stopping ? -ENODEV : 0;
    }
    size_t first = s->ring_cap - s->ring_head;
    if (first > want) first = want;
    memcpy(buf, s->ring + s->ring_head, first);
    if (first < want) {
        memcpy((uint8_t *)buf + first, s->ring, want - first);
    }
    s->ring_head = (s->ring_head + want) % s->ring_cap;
    s->ring_used -= want;
    pthread_mutex_unlock(&s->mu);
    return (int)want;
}

void usbq_stream_flush(usbq_stream_t *s) {
    if (!s) return;
    pthread_mutex_lock(&s->mu);
    s->ring_head = s->ring_tail = s->ring_used = 0;
    pthread_mutex_unlock(&s->mu);
}

int usbq_stream_restart(usbq_stream_t *s) {
    if (!s) return -EINVAL;

    pthread_mutex_lock(&s->mu);
    if (s->stopping) {
        pthread_mutex_unlock(&s->mu);
        return -EINVAL;
    }
    stream_drain_locked(s);

    /* Resubmit each transfer. xfer/buf/endpoint are unchanged from
     * the original libusb_fill_bulk_transfer at open time. */
    for (uint32_t i = 0; i < s->pool_depth; i++) {
        int rc = stream_submit_locked(&s->urbs[i]);
        if (rc < 0) {
            s->stopping = 1;
            pthread_cond_broadcast(&s->cv);
            pthread_mutex_unlock(&s->mu);
            stream_wake_select(s);
            return rc;
        }
    }
    pthread_mutex_unlock(&s->mu);
    return 0;
}

uint64_t usbq_stream_overflow_bytes(const usbq_stream_t *s) {
    if (!s) return 0;
    pthread_mutex_lock((pthread_mutex_t *)&s->mu);
    uint64_t v = s->overflow_bytes;
    pthread_mutex_unlock((pthread_mutex_t *)&s->mu);
    return v;
}
