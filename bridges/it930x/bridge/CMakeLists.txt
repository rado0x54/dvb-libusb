# SPDX-License-Identifier: GPL-2.0-or-later
# it930x — ITE IT930x (IT9303) USB-bridge protocol port. Knows the
# command framing, register access, firmware download / boot / reboot,
# GPIOs, the generic I²C masters (incl. repeated start and long
# transfers) and the TS input port; knows nothing about demods or
# tuners.
#
# License: GPL-2.0-or-later (manual port of the IT930x path of upstream
# drivers/media/usb/dvb-usb-v2/af9035.c).

add_library(it930x OBJECT
  src/it930x_core.c
  src/it930x_i2c.c
)

target_include_directories(it930x PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(it930x
  PUBLIC  usbq
  PRIVATE dvb_handle linuxdvbkpi linuxdvbkpi_internal dvb_libusb_project_flags
)
