# cx231xx — Conexant CX2310x ("Polaris") USB-bridge protocol port.
# Knows vendor-control registers, I²C-over-USB (incl. the master-1
# port mux), GPIO, power/reset and TS1 capture enable; knows nothing
# about DVB demods or tuners. Digital-TV subset only — the analog
# blocks (AFE, DIF, video decoder, I2S, 417 encoder) are not ported.
#
# License: GPL-2.0-or-later (manual port of upstream
# drivers/media/usb/cx231xx/cx231xx-{core,i2c,avcore,cards,dvb}.c).

add_library(cx231xx OBJECT
  src/cx231xx_core.c
  src/cx231xx_i2c.c
)

target_include_directories(cx231xx PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(cx231xx
  PUBLIC  usbq
  PRIVATE linuxdvbkpi linuxdvbkpi_internal dvb_libusb_project_flags
)
