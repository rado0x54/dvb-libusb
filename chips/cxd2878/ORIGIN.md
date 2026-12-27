<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
# cxd2878

Driver for the Sony CXD2878-family demodulator (chip ID 0x396, also
sold as CXD6801) and its integrated ASCOT3-type tuner, as used on the
Zenview / GTMEDIA HDTV Mate (USB 23e2:2b02).

- **Origin:** written for dvb-libusb from a written hardware
  specification of the device (register sequences, timings and
  formulas). It is not a copy or port of any existing driver.
- **License:** GPL-2.0-or-later.
- **API:** `cxd2878_attach()` returns a `struct dvb_frontend` driven
  through the linuxdvbkpi polyfill, like the lifted upstream chips.
- **Scope:** ATSC 1.0 (8-VSB). Delivery systems are table entries
  (`struct cxd2878_system`, tuner parameter rows), so other systems
  the chip supports can be added without restructuring.
