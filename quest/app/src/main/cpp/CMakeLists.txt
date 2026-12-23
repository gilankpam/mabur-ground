cmake_minimum_required(VERSION 3.22.1)
project(mabur_quest CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(GROUND_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)

if(EXISTS "${GROUND_DIR}/third_party/mabur/common/CMakeLists.txt")
  set(MABUR_DIR "${GROUND_DIR}/third_party/mabur")
elseif(EXISTS "${GROUND_DIR}/../mabur/common/CMakeLists.txt")
  set(MABUR_DIR "${GROUND_DIR}/../mabur")
else()
  message(FATAL_ERROR "mabur checkout not found under third_party/mabur or ../mabur")
endif()

if(EXISTS "${GROUND_DIR}/../devourer/CMakeLists.txt")
  set(DEVOURER_DIR "${GROUND_DIR}/../devourer")
elseif(EXISTS "${MABUR_DIR}/third_party/devourer/CMakeLists.txt")
  set(DEVOURER_DIR "${MABUR_DIR}/third_party/devourer")
elseif(EXISTS "${GROUND_DIR}/../mabur/third_party/devourer/CMakeLists.txt")
  set(DEVOURER_DIR "${GROUND_DIR}/../mabur/third_party/devourer")
else()
  message(FATAL_ERROR "devourer checkout not found under ../devourer or third_party/devourer")
endif()

# Provide static libusb-1.0 and a PkgConfig::libusb shim for devourer.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/libusb_android.cmake)
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

foreach(opt 8814 JAGUAR2_8822B JAGUAR2_8821C 8733B KESTREL_8852B KESTREL_8852C)
  set(DEVOURER_${opt} OFF CACHE BOOL "" FORCE)
endforeach()
set(DEVOURER_JAGUAR3_8822E ON CACHE BOOL "" FORCE)
set(DEVOURER_JAGUAR3_8822C ON CACHE BOOL "" FORCE)
set(DEVOURER_JAGUAR1 ON CACHE BOOL "" FORCE)
set(DEVOURER_LOG_MAX_LEVEL ERROR CACHE STRING "" FORCE)
add_subdirectory(${DEVOURER_DIR} ${CMAKE_BINARY_DIR}/devourer EXCLUDE_FROM_ALL)

# The shared in-process engine (GsEngine / Spotter, the core, the cards) from
# gs/, the player's phase/OSD/HUD files, and the Quest's OTA extras.
include(${GROUND_DIR}/gs/engine_sources.cmake)
add_library(mabur_quest_core STATIC
  ${MABUR_GS_ENGINE_SOURCES}
  ${MABUR_DIR}/common/src/osd_rec.cpp
  ${MABUR_DIR}/common/src/sha256.cpp
  ${GROUND_DIR}/gs/src/relay_transport.cpp
  ${GROUND_DIR}/gs/src/update_client.cpp
  ${GROUND_DIR}/gs/player/src/phase_driver.cpp
  ${GROUND_DIR}/gs/player/src/phase_lock.cpp
  ${GROUND_DIR}/gs/player/src/osd_source.cpp
  ${GROUND_DIR}/gs/player/src/gs_snapshot.cpp
  ${GROUND_DIR}/gs/player/src/gs_font.cpp
  ${GROUND_DIR}/gs/player/src/gs_draw.cpp
  ${GROUND_DIR}/gs/player/src/gs_layer.cpp
  ${GROUND_DIR}/gs/player/src/gs_compact.cpp
  ${GROUND_DIR}/gs/player/src/colortrans.cpp
)
target_include_directories(mabur_quest_core PUBLIC
  ${MABUR_DIR}/common/include
  ${GROUND_DIR}/gs/src
  ${GROUND_DIR}/gs/player/src
  ${GROUND_DIR}/third_party
  ${MABUR_DIR}/third_party
  ${DEVOURER_DIR}/src
)
target_compile_options(mabur_quest_core PRIVATE -O2)
target_link_libraries(mabur_quest_core PUBLIC devourer PkgConfig::libusb)

find_package(OpenXR REQUIRED CONFIG)

add_library(mabur_quest SHARED
  jni_bridge.cpp
  quest_gs_engine.cpp
  hevc_decoder.cpp
  xr_app.cpp
  gl_renderer.cpp
  spatial_state.cpp
)
target_compile_definitions(mabur_quest PRIVATE
  XR_USE_PLATFORM_ANDROID=1
  XR_USE_GRAPHICS_API_OPENGL_ES=1
  XR_USE_TIMESPEC=1
)
target_include_directories(mabur_quest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_options(mabur_quest PRIVATE -fexperimental-library)
target_link_libraries(mabur_quest PRIVATE
  mabur_quest_core
  OpenXR::openxr_loader
  EGL
  GLESv3
  mediandk
  android
  log
)
