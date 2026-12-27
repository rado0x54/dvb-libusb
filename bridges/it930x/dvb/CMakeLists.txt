# SPDX-License-Identifier: GPL-2.0-or-later
# dvb_it930x — DVB engine for IT930x-based boards. Owns the board
# table, the bridge bring-up / firmware flow, the chip attach and the
# usbq_stream + tune/read/status vtable.
#
# License: GPL-2.0-or-later.

add_library(dvb_it930x OBJECT
  src/dvb_it930x.c
  src/boards.c
)

target_include_directories(dvb_it930x PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_include_directories(dvb_it930x PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(dvb_it930x PRIVATE
  it930x
  cxd2878
  dvb_handle
  linuxdvbkpi
  linuxdvbkpi_internal
  usbq
  dvb_libusb_project_flags
)
