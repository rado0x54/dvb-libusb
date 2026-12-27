# SPDX-License-Identifier: GPL-2.0-or-later
# cxd2878 — Sony CXD2878-family demodulator + integrated ASCOT3-type
# tuner (Zenview / GTMEDIA HDTV Mate). Original in-tree driver written
# against the linuxdvbkpi dvb_frontend API; see ORIGIN.md.
#
# License: GPL-2.0-or-later.

add_library(cxd2878 OBJECT
  cxd2878_core.c
  cxd2878_atsc.c
  cxd2878_tuner.c
)

# Engines include "cxd2878/cxd2878.h".
target_include_directories(cxd2878 PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/..>
)

target_link_libraries(cxd2878 PRIVATE
  linuxdvbkpi
  linuxdvbkpi_internal
  dvb_libusb_project_flags
)
