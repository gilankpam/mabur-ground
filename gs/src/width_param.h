#pragma once
// Decides when the GS sets the drone's RADIO_WIDTH parameter so the width
// the drone reports in Telem matches the width the GS derives. Pure: the
// caller feeds the state in and performs the set itself.
#include <cstdint>
#include <optional>
#include <string>

#include "param_client.h"

namespace maburgs {

struct WidthReconcileIn {
  bool linked = false;
  uint32_t vtx_nonce = 0;
  uint8_t want = 20;            // the width the GS runs at
  uint8_t drone_width = 0;      // width in Telem; 0 = unknown
  ParamListState list = ParamListState::None;
  bool table_mismatch = false;
  int pending_row = -1;         // a param set/read already in flight
  ParamRowState row_st = ParamRowState::Idle;  // state of the RADIO_WIDTH row
  bool cal_running = false;
  uint64_t now_ms = 0;
  uint64_t row_result_ms = 0;   // the row's result_ms: stamped on every terminal outcome
};

class WidthReconciler {
 public:
  // The text to set RADIO_WIDTH to now ("20"/"40"), or nullopt.
  std::optional<std::string> tick(const WidthReconcileIn& in);
  // The caller's ParamClient::set refused the text tick() returned: forget
  // the send so a later tick retries.
  void note_send_refused();
  // True while unlinked, when the drone's width equals `want`, or when
  // `want` is held (the drone refused it; no further attempts).
  bool settled(const WidthReconcileIn& in) const;
  // True once per continuous stretch of !settled() lasting over 5000 ms of
  // in.now_ms; settling or an unlinked tick re-arms it. The caller logs it.
  bool take_mismatch_warning(const WidthReconcileIn& in);
  // Set once when a target becomes held; the caller logs it.
  std::optional<uint8_t> take_newly_held();

 private:
  uint32_t nonce_ = 0;
  std::optional<uint8_t> sent_, held_, newly_held_;
  uint64_t sent_ms_ = 0;
  std::optional<uint64_t> unsettled_since_;
  bool warned_ = false;
};

}  // namespace maburgs
