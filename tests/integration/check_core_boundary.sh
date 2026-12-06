#!/usr/bin/env bash
# GsCore (gs_core.h / gs_core.cpp) stays free of host I/O: no printing,
# environment, clock, sleep, randomness, thread, socket, signal handler, and no
# include of a host-side module. Usage: check_core_boundary.sh <gs/src dir>
# Comments count: a forbidden token in a comment fails too, so the core's
# comments describe behaviour without naming the host facilities.
set -u
dir=${1:?usage: $0 <gs/src dir>}
tokens='\b(fprintf|puts|fputs|getenv|fopen|steady_clock|system_clock|clock_gettime|sleep_for|usleep|nanosleep|random_device)\b|std::cout|std::cerr|std::thread|\b(printf|socket|signal|rand|srand)\('
mods='au_ring|au_ring_sink|au_doorbell|au_log|udp_sink|debug_session|log_writer|mav_endpoint|cal_control|rec_control|gs_config_apply|body_queue|radio_frontend|remote_card|card_scan|stats_sink'
incs='^[[:space:]]*#[[:space:]]*include[[:space:]]*[<"]([^>"]*/)?('"$mods"')(\.h)?[>"]'
rc=0
for f in gs_core.h gs_core.cpp; do
  if [ ! -f "$dir/$f" ]; then echo "FAIL: missing $dir/$f"; rc=1; continue; fi
  out=$(grep -nE -e "$tokens" -e "$incs" "$dir/$f")
  st=$?
  if [ $st -gt 1 ]; then echo "FAIL: grep could not read $dir/$f"; rc=1
  elif [ $st -eq 0 ]; then printf '%s\n' "$out" | sed "s|^|$f:|"; rc=1; fi
done
[ $rc -eq 0 ] && echo "PASS: gs_core is free of host I/O"
exit $rc
