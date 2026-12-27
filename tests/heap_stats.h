/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Process heap usage, for leak checks in tests. Kept in its own
 * translation unit: the system malloc headers clash with the kernel
 * polyfill headers. */
#ifndef DVB_LIBUSB_TEST_HEAP_STATS_H
#define DVB_LIBUSB_TEST_HEAP_STATS_H

#include <stddef.h>

/* Bytes currently allocated, or 0 when unavailable. */
size_t heap_in_use(void);
int heap_stats_available(void);

#endif
