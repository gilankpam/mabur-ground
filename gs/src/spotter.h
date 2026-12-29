#pragma once
// Spotter: the in-process receive-only engine. It receives the link another GS
// flies and transmits nothing: there is no send path by construction (it
// holds no GsCore and never calls a card's send_control) and no rendezvous,
// ladder or slotter exists.
//
// The receive path is maburgs's own RxPath (gs/src/rx_path.h): Aggregator
// (FEC) -> FrameStream -> EngineIo::on_au, without the session gate (there is no
// session to gate on: video is always decoded). Its op point is fixed at the
// configured width (no MCS; the mcs readout comes off the air: the last
// base-stream body's RX rate).
//
// A drone restart (Telem tlm_seq stepping back, DroneRestartDetector) resets
// the decoder's continuity and the FrameStream. A channel move resets
// nothing: the FrameStream closes the gap as truncated AUs and the decoder
// re-arms on the next IRAP.
//
// With a card it runs SpotterFollow (spotter_follow.h): every CRC-good
// body's rx channel and every parsed T_RCF's (hop_ch, hop_epoch) feed it,
// tick() retunes the card toward desired() and reports on_card_channel once
// the card is ready() on it. No tag check: the hop order rides the RCF in
// the clear.
//
// The MSP OSD stream (stream_id 4) is decoded into EngineIo::on_msp.
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "config.h"
#include "drone_restart.h"
#include "engine.h"
#include "link_card.h"
#include "link_health.h"
#include "mabur/rc_proto.h"
#include "msp_sink.h"
#include "rx_path.h"
#include "spotter_follow.h"
#include "gs_engine.h"

namespace maburgs {

class Spotter final : public Engine {
 public:
  struct Opts {
    bool adaptive_gap = true;   // false: AU parity with maburgs --dry-run
  };
  // width: the page's pick. cards: the one card it follows the link with;
  // empty in a replay (the channel is then start_ch). The card outlives
  // this object.
  Spotter(const maburgs::Config& cfg, uint8_t start_ch, int width,
          std::vector<maburgs::LinkCard*> cards, EngineIo io, Opts opts);
  Spotter(const Spotter&) = delete;
  Spotter& operator=(const Spotter&) = delete;

  void begin_pass(uint64_t now_us) override;
  void on_rx(const mabur::node::RxBody& m, uint64_t batch_drain_us) override;
  void tick(uint64_t now_us) override;
  EngineStats stats() override;
  // Video-tail resets so far (drone restarts).
  uint64_t resets() const { return resets_; }
  const maburgs::LinkHealthAssembler& health() const { return lha_; }

 private:
  void reset_video_();
  void step_follow_(double now_ms);

  EngineIo io_;
  // Newest clock seen (on_rx stamp or tick): RxPath's clock.
  uint64_t now_us_ = 0;
  maburgs::LinkHealthAssembler lha_;
  Au cur_;
  maburgs::RxPath rx_;
  std::unique_ptr<maburgs::MspSink> msp_;   // null when [msp] enable = false
  uint64_t msp_tick_ms_ = 0;
  maburgs::DroneRestartDetector restart_;
  maburgs::LinkHealth last_health_;
  maburgs::OpPoint op_;                     // fixed: configured width only
  int air_mcs_ = -1;                        // last base-stream RX mcs
  std::optional<mabur::rc::Telem> telem_;
  uint64_t aus_truncated_base_ = 0;
  uint64_t blocks_log_next_ms_ = 0;         // the block-switch line: at most one a second
  uint64_t telem_rx_ms_ = 0;
  uint64_t resets_ = 0;
  std::string key_fp_;
  std::vector<maburgs::LinkCard*> cards_;
  const uint8_t start_ch_;
  std::unique_ptr<SpotterFollow> follow_;    // with a card only
  uint8_t rx_ch_cur_ = 0;                    // on_rx's body channel, read by the rc sink
  std::optional<uint8_t> follow_reported_;   // last channel reported to the follower as ready
};

}  // namespace maburgs
