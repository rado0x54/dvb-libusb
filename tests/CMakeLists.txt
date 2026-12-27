# SPDX-License-Identifier: GPL-2.0-or-later
#
# Hardware-free tests. Each test links the driver objects it covers
# directly and replaces the hardware with a mock.

# Heap accounting for leak checks. Built without the kernel polyfill
# include paths, whose headers shadow the system malloc headers.
add_library(test_heap_stats OBJECT heap_stats.c)
target_link_libraries(test_heap_stats PRIVATE dvb_libusb_project_flags)

add_executable(test_cxd2878_faults
  test_cxd2878_faults.c
  $<TARGET_OBJECTS:test_heap_stats>
  $<TARGET_OBJECTS:cxd2878>)
target_include_directories(test_cxd2878_faults PRIVATE ${PROJECT_SOURCE_DIR}/chips)
target_link_libraries(test_cxd2878_faults PRIVATE
  linuxdvbkpi linuxdvbkpi_internal dvb_libusb_project_flags)
add_test(NAME cxd2878_faults COMMAND test_cxd2878_faults)

# IT930x bridge against a fake usbq (the test defines usbq_bulk_write /
# usbq_bulk_read itself, so usbq is not linked).
add_executable(test_it930x_ts_port
  test_it930x_ts_port.c
  $<TARGET_OBJECTS:it930x>)
target_include_directories(test_it930x_ts_port PRIVATE
  $<TARGET_PROPERTY:it930x,INTERFACE_INCLUDE_DIRECTORIES>
  $<TARGET_PROPERTY:usbq,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(test_it930x_ts_port PRIVATE
  dvb_handle linuxdvbkpi linuxdvbkpi_internal dvb_libusb_project_flags)
add_test(NAME it930x_ts_port COMMAND test_it930x_ts_port)

# IT930x engine (discovery, firmware selection) against a fake usbq,
# bridge and board table; only the firmware loader is real.
add_executable(test_it930x_engine
  test_it930x_engine.c
  ${PROJECT_SOURCE_DIR}/bridges/it930x/dvb/src/dvb_it930x.c)
target_include_directories(test_it930x_engine PRIVATE
  ${PROJECT_SOURCE_DIR}/bridges/it930x/dvb/src
  ${PROJECT_SOURCE_DIR}/bridges/it930x/dvb/include
  $<TARGET_PROPERTY:it930x,INTERFACE_INCLUDE_DIRECTORIES>
  $<TARGET_PROPERTY:usbq,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(test_it930x_engine PRIVATE
  dvb_handle linuxdvbkpi linuxdvbkpi_internal dvb_libusb_project_flags)
add_test(NAME it930x_engine COMMAND test_it930x_engine)

# usbq stream lifecycle against a fake libusb. Each libusb function
# usbq.c calls is renamed at compile time, for usbq.c and the test
# alike, so the test's definitions are used and libusb isn't linked.
add_executable(test_usbq_stream
  test_usbq_stream.c
  ${PROJECT_SOURCE_DIR}/usbq/src/usbq.c)
target_include_directories(test_usbq_stream PRIVATE
  $<TARGET_PROPERTY:usbq,INTERFACE_INCLUDE_DIRECTORIES>
  $<TARGET_PROPERTY:PkgConfig::libusb,INTERFACE_INCLUDE_DIRECTORIES>)
foreach(fn
    init exit open open_device_with_vid_pid close reset_device
    get_device get_device_list free_device_list get_device_descriptor
    get_bus_number get_device_address get_string_descriptor_ascii
    set_auto_detach_kernel_driver kernel_driver_active detach_kernel_driver
    claim_interface release_interface set_interface_alt_setting
    control_transfer bulk_transfer clear_halt
    alloc_transfer free_transfer submit_transfer cancel_transfer
    handle_events_timeout_completed)
  target_compile_definitions(test_usbq_stream PRIVATE libusb_${fn}=fake_libusb_${fn})
endforeach()
find_package(Threads REQUIRED)
target_link_libraries(test_usbq_stream PRIVATE
  Threads::Threads dvb_libusb_project_flags)
add_test(NAME usbq_stream COMMAND test_usbq_stream)
