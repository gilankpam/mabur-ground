#include <algorithm>
#include "rx_path.h"

#include <utility>

#include "block_limits.h"
#include "mabur/uep_encoder.h"

namespace maburgs {

Config loss_rules_for(Config c, const std::vector<LinkCard*>& cards,
                      const std::function<void(const std::string&)>& log) {
  const bool relay = std::any_of(cards.begin(), cards.end(),
                                 [](const LinkCard* k) { return k->relay_stats().has_value(); });
  const bool any = c.link.exact_loss || c.link.enh_lost_demote || c.link.decide_on_loss ||
                   c.video.enh_skip_ms != 0;
  if (!relay || !any) return c;
  c.link.exact_loss = c.link.enh_lost_demote = c.link.decide_on_loss = false;
  c.video.enh_skip_ms = 0;
  if (log)
    log("relay card: link.exact_loss, link.enh_lost_demote, link.decide_on_loss and "
        "video.enh_skip_ms are not used");
  return c;
}

RxPath::RxPath(const Config& cfg, int n_cards, Opts opts, FrameStream::Callbacks cb,
               Clock clock)
    : opts_(opts),
      clock_(std::move(clock)),
      // The decoder never reads the overhead.
      agg_(mabur::video_layers(0.5), block_limits().seq_horizon, n_cards,
           block_limits().arrival_guard),
      frames_({static_cast<uint64_t>(cfg.video.frame_gap_timeout_ms),
               cfg.video.frame_lookahead, FrameStreamCfg{}.stall_reset_ms,
               static_cast<uint64_t>(cfg.link.exact_loss ? std::max(1, cfg.video.enh_skip_ms)
                                                         : cfg.video.enh_skip_ms)},
              std::move(cb)),
      gap_(cfg.video.frame_gap_timeout_ms, cfg.video.frame_gap_timeout_max_ms),
      frame_wire_(!opts.session_gate) {
  if (cfg.link.exact_loss) frames_.set_ledger(&agg_.ledger());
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
    // 0 = nothing heard on the layer yet; as a seq it would make the first
    // real one read as an advance of billions.
    if (const uint64_t newest = agg_.decoder().newest_seq(s))
      gap_.update(s, newest, agg_.decoder().repair_window_recent(s), now_ms);
    frames_.set_gap_timeout(s, static_cast<uint64_t>(gap_.timeout_ms(s)));
    frames_.set_gap_frame_span(s, gap_.us_per_symbol(s), gap_.margin_ms(), gap_.cap_ms());
  }
}

}  // namespace maburgs
