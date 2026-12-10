#pragma once
// The per-card and per-stream rows of the stats snapshot, copied the same
// way for the GS core and the spotter.
#include <cstddef>

#include "aggregator.h"
#include "link_card.h"
#include "stats_exporter.h"

namespace maburgs {

// What the aggregator's CardTrack holds: counters and the per-class EMAs.
inline void fill_card_track(StatsCardIn& row, const CardTrack& t) {
  row.frames = t.frames;
  row.crc_fail = t.crc_fail;
  row.seq_expected = t.seq_expected;
  row.seq_received = t.seq_received;
  row.rx_bytes = t.rx_bytes;
  row.last_frame_us = t.last_frame_us;
  row.self_frames = t.self_frames;
  static_assert(kNumStatsClasses == kNumRfClasses, "class arrays must stay in lockstep");
  for (int k = 0; k < kNumStatsClasses; ++k) {
    auto& cls = row.classes[static_cast<size_t>(k)];
    const auto& tcls = t.cls[static_cast<size_t>(k)];
    cls.frames = tcls.frames;
    cls.bytes = tcls.bytes;
    cls.has_ema = tcls.has_ema;
    cls.rssi_ema = tcls.rssi_ema;
    cls.rssi_a_ema = tcls.rssi_a_ema;
    cls.rssi_b_ema = tcls.rssi_b_ema;
    cls.snr_ema = tcls.snr_ema;
    cls.snr_a_ema = tcls.snr_a_ema;
    cls.snr_b_ema = tcls.snr_b_ema;
    cls.evm_ema = tcls.evm_ema;
    cls.evm_a_ema = tcls.evm_a_ema;
    cls.evm_b_ema = tcls.evm_b_ema;
    cls.evm_has = tcls.evm_has;
    cls.evm_a_has = tcls.evm_a_has;
    cls.evm_b_has = tcls.evm_b_has;
  }
}

// The track plus what the card itself reports.
inline void fill_card_row(StatsCardIn& row, const CardTrack& t, LinkCard& card) {
  fill_card_track(row, t);
  row.up = card.alive();
  row.foreign = card.foreign();
  row.tx_frames = card.tx_frames();
  row.tx_fail = card.tx_fail();
  row.relay = card.relay_stats();
  row.kind = row.relay ? "relay" : "usb";
  row.snr_ok = card.caps().snr_ok;
}

// `st` is a UepDecoder::LayerStats.
template <class LayerStats>
void fill_stream_row(StatsStreamIn& o, const LayerStats& st) {
  o.bodies = st.bodies;
  o.subblocks_failed = st.subblocks_failed;
  o.bodies_corrupt = st.bodies_corrupt;
  o.subblocks_salvaged = st.subblocks_salvaged;
  o.arr_salvage_only = st.arr_salvage_only;
  o.syms_recovered = st.syms_recovered;
  o.syms_recovered_arrived = st.syms_recovered_arrived;
  o.syms_abandoned = st.syms_abandoned;
  o.syms_abandoned_stale = st.syms_abandoned_stale;
  o.symbols_in = st.symbols_in;
  o.symbols_stale = st.symbols_stale;
  o.symbols_bad_cfg = st.symbols_bad_cfg;
  o.rows_in_flight = st.rows_in_flight;
  o.arr_expected = st.arr_expected;
  o.arr_arrived = st.arr_arrived;
  o.arr_expected_stale = st.arr_expected_stale;
  o.arr_arrived_stale = st.arr_arrived_stale;
  o.arr_late = st.arr_late;
}

}  // namespace maburgs
