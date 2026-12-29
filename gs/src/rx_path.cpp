#include <algorithm>
#include "rx_path.h"

#include <utility>

#include "block_limits.h"
#include "mabur/sbi.h"
#include "mabur/video_blocks.h"

namespace maburgs {

RxPath::RxPath(const Config& cfg, int n_cards, Opts opts, FrameStream::Callbacks cb,
               Clock clock)
    : opts_(opts),
      clock_(std::move(clock)),
      agg_(mabur::video_layers(1, 0.5), block_limits(1).seq_horizon, n_cards,
           block_limits(1).arrival_guard),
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

void RxPath::follow_blocks(const mabur::node::RxBody& m) {
  if (!m.crc_ok) return;  // the size sits outside the per-block CRCs
  const int bp = mabur::sbi_peek_block_payload(m.body.data(), m.body.size());
  int blocks = mabur::video_blocks_for(bp);
  // A lone block of no known size is a packet of a frame cut evenly, which
  // only a one-block sender makes (it never cuts to another count's size).
  if (blocks == 0 && bp > 0 && m.body[6] == 1 &&
      bp < static_cast<int>(mabur::sw::kSwHeaderLen) + mabur::video_symbol_size(1))
    blocks = 1;
  if (blocks == 0 || blocks == agg_.blocks_per_packet()) return;
  const int sid = mabur::sbi_peek_stream_id(m.body.data(), m.body.size());
  if (sid != 0 && sid != 1 && sid != mabur::kProbeStreamId) return;
  agg_.set_blocks(blocks);
  frames_.reset();
  // The learned rate and window count blocks of the old size, and the new seqs
  // start anywhere. The next update_gap puts the restarted policy in force.
  gap_.reset();
  gap_update_ms_ = 0;
  if (blocks_sink_) blocks_sink_(blocks);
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
