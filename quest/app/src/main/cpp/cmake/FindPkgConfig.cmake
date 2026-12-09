# Android NDK CMake shim for devourer's `find_package(PkgConfig REQUIRED)`
# and `pkg_check_modules(libusb REQUIRED IMPORTED_TARGET libusb-1.0)`.
set(PkgConfig_FOUND TRUE)
set(PKG_CONFIG_FOUND TRUE)

function(pkg_check_modules _prefix)
  if("${_prefix}" STREQUAL "libusb")
    if(NOT TARGET PkgConfig::libusb)
      add_library(PkgConfig::libusb INTERFACE IMPORTED GLOBAL)
      set_target_properties(PkgConfig::libusb PROPERTIES
        INTERFACE_LINK_LIBRARIES libusb_android
      )
    endif()
    set(${_prefix}_FOUND TRUE PARENT_SCOPE)
  endif()
endfunction()
