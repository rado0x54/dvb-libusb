/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * dvb_it930x — engine for DVB/ATSC USB devices built on the ITE
 * IT930x USB bridge. Same public shape as dvb_em28xx /
 * dvb_dib0700 / dvb_dvbsky; see dvb_em28xx.h for the semantics of
 * each entry point.
 */

#ifndef DVB_IT930X_DVB_IT930X_H
#define DVB_IT930X_DVB_IT930X_H

#include "dvb_handle/dvb_handle.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int  dvb_it930x_discover_all(dvb_frontend_handle_t **handles, int max);
int  dvb_it930x_open(const char *vidpid,
                      dvb_frontend_handle_t **handles, int max);
int  dvb_it930x_open_by_addr(uint8_t bus_number, uint8_t device_address,
                              dvb_frontend_handle_t **handles, int max);
void dvb_it930x_shutdown(void);

const dvb_supported_board_t *dvb_it930x_supported_boards(int *count_out);
int  dvb_it930x_scan_present(dvb_present_board_t *out, int max);

#ifdef __cplusplus
}
#endif

#endif /* DVB_IT930X_DVB_IT930X_H */
