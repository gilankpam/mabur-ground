#pragma once
// ReplayCard: the one card of a gs-mode replay. There is no radio: the
// replay feeds the recorded bodies to the core itself, so this card only
// records what the core sends (`sent`, for the control trace and the
// synthetic DISC_ACK) and keeps the channel and width it is told. Always
// ready and alive, no sensors, never a scout.
#include <cstdint>
#include <vector>

#include "link_card.h"

namespace webgs {

class ReplayCard final : public maburgs::LinkCard {
 public:
  ReplayCard(uint8_t ch, uint8_t width_mhz) : ch_(ch), width_(width_mhz) {}
  std::vector<std::vector<uint8_t>> sent;

  bool open_and_start() override { return true; }
  void stop() override {}
  bool ready() const override { return true; }
  bool alive() const override { return true; }
  maburgs::CardCaps caps() const override {
    maburgs::CardCaps c;
    c.valid = true;
    c.chip = "replay";
    c.tx_chains = c.rx_chains = 1;
    c.snr_ok = true;
    return c;
  }
  uint64_t rx_frames() const override { return 0; }
  uint64_t foreign() const override { return 0; }
  bool send_control(const std::vector<uint8_t>& body) override {
    sent.push_back(body);
    ++tx_;
    return true;
  }
  uint64_t tx_frames() const override { return tx_; }
  uint64_t tx_fail() const override { return 0; }
  bool set_width(uint8_t ch, uint8_t width_mhz) override {
    ch_ = ch;
    width_ = width_mhz;
    return true;
  }
  uint8_t channel() const override { return ch_; }
  uint8_t width() const override { return width_; }
  int tuned_central() override { return -1; }
  bool can_scout() const override { return false; }
  bool retune(uint8_t ch) override {
    ch_ = ch;
    return true;
  }
  maburgs::ScoutEnergy read_energy(bool) override { return {}; }
  maburgs::ScoutEnergy read_energy_scout() override { return {}; }
  maburgs::ScoutFrames frames() const override { return {}; }

 private:
  uint8_t ch_, width_;
  uint64_t tx_ = 0;
};

}  // namespace webgs
