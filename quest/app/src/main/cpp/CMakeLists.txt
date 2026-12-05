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

# Receive + control subset shared with web/CMakeLists.txt, plus native UDP relay_transport.
add_library(mabur_quest_core STATIC
  ${GROUND_DIR}/web/src/web_gs.cpp
  ${GROUND_DIR}/web/src/osd_screen.cpp
  ${GROUND_DIR}/web/src/spotter_follow.cpp
  ${GROUND_DIR}/web/src/web_phase.cpp
  ${GROUND_DIR}/gs/player/src/phase_lock.cpp
  ${GROUND_DIR}/gs/player/src/gs_font.cpp
  ${GROUND_DIR}/gs/player/src/gs_draw.cpp
  ${GROUND_DIR}/gs/player/src/gs_layer.cpp
  ${GROUND_DIR}/gs/player/src/gs_compact.cpp
  ${GROUND_DIR}/gs/player/src/colortrans.cpp
  ${MABUR_DIR}/common/src/crc16.cpp
  ${MABUR_DIR}/common/src/gf256.cpp
  ${MABUR_DIR}/common/src/sbi.cpp
  ${MABUR_DIR}/common/src/frag.cpp
  ${MABUR_DIR}/common/src/nal.cpp
  ${MABUR_DIR}/common/src/uep_decoder.cpp
  ${MABUR_DIR}/common/src/sw_wire.cpp
  ${MABUR_DIR}/common/src/sw_decoder.cpp
  ${MABUR_DIR}/common/src/frame_wire.cpp
  ${MABUR_DIR}/common/src/rc_proto.cpp
  ${MABUR_DIR}/common/src/profile.cpp
  ${MABUR_DIR}/common/src/node.cpp
  ${MABUR_DIR}/common/src/hevc_params.cpp
  ${MABUR_DIR}/common/src/hevc_bits.cpp
  ${MABUR_DIR}/common/src/hevc_ps.cpp
  ${MABUR_DIR}/common/src/hevc_slice.cpp
  ${MABUR_DIR}/common/src/hevc_cabac.cpp
  ${MABUR_DIR}/common/src/hevc_skip_slice.cpp
  ${MABUR_DIR}/common/src/toml.cpp
  ${MABUR_DIR}/common/src/dvr_mux.cpp
  ${MABUR_DIR}/common/src/raw_dvr.cpp
  ${MABUR_DIR}/common/src/probe_wire.cpp
  ${MABUR_DIR}/common/src/msp_dp.cpp
  ${MABUR_DIR}/common/src/siphash.cpp
  ${MABUR_DIR}/common/src/link_key.cpp
  ${MABUR_DIR}/common/src/nack_tracker.cpp
  ${MABUR_DIR}/common/src/ota_mav.cpp
  ${MABUR_DIR}/common/src/sha256.cpp
  ${MABUR_DIR}/common/src/cal_mav.cpp
  ${GROUND_DIR}/gs/src/aggregator.cpp
  ${GROUND_DIR}/gs/src/frame_stream.cpp
  ${GROUND_DIR}/gs/src/slice_assembler.cpp
  ${GROUND_DIR}/gs/src/frame_file_source.cpp
  ${GROUND_DIR}/gs/src/config.cpp
  ${GROUND_DIR}/gs/src/link_health.cpp
  ${GROUND_DIR}/gs/src/probe_track.cpp
  ${GROUND_DIR}/gs/src/ladder_residual.cpp
  ${GROUND_DIR}/gs/src/vrx_controller.cpp
  ${GROUND_DIR}/gs/src/rendezvous.cpp
  ${GROUND_DIR}/gs/src/ladder_controller.cpp
  ${GROUND_DIR}/gs/src/rung_store.cpp
  ${GROUND_DIR}/gs/src/rcf_slot.cpp
  ${GROUND_DIR}/gs/src/rtt_estimator.cpp
  ${GROUND_DIR}/gs/src/dot11.cpp
  ${GROUND_DIR}/gs/src/uplink_delivery.cpp
  ${GROUND_DIR}/gs/src/mav_tunnel.cpp
  ${GROUND_DIR}/gs/src/param_client.cpp
  ${GROUND_DIR}/gs/src/drone_ident.cpp
  ${GROUND_DIR}/gs/src/update_client.cpp
  ${GROUND_DIR}/gs/src/msp_sink.cpp
  ${GROUND_DIR}/gs/src/relay_wire.cpp
  ${GROUND_DIR}/gs/src/relay_client.cpp
  ${GROUND_DIR}/gs/src/relay_transport.cpp
  ${GROUND_DIR}/gs/src/channel_core.cpp
  ${GROUND_DIR}/gs/src/channel_plan.cpp
  ${GROUND_DIR}/gs/src/channel_scout.cpp
  ${GROUND_DIR}/gs/src/channel_ranker.cpp
  ${GROUND_DIR}/gs/src/boot_pick.cpp
  ${GROUND_DIR}/gs/src/hop_controller.cpp
  ${GROUND_DIR}/gs/src/hop_ranker.cpp
  ${GROUND_DIR}/gs/src/hop_verdict.cpp
  ${GROUND_DIR}/gs/src/inflight_scout.cpp
  ${GROUND_DIR}/gs/src/pair_pick.cpp
  ${GROUND_DIR}/gs/src/radio_frontend.cpp
  ${GROUND_DIR}/gs/src/card_scan_usb.cpp
  ${GROUND_DIR}/gs/src/remote_card.cpp
  ${GROUND_DIR}/gs/src/window_sampler.cpp
  ${GROUND_DIR}/gs/src/cal_analysis.cpp
  ${GROUND_DIR}/gs/src/cal_plan.cpp
  ${GROUND_DIR}/gs/src/auto_walls.cpp
  ${GROUND_DIR}/gs/src/cal_session.cpp
  ${GROUND_DIR}/gs/src/cal_picker.cpp
  ${GROUND_DIR}/gs/src/cal_log.cpp
  ${GROUND_DIR}/gs/src/cal_wiring.cpp
  ${GROUND_DIR}/gs/src/log_writer.cpp
)
target_include_directories(mabur_quest_core PUBLIC
  ${GROUND_DIR}/web/src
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
