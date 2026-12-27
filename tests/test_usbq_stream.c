/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * usbq stream lifecycle test against a fake libusb — no hardware.
 *
 * The build renames every libusb function usbq.c and this file refer to
 * (see tests/CMakeLists.txt), so the fakes below replace the library.
 * Like libusb, the fake runs callbacks on the thread that handles
 * events, and a transfer stops being cancellable (NOT_FOUND) before its
 * callback runs.
 *
 * Proves that:
 *   - open (after a failed submit), close and restart return whatever
 *     status a cancelled transfer ends with;
 *   - no transfer is freed, resubmitted or left behind while libusb or
 *     a callback still owns it, also when a transfer completes just as
 *     it is cancelled, or is cancelled just before it is resubmitted;
 *   - open clears an endpoint halt before the first submit, and doesn't
 *     fail if that isn't possible;
 *   - an unplug mid-stream surfaces as -ENODEV and close still returns.
 */

#include "usbq/usbq.h"

#include <libusb.h>

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEPTH    4
#define MAX_XFER 16
#define EP       0x84
#define HANG_S   10

/* ---- Fake libusb ---------------------------------------------------- */

enum xstate {
    X_IDLE,         /* owned by usbq */
    X_SUBMITTED,    /* in flight, cancellable */
    X_COMPLETED,    /* finished, waiting for the event thread */
    X_CALLBACK,     /* callback about to run or running */
    X_FREED,
};

struct fake_xfer {
    enum xstate state;
    struct libusb_transfer *t;
};

static struct {
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    struct fake_xfer x[MAX_XFER];
    int  n;
    int  queue[MAX_XFER * 4];       /* completed transfers, oldest first */
    int  q_len;

    int  submits;
    int  cancels;
    int  fail_submit_at;            /* 1-based; 0 = never */
    int  unplugged;                 /* every submit fails */
    int  halted;                    /* submits fail until clear_halt */
    int  clear_halts;
    int  clear_halt_rc;
    int  submits_at_clear;
    enum libusb_transfer_status cancel_status;
    int  event_delay_ms;            /* before each callback */
    int  hold_callback;             /* hold callbacks until a cancel */
    int  hold_resubmit;             /* hold callback submits until a cancel */
    int  holding;                   /* a hold is being served */
} F = { .mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER };

static _Thread_local int in_callback;
static const char *test_name = "?";
static int failures;

/* A broken lifecycle rule. The process state is undefined from here on,
 * so stop right away. */
static void die(const char *what) {
    printf("FAIL %s: %s\n", test_name, what);
    fflush(stdout);
    _exit(1);
}

static void on_alarm(int sig) {
    (void)sig;
    static const char msg[] = "FAIL: hang, test did not finish in time: ";
    ssize_t w = write(1, msg, sizeof(msg) - 1);
    w = write(1, test_name, strlen(test_name));
    w = write(1, "\n", 1);
    (void)w;
    _exit(1);
}

