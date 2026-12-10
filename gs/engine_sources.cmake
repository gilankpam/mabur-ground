# Every source an in-process GS engine host compiles: the portable core, the
# receive + control subset of mabur common, and the radio files that drive
# devourer cards or a relay. Not here: fec_worker / sw_encoder / uep_encoder
# (pthread_setaffinity_np), the player's phase/osd files, and each host's own
# extras. Needs MABUR_DIR; absolute paths, so any build tree can include() it.
if(NOT MABUR_DIR)
  message(FATAL_ERROR "engine_sources.cmake needs MABUR_DIR (the mabur checkout)")
endif()
include(${CMAKE_CURRENT_LIST_DIR}/core_sources.cmake)
set(_mabur_engine_common
  crc16 gf256 sbi frag nal uep_decoder sw_wire sw_decoder frame_wire rc_proto
  profile node hevc_params hevc_bits hevc_ps hevc_slice hevc_cabac
  hevc_skip_slice toml dvr_mux raw_dvr probe_wire msp_dp siphash link_key
  nack_tracker ota_mav cal_mav)
set(MABUR_GS_ENGINE_SOURCES ${MABUR_GS_CORE_SOURCES})
foreach(_f IN LISTS _mabur_engine_common)
  list(APPEND MABUR_GS_ENGINE_SOURCES ${MABUR_DIR}/common/src/${_f}.cpp)
endforeach()
foreach(_f dot11 relay_wire relay_client radio_frontend card_scan_usb remote_card)
  list(APPEND MABUR_GS_ENGINE_SOURCES ${CMAKE_CURRENT_LIST_DIR}/src/${_f}.cpp)
endforeach()
