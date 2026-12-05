#include "width_param.h"

namespace maburgs {

std::optional<std::string> WidthReconciler::tick(const WidthReconcileIn& in) {
  if (in.vtx_nonce != nonce_) {
    nonce_ = in.vtx_nonce;
    sent_.reset();
    held_.reset();
    newly_held_.reset();
  }
  // A held target stays held only while it is the target: a ladder or pin
  // change away from it re-arms the attempt.
  if (held_ && *held_ != in.want) {
    held_.reset();
    newly_held_.reset();
  }
  if (in.drone_width == in.want) {
    sent_.reset();
    return std::nullopt;
  }
  if (held_ == in.want) return std::nullopt;
  if (sent_ == in.want) {
    // A terminal row state is this send's failure only when it was stamped
    // at or after the send; an older one is left over from an earlier set.
    if (in.row_result_ms >= sent_ms_ && (in.row_st == ParamRowState::Failed ||
                                         in.row_st == ParamRowState::Unsupported ||
                                         in.row_st == ParamRowState::Timeout)) {
      held_ = in.want;
      newly_held_ = in.want;
      sent_.reset();
    }
    return std::nullopt;
  }
  if (!in.linked || in.list != ParamListState::Complete || in.table_mismatch ||
      in.drone_width == 0 || in.pending_row >= 0 || in.cal_running)
    return std::nullopt;
  sent_ = in.want;
  sent_ms_ = in.now_ms;
  return std::to_string(in.want);
}

void WidthReconciler::note_send_refused() {
  sent_.reset();
}

bool WidthReconciler::settled(const WidthReconcileIn& in) const {
  return !in.linked || in.drone_width == in.want || held_ == in.want;
}

bool WidthReconciler::take_mismatch_warning(const WidthReconcileIn& in) {
  if (settled(in)) {
    unsettled_since_.reset();
    warned_ = false;
    return false;
  }
  if (!unsettled_since_) unsettled_since_ = in.now_ms;
  if (warned_ || in.now_ms - *unsettled_since_ <= 5000) return false;
  warned_ = true;
  return true;
}

std::optional<uint8_t> WidthReconciler::take_newly_held() {
  auto r = newly_held_;
  newly_held_.reset();
  return r;
}

}  // namespace maburgs
