/* SPDX-License-Identifier: GPL-2.0-or-later */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1   /* malloc/malloc.h needs the full Darwin API */
#endif
#include "heap_stats.h"

#if defined(__APPLE__)
#include <malloc/malloc.h>
size_t heap_in_use(void) {
    malloc_statistics_t s;
    malloc_zone_statistics(NULL, &s);
    return s.size_in_use;
}
int heap_stats_available(void) { return 1; }
#elif defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 33))
#include <malloc.h>
size_t heap_in_use(void) { return mallinfo2().uordblks; }
int heap_stats_available(void) { return 1; }
#else
size_t heap_in_use(void) { return 0; }
int heap_stats_available(void) { return 0; }
#endif
