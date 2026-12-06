#pragma once
#include <cstdint>
#include <vector>

namespace maburgs {

struct CardSnapshot {
  bool alive = false;
  double rssi_ema = 0.0;     // best-chain RSSI, raw dBm+110 (CardTrack::rssi_ema)
  uint64_t last_frame_us = 0;
};

struct TxSelectorCfg {
  int pinned = -1;
  double switch_margin_db = 3.0;
  int hold_ms = 2000;
  int card_dead_ms = 1500;
};

// Picks the uplink (RCF) TX card. Hysteresis + a dead-card override, same as
// before; it now compares RSSI, not SNR: the CPE510 relay's SNR is not a
// second measurement (its noise floor is a constant, so SNR is just
// RSSI + 95; docs/cpe510-relay.md), and RSSI is honest on every card type.
class TxSelector {
 public:
  TxSelector(TxSelectorCfg cfg, int n_cards);
  int update(const std::vector<CardSnapshot>& cards, uint64_t now_us);
  int selected() const;
  uint64_t switches() const;

 private:
  TxSelectorCfg cfg_;
  int n_cards_;
  int selected_ = 0;
  int challenger_ = -1;
  uint64_t challenge_since_us_ = 0;
  uint64_t switches_ = 0;

  bool dead(const CardSnapshot& c, uint64_t now_us) const;
  int best_alive(const std::vector<CardSnapshot>& cards,
                 uint64_t now_us) const;
};

// Resolve a configured radio.tx_card against the cards actually present.
// Returns -1 (auto-select) when the pin names a card the scan did not find:
// a missing antenna must not cost the whole uplink, and TxSelector already
// treats a pinned card that dies the same way.
inline int effective_tx_card(int configured, int n_cards) {
  return configured >= 0 && configured < n_cards ? configured : -1;
}

}  // namespace maburgs
