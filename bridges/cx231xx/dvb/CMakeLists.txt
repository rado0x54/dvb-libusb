# dvb_cx231xx — DVB engine for cx231xx-based boards. Owns the board
# table, the chip-attach flow and the usbq_stream + tune/read/status
# vtable.
#
# License: GPL-2.0-or-later.

add_library(dvb_cx231xx OBJECT
  src/dvb_cx231xx.c
  src/boards.c
)

target_include_directories(dvb_cx231xx PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_include_directories(dvb_cx231xx PRIVATE
  ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(dvb_cx231xx PRIVATE
  cx231xx
  chips
  dvb_handle
  linuxdvbkpi
  linuxdvbkpi_internal
  usbq
  dvb_libusb_project_flags
)
