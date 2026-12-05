#include "width_param.h"

namespace maburgs {

std::optional<std::string> WidthReconciler::tick(const WidthReconcileIn& in) {
  if (in.vtx_nonce != nonce_) {
    nonce_ = in.vtx_nonce;
    sent_.reset();
    held_.reset();
  }
  if (in.drone_width == in.want) {
    sent_.reset();
    return std::nullopt;
  }
  if (held_ == in.want) return std::nullopt;
  if (sent_ == in.want) {
    if (in.row_st == ParamRowState::Failed || in.row_st == ParamRowState::Unsupported ||
        in.row_st == ParamRowState::Timeout) {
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
  return std::to_string(in.want);
}

bool WidthReconciler::settled(const WidthReconcileIn& in) const {
  return !in.linked || in.drone_width == in.want || held_ == in.want;
}

std::optional<uint8_t> WidthReconciler::take_newly_held() {
  auto r = newly_held_;
  newly_held_.reset();
  return r;
}

}  // namespace maburgs
