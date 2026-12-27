/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dvb_hotplug — libusb hotplug surface for dvb_libusb consumers.
 *
 * Subscribes to libusb USB-device arrival and departure events,
 * filters them against the supported-board tables of every bridge
 * compiled into dvb_libusb (em28xx / dib0700 / dvbsky / cx231xx / it930x), and surfaces
 * the survivors as a queue of (kind, bridge, bus, devaddr, vid, pid)
 * descriptors. The consumer pops events on a wake-pipe write — the
 * standard select()/poll() integration pattern.
 *
 * Both ARRIVED and LEFT events are reported. Idle-device removals
 * (no active stream) are visible via LEFT — relying solely on URB
 * errors would miss them. Streaming consumers will still see -ENODEV
 * from `usbq_stream_read` on the same unplug; close paths need to be
 * idempotent.
 *
 * The hotplug module piggybacks on usbq's existing libusb event
 * thread; it does not spawn its own.
 */

#ifndef DVB_HOTPLUG_DVB_HOTPLUG_H
#define DVB_HOTPLUG_DVB_HOTPLUG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum dvb_hotplug_kind {
    DVB_HOTPLUG_ARRIVED = 1,
    DVB_HOTPLUG_LEFT    = 2,
} dvb_hotplug_kind_t;

typedef enum dvb_hotplug_bridge {
    DVB_HOTPLUG_BRIDGE_UNKNOWN = 0,
    DVB_HOTPLUG_BRIDGE_EM28XX,
    DVB_HOTPLUG_BRIDGE_DIB0700,
    DVB_HOTPLUG_BRIDGE_DVBSKY,
    DVB_HOTPLUG_BRIDGE_CX231XX,
    DVB_HOTPLUG_BRIDGE_IT930X,
} dvb_hotplug_bridge_t;

typedef struct dvb_hotplug_event {
    dvb_hotplug_kind_t   kind;
    dvb_hotplug_bridge_t bridge;
    uint8_t              bus;          /* libusb_get_bus_number       */
    uint8_t              devaddr;      /* libusb_get_device_address   */
    uint16_t             vid;
    uint16_t             pid;
} dvb_hotplug_event_t;

/* Start delivering hotplug events. Registers a libusb hotplug
 * callback for ARRIVED|LEFT on every VID:PID listed by the four
 * `*_supported_boards()` tables. Each delivered event is queued
 * internally and signaled by writing a single zero byte to
 * `wake_fd`. The caller select()s/poll()s on the matching read-end
 * and drains the queue with dvb_hotplug_pop().
 *
 * `wake_fd` must be a writable fd in O_NONBLOCK mode that the
 * caller owns for the lifetime of the registration. Non-blocking
 * is load-bearing: the byte write happens on usbq's libusb event
 * thread, so a blocking fd whose pipe is full would stall that
 * thread and freeze all callback delivery (including new arrivals
 * the caller is presumably waiting on). Use pipe(2) + fcntl(2)
 * with O_NONBLOCK on the write-end.
 *
 * Returns 0 on success, libusb-style negative on failure. Calling
 * twice without an intervening dvb_hotplug_shutdown() returns
 * -EBUSY.
 *
 * Initial-state behavior: libusb fires one ARRIVED callback per
 * already-plugged-in matching device at registration time, so the
 * caller's queue will have the current device set ready to drain
 * on the first read.
 *
 * Thread-safety: dvb_hotplug_init and dvb_hotplug_shutdown are NOT
 * safe to call concurrently from multiple threads — treat the
 * init/shutdown pair as single-owner lifecycle. dvb_hotplug_pop is
 * safe to call from one consumer thread alongside the libusb event
 * thread's deliveries (callback enqueue and pop dequeue are
 * mutex-serialised inside the module). */
int  dvb_hotplug_init(int wake_fd);

/* Pop one queued event. Returns 1 and writes to *out if an event
 * was available; 0 if the queue is empty; negative if hotplug is
 * not initialized. Loop until 0 after each wake — multiple events
 * between two wakes coalesce into a single readable byte on the
 * wake pipe. */
int  dvb_hotplug_pop(dvb_hotplug_event_t *out);

/* Stop delivering events. Deregisters the libusb hotplug callback,
 * drops usbq's event-thread refcount, drains the queue. Idempotent. */
void dvb_hotplug_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* DVB_HOTPLUG_DVB_HOTPLUG_H */
