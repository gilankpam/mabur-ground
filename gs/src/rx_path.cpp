#include "rx_path.h"

#include <utility>

namespace maburgs {

RxPath::RxPath(const Config& cfg, int n_cards, Opts opts, FrameStream::Callbacks cb,
               Clock clock)
    : opts_(opts),
      clock_(std::move(clock)),
      agg_(cfg.uep_layers(), static_cast<uint32_t>(cfg.fec.seq_horizon), n_cards,
           static_cast<uint32_t>(cfg.link.arrival_guard_syms)),
      frames_({static_cast<uint64_t>(cfg.video.frame_gap_timeout_ms),
               cfg.video.frame_lookahead},
              std::move(cb)),
      gap_(cfg.video.frame_gap_timeout_ms, cfg.video.frame_gap_timeout_max_ms),
      frame_wire_(!opts.session_gate) {
  if (opts_.arrival_meta)
    agg_.set_frag_sink([this](const mabur::DecodedFrag& f) {
      if (frame_wire_)
        frames_.push_fragment(f.stream_id, f.frag.data(), f.frag.size(), clock_.now_ms(),
                              {f.body_mono_us, f.q_ms, f.enc_us, f.air_ms, f.sw_seq, true,
                               f.retx, batch_drain_us_, clock_.now_us()});
    });
  else
    agg_.set_frag_sink([this](const mabur::DecodedFrag& f) {
      if (frame_wire_)
        frames_.push_fragment(f.stream_id, f.frag.data(), f.frag.size(), clock_.now_ms());
    });
}

bool RxPath::set_frame_wire(bool on) {
  if (on == frame_wire_) return false;
  frame_wire_ = on;
  agg_.decoder().reset_continuity();
  frames_.reset();
  return true;
}

void RxPath::update_gap(uint64_t now_ms) {
  if (!opts_.adaptive_gap || now_ms < gap_update_ms_ + 1000) return;
  gap_update_ms_ = now_ms;
  for (int s = 0; s < 2; ++s) {
    gap_.update(s, agg_.decoder().newest_seq(s), agg_.decoder().repair_window_recent(s),
                now_ms);
    frames_.set_gap_timeout(s, static_cast<uint64_t>(gap_.timeout_ms(s)));
    frames_.set_gap_frame_span(s, gap_.us_per_symbol(s), gap_.margin_ms(), gap_.cap_ms());
  }
}

}  // namespace maburgs