#define CHECK(c) do { if (!(c)) { failures++; \
    printf("FAIL %s: %s (line %d)\n", test_name, #c, __LINE__); } } while (0)

static void sleep_ms(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

/* Wait on F.cv for up to `ms`; F.mu held. Returns nonzero on timeout. */
static int wait_ms_locked(int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_nsec += (long)ms * 1000000L;
    ts.tv_sec  += ts.tv_nsec / 1000000000L;
    ts.tv_nsec %= 1000000000L;
    return pthread_cond_timedwait(&F.cv, &F.mu, &ts);
}

/* Hold the event thread until the code under test cancels something.
 * Bounded, because correct code may be unable to cancel meanwhile. */
static void hold_until_cancel_locked(void) {
    int seen = F.cancels;
    F.holding = 1;
    pthread_cond_broadcast(&F.cv);
    for (int i = 0; i < 30 && F.cancels == seen; i++) (void)wait_ms_locked(10);
}

static void complete_locked(int i, enum libusb_transfer_status st, int len) {
    F.x[i].t->status        = st;
    F.x[i].t->actual_length = len;
    F.x[i].state           = X_COMPLETED;
    F.queue[F.q_len++]     = i;
    pthread_cond_broadcast(&F.cv);
}

int libusb_init(libusb_context **ctx) { *ctx = NULL; return 0; }
void libusb_exit(libusb_context *ctx) { (void)ctx; }

static int fake_handle;

libusb_device_handle *libusb_open_device_with_vid_pid(libusb_context *ctx,
                                                      uint16_t v, uint16_t p) {
    (void)ctx; (void)v; (void)p;
    return (libusb_device_handle *)&fake_handle;
}
void libusb_close(libusb_device_handle *h) { (void)h; }
libusb_device *libusb_get_device(libusb_device_handle *h) {
    return (libusb_device *)h;
}
int libusb_get_device_descriptor(libusb_device *d,
                                 struct libusb_device_descriptor *out) {
    (void)d;
    memset(out, 0, sizeof(*out));
    return 0;
}
int libusb_set_auto_detach_kernel_driver(libusb_device_handle *h, int on) {
    (void)h; (void)on;
    return 0;
}

/* Transfers stay allocated until the next test begins, so that a use
 * after free is reported instead of crashing. F.mu held. */
static struct fake_xfer *find_locked(const struct libusb_transfer *t) {
    for (int i = 0; i < F.n; i++)
        if (F.x[i].t == t) return &F.x[i];
    die("unknown transfer");
    return NULL;
}

struct libusb_transfer *libusb_alloc_transfer(int iso) {
    (void)iso;
    pthread_mutex_lock(&F.mu);
    if (F.n == MAX_XFER) die("too many transfers");
    struct libusb_transfer *t = calloc(1, sizeof(*t));
    if (!t) die("out of memory");
    F.x[F.n++].t = t;
    pthread_mutex_unlock(&F.mu);
    return t;
}

void libusb_free_transfer(struct libusb_transfer *t) {
    pthread_mutex_lock(&F.mu);
    struct fake_xfer *x = find_locked(t);
    if (x->state == X_FREED)     die("transfer freed twice");
    if (x->state == X_SUBMITTED) die("transfer freed while in flight");
    if (x->state != X_IDLE)      die("transfer freed before its callback finished");
    x->state = X_FREED;
    pthread_mutex_unlock(&F.mu);
}

int libusb_submit_transfer(struct libusb_transfer *t) {
    int rc = 0;
    pthread_mutex_lock(&F.mu);
    struct fake_xfer *x = find_locked(t);
    if (in_callback && F.hold_resubmit) {
        F.hold_resubmit = 0;
        hold_until_cancel_locked();
    }
    F.submits++;
    if (x->state == X_FREED) die("freed transfer submitted");
    if (x->state == X_SUBMITTED || x->state == X_COMPLETED ||
        (x->state == X_CALLBACK && !in_callback))
        die("transfer submitted while libusb owns it");
    if (F.unplugged)                          rc = LIBUSB_ERROR_NO_DEVICE;
    else if (F.halted)                        rc = LIBUSB_ERROR_PIPE;
    else if (F.submits == F.fail_submit_at)   rc = LIBUSB_ERROR_PIPE;
    else                                      x->state = X_SUBMITTED;
    pthread_mutex_unlock(&F.mu);
    return rc;
}

int libusb_cancel_transfer(struct libusb_transfer *t) {
    int rc = LIBUSB_ERROR_NOT_FOUND;
    pthread_mutex_lock(&F.mu);
    struct fake_xfer *x = find_locked(t);
    if (x->state == X_FREED) die("freed transfer cancelled");
    F.cancels++;
    if (x->state == X_SUBMITTED) {
        complete_locked((int)(x - F.x), F.cancel_status, 0);
        rc = 0;
    }
    pthread_cond_broadcast(&F.cv);
    pthread_mutex_unlock(&F.mu);
    return rc;
}

int libusb_clear_halt(libusb_device_handle *h, unsigned char ep) {
    (void)h;
    pthread_mutex_lock(&F.mu);
    CHECK(ep == EP);
    F.clear_halts++;
    F.submits_at_clear = F.submits;
    if (F.clear_halt_rc == 0) F.halted = 0;
    int rc = F.clear_halt_rc;
    pthread_mutex_unlock(&F.mu);
    return rc;
}

int libusb_handle_events_timeout_completed(libusb_context *ctx,
                                           struct timeval *tv, int *done) {
    (void)ctx; (void)tv; (void)done;
    pthread_mutex_lock(&F.mu);
    if (F.q_len == 0) (void)wait_ms_locked(10);
    if (F.q_len == 0) {
        pthread_mutex_unlock(&F.mu);
        return 0;
    }
    int i = F.queue[0];
    memmove(F.queue, F.queue + 1, (size_t)--F.q_len * sizeof(F.queue[0]));
    struct fake_xfer *x = &F.x[i];
    x->state = X_CALLBACK;
    if (F.hold_callback) {
        F.hold_callback = 0;
        hold_until_cancel_locked();
    }
    int delay = F.event_delay_ms;
    pthread_mutex_unlock(&F.mu);
    if (delay) sleep_ms(delay);

    /* The callback's last act is to unlock the stream, and then a closer
     * may free the transfer. libusb allows that, so ownership goes back
     * to usbq when the callback starts. */
    pthread_mutex_lock(&F.mu);
    if (x->state != X_CALLBACK) die("callback for a transfer usbq gave up");
    x->state = X_IDLE;
    pthread_mutex_unlock(&F.mu);
    in_callback = 1;
    x->t->callback(x->t);
    in_callback = 0;
    return 0;
}

/* Not reached by these tests, but usbq.c refers to them. */
#define UNUSED_FAKE(ret, name, args) ret name args { die(#name " called"); abort(); }
UNUSED_FAKE(int, libusb_open, (libusb_device *d, libusb_device_handle **h))
UNUSED_FAKE(ssize_t, libusb_get_device_list, (libusb_context *c, libusb_device ***l))
UNUSED_FAKE(void, libusb_free_device_list, (libusb_device **l, int u))
UNUSED_FAKE(uint8_t, libusb_get_bus_number, (libusb_device *d))
UNUSED_FAKE(uint8_t, libusb_get_device_address, (libusb_device *d))
UNUSED_FAKE(int, libusb_reset_device, (libusb_device_handle *h))
UNUSED_FAKE(int, libusb_get_string_descriptor_ascii,
            (libusb_device_handle *h, uint8_t i, unsigned char *d, int l))
UNUSED_FAKE(int, libusb_claim_interface, (libusb_device_handle *h, int i))
UNUSED_FAKE(int, libusb_release_interface, (libusb_device_handle *h, int i))
UNUSED_FAKE(int, libusb_set_interface_alt_setting,
            (libusb_device_handle *h, int i, int a))
UNUSED_FAKE(int, libusb_kernel_driver_active, (libusb_device_handle *h, int i))
UNUSED_FAKE(int, libusb_detach_kernel_driver, (libusb_device_handle *h, int i))
UNUSED_FAKE(int, libusb_control_transfer,
            (libusb_device_handle *h, uint8_t t, uint8_t r, uint16_t v,
             uint16_t i, unsigned char *d, uint16_t l, unsigned int to))
UNUSED_FAKE(int, libusb_bulk_transfer,
            (libusb_device_handle *h, unsigned char e, unsigned char *d, int l,
             int *a, unsigned int to))

/* ---- Helpers -------------------------------------------------------- */

static usbq_dev_t *dev;

static void begin(const char *name) {
    test_name = name;
    alarm(HANG_S);
    pthread_mutex_lock(&F.mu);
    for (int i = 0; i < F.n; i++) free(F.x[i].t);
    memset(F.x, 0, sizeof(F.x));
    F.n = F.q_len = 0;
    F.submits = F.cancels = F.fail_submit_at = F.unplugged = F.halted = 0;
    F.clear_halts = F.clear_halt_rc = F.submits_at_clear = 0;
    F.cancel_status = LIBUSB_TRANSFER_CANCELLED;
    F.event_delay_ms = F.hold_callback = F.hold_resubmit = F.holding = 0;
    pthread_mutex_unlock(&F.mu);
}

/* Every transfer has been given back, and none is still queued. */
static void end(void) {
    pthread_mutex_lock(&F.mu);
    for (int i = 0; i < F.n; i++) CHECK(F.x[i].state == X_FREED);
    CHECK(F.q_len == 0);
    pthread_mutex_unlock(&F.mu);
    alarm(0);
}

static usbq_stream_t *open_stream(void) {
    usbq_stream_cfg_t cfg = {
        .endpoint = EP, .buf_size = 512, .pool_depth = DEPTH,
        .ring_capacity = 4096,
    };
    return usbq_stream_open(dev, &cfg);
}

static int count_submitted(void) {
    int n = 0;
    pthread_mutex_lock(&F.mu);
    for (int i = 0; i < F.n; i++) n += F.x[i].state == X_SUBMITTED;
    pthread_mutex_unlock(&F.mu);
    return n;
}

static void deliver(int i, const char *data) {
    pthread_mutex_lock(&F.mu);
    if (F.x[i].state != X_SUBMITTED) die("deliver: transfer not in flight");
    memcpy(F.x[i].t->buffer, data, strlen(data));
    complete_locked(i, LIBUSB_TRANSFER_COMPLETED, (int)strlen(data));
    pthread_mutex_unlock(&F.mu);
}

static void wait_holding(void) {
    pthread_mutex_lock(&F.mu);
    while (!F.holding) (void)wait_ms_locked(10);
    pthread_mutex_unlock(&F.mu);
}

static void check_streams(usbq_stream_t *s) {
    char buf[8] = { 0 };
    CHECK(count_submitted() == DEPTH);
    deliver(DEPTH - 1, "ping");
    CHECK(usbq_stream_read(s, buf, sizeof(buf), 2000) == 4);
    CHECK(memcmp(buf, "ping", 4) == 0);
}

/* ---- Tests ---------------------------------------------------------- */

static void test_cancel_status(enum libusb_transfer_status st, const char *name) {
    char label[64];

    snprintf(label, sizeof(label), "open, cancel ends as %s", name);
    begin(label);
    F.cancel_status  = st;
    F.fail_submit_at = DEPTH;
    CHECK(open_stream() == NULL);
    end();

    snprintf(label, sizeof(label), "close, cancel ends as %s", name);
    begin(label);
    F.cancel_status = st;
    usbq_stream_t *s = open_stream();
    CHECK(s != NULL);
    if (s) usbq_stream_close(s);
    end();

    snprintf(label, sizeof(label), "restart, cancel ends as %s", name);
    begin(label);
    F.cancel_status = st;
    s = open_stream();
    CHECK(s != NULL);
    if (s) {
        CHECK(usbq_stream_restart(s) == 0);
        check_streams(s);
        usbq_stream_close(s);
    }
    end();
}

/* A transfer completes and its callback is still to come when the pool
 * is cancelled: that cancel returns NOT_FOUND. */
static void test_complete_during_cancel(int restart) {
    begin(restart ? "restart, callback pending" : "close, callback pending");
    usbq_stream_t *s = open_stream();
    CHECK(s != NULL);
    if (!s) return;
    pthread_mutex_lock(&F.mu);
    F.hold_callback  = 1;
    F.event_delay_ms = 20;
    pthread_mutex_unlock(&F.mu);
    deliver(0, "data");
    wait_holding();
    if (restart) {
        CHECK(usbq_stream_restart(s) == 0);
        usbq_stream_flush(s);
        check_streams(s);
    }
    usbq_stream_close(s);
    end();
}

/* The callback has decided to resubmit when the pool is cancelled. */
static void test_resubmit_during_cancel(int restart) {
    begin(restart ? "restart during resubmit" : "close during resubmit");
    usbq_stream_t *s = open_stream();
    CHECK(s != NULL);
    if (!s) return;
    pthread_mutex_lock(&F.mu);
    F.hold_resubmit = 1;
    pthread_mutex_unlock(&F.mu);
    deliver(0, "data");
    wait_holding();
    if (restart) {
        CHECK(usbq_stream_restart(s) == 0);
        usbq_stream_flush(s);
        check_streams(s);
    }
    usbq_stream_close(s);
    end();
}

static void test_clear_halt(void) {
    begin("open clears a halted endpoint");
    F.halted = 1;
    usbq_stream_t *s = open_stream();
    CHECK(s != NULL);
    CHECK(F.clear_halts == 1);
    CHECK(F.submits_at_clear == 0);
    if (s) {
        check_streams(s);
        usbq_stream_close(s);
    }
    end();

    begin("open survives a failing clear_halt");
    F.clear_halt_rc = LIBUSB_ERROR_NOT_SUPPORTED;
    s = open_stream();
    CHECK(s != NULL);
    if (s) {
        check_streams(s);
        usbq_stream_close(s);
    }
    end();

    begin("open fails if the halt can't be cleared");
    F.halted = 1;
    F.clear_halt_rc = LIBUSB_ERROR_PIPE;
    CHECK(open_stream() == NULL);
    end();
}

static void test_unplug(void) {
    begin("unplug while streaming");
    char buf[8];
    usbq_stream_t *s = open_stream();
    CHECK(s != NULL);
    if (!s) return;
    pthread_mutex_lock(&F.mu);
    F.unplugged     = 1;
    F.cancel_status = LIBUSB_TRANSFER_NO_DEVICE;
    complete_locked(0, LIBUSB_TRANSFER_NO_DEVICE, 0);
    pthread_mutex_unlock(&F.mu);
    CHECK(usbq_stream_read(s, buf, sizeof(buf), 5000) == -ENODEV);
    CHECK(usbq_stream_restart(s) < 0);
    usbq_stream_close(s);
    end();
}

int main(void) {
    signal(SIGALRM, on_alarm);
    dev = usbq_open("1234:5678");
    if (!dev) die("usbq_open");

    test_cancel_status(LIBUSB_TRANSFER_CANCELLED, "CANCELLED");
    test_cancel_status(LIBUSB_TRANSFER_COMPLETED, "COMPLETED");
    test_cancel_status(LIBUSB_TRANSFER_ERROR,     "ERROR");
    test_cancel_status(LIBUSB_TRANSFER_TIMED_OUT, "TIMED_OUT");
    test_cancel_status(LIBUSB_TRANSFER_STALL,     "STALL");
    test_cancel_status(LIBUSB_TRANSFER_NO_DEVICE, "NO_DEVICE");
    test_cancel_status(LIBUSB_TRANSFER_OVERFLOW,  "OVERFLOW");
    test_complete_during_cancel(0);
    test_complete_during_cancel(1);
    test_resubmit_during_cancel(0);
    test_resubmit_during_cancel(1);
    test_clear_halt();
    test_unplug();

    usbq_close(dev);
    if (failures) {
        printf("%d check(s) failed\n", failures);
        return 1;
    }
    printf("usbq stream: all tests passed\n");
    return 0;
}
