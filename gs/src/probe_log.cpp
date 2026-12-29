#include "probe_log.h"

#include <algorithm>

namespace maburgs {

namespace {
std::string header(int bpb) { return "probelog 3 bpb=" + std::to_string(bpb); }
}  // namespace

ProbeLog::ProbeLog(LogWriter& w, const std::string& dir, int bpb)
    : w_(w), bpb_(bpb), header_bpb_(bpb), s_(w.open(dir, "probe.log", header(bpb))) {}

void ProbeLog::set_bpb(int bpb) {
  if (bpb == bpb_) return;
  bpb_ = bpb;
  w_.set_header(s_, header(bpb));  // what a later rotate() opens the next file on
}

void ProbeLog::rotate(const std::string& dir) {
  if (w_.reopen(s_, dir)) header_bpb_ = bpb_;
}

void ProbeLog::row(double t_ms, uint32_t seq, int mcs, int bw, uint16_t enh_fid,
                    int blocks_ok, uint32_t card_mask, double snr0,
                    double snr1, double evm0, double evm1, double first_ms) {
  if (s_ == LogWriter::kBadStream) return;
  if (bpb_ != header_bpb_) {
    const std::string h = header(bpb_);
    w_.line(s_, h.data(), h.size());
    header_bpb_ = bpb_;
  }
  char b[200];
  const int n = std::snprintf(
      b, sizeof(b), "%.0f %u %d %d %u %d %u %.1f %.1f %.1f %.1f %.3f", t_ms,
      seq, mcs, bw, enh_fid, blocks_ok, card_mask, snr0, snr1, evm0, evm1, first_ms);
  if (n > 0)
    w_.line(s_, b, std::min(static_cast<size_t>(n), sizeof(b) - 1));
}

}  // namespace maburgs
