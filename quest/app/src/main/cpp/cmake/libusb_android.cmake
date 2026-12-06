# Builds libusb 1.0.27 statically for Android NDK using the Linux usbfs backend.
# Android apps cannot scan /dev/bus/usb directly; RadioFrontend wraps the
# UsbDeviceConnection file descriptor via libusb_wrap_sys_device().
include(FetchContent)

FetchContent_Declare(
  libusb_src
  URL https://github.com/libusb/libusb/archive/refs/tags/v1.0.27.tar.gz
)
FetchContent_MakeAvailable(libusb_src)

set(_libusb_cfg_dir "${CMAKE_CURRENT_BINARY_DIR}/libusb_cfg")
file(MAKE_DIRECTORY "${_libusb_cfg_dir}/libusb-1.0")
file(WRITE "${_libusb_cfg_dir}/config.h" [=[
#pragma once
#define DEFAULT_VISIBILITY __attribute__((visibility("default")))
#define ENABLE_LOGGING 1
#define HAVE_CLOCK_GETTIME 1
#define HAVE_DLFCN_H 1
#define HAVE_EVENTFD 1
#define HAVE_NFDS_T 1
#define HAVE_PIPE2 1
#define HAVE_PTHREAD_CONDATTR_SETCLOCK 1
#define HAVE_PTHREAD_SETNAME_NP 1
#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_SYS_TIME_H 1
#define HAVE_TIMERFD 1
#define OS_LINUX 1
#define PLATFORM_POSIX 1
#define POLL_NFDS_TYPE nfds_t
#define PRINTF_FORMAT(a, b) __attribute__((__format__(__printf__, a, b)))
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
]=])
file(WRITE "${_libusb_cfg_dir}/libusb-1.0/libusb.h" "#include \"${libusb_src_SOURCE_DIR}/libusb/libusb.h\"\n")

set(_lu "${libusb_src_SOURCE_DIR}/libusb")
add_library(libusb_android STATIC
  "${_lu}/core.c"
  "${_lu}/descriptor.c"
  "${_lu}/hotplug.c"
  "${_lu}/io.c"
  "${_lu}/strerror.c"
  "${_lu}/sync.c"
  "${_lu}/os/events_posix.c"
  "${_lu}/os/threads_posix.c"
  "${_lu}/os/linux_usbfs.c"
  "${_lu}/os/linux_netlink.c"
)
set_target_properties(libusb_android PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)
target_compile_definitions(libusb_android PRIVATE HAVE_CONFIG_H=1)
target_compile_options(libusb_android PRIVATE -w)
target_include_directories(libusb_android
  PRIVATE "${_libusb_cfg_dir}" "${_lu}/os"
  PUBLIC "${_lu}" "${_libusb_cfg_dir}"
)
target_link_libraries(libusb_android PUBLIC log)
