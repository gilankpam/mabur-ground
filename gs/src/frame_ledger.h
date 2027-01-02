// Exact loss knowledge from the send order.
//
// The drone sends video packets in a strict order and every packet says where
// it sits in it: its frame's number, its index among the frame's sources or
// repairs, and the frame's source count n and repair count r
// (mabur::sw::kFlagFrame). A card that delivers a packet has therefore passed
// everything sent before it, and what it did not deliver by then it never
// will.
//
// The rule: a packet is lost once every card has passed it and none delivered
// it. A card is not waited for longer than the hand-over time: the cards
// give the host the same packet within a fraction of a millisecond of each
// other (the radio's receive hold time plus the reader's wake-up), so what
// the leading card passed that long ago and no card delivered, no card
// will. A card that is deaf or off the channel is waited for the same time.
//
// A frame is dead (it cannot heal on its own) once more of its packets are
// lost and still missing than it has repairs. It then needs one packet for
// each loss beyond its repair count, not every lost source: verdict() names
// that many plus the frame's own share of repairs, since re-sent packets get
// lost too.
//
// A frame no card heard any packet of leaves a hole in its layer's source
// seqs between the frames around it. Its sources are lost, and it is dead,
// once the later of the two is settled.
//
// The record is the receiver's one loss source: counts() for the ladder's
// windows, wanted() for the re-send requests, may_heal() and dead() for the
// frame reassembly, oldest_seq() for how far back the decoder keeps state.
#pragma once
#include <bitset>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace maburgs {

class FrameLedger {
 public:
  struct Pkt {
    uint8_t card = 0;
    uint8_t sid = 0;        // 0 base, 1 enhance
    bool repair = false;
    bool retx = false;      // a re-send: fills its place, proves nothing about order
    uint16_t frame_no = 0;
    uint8_t idx = 0;        // among the frame's sources, or among its repairs
    uint8_t n = 0, r = 0;
    uint32_t seq = 0;       // a source's own seq, a repair's first-source seq
    uint8_t mcs = 255;      // rate the packet was heard at, 255 = unknown
    uint64_t us = 0;        // when its card handed it over (the host's clock)
  };
  struct Dead {
    uint8_t sid;
    uint32_t first_seq;
    uint8_t n;
    uint64_t frame;   // unwrapped frame number
    uint8_t mcs;      // rate its first delivered packet was heard at
  };
  // One layer's totals, booked as packets settle. They only grow.
  struct Counts {
    uint64_t pkts = 0, pkts_got = 0;   // packets settled (repairs too), and of those delivered
    uint64_t src = 0, src_lost = 0;    // sources of settled frames, and the undelivered ones of dead frames
    // The share of the above from frames heard at another rate than set_rate().
    uint64_t pkts_old = 0, pkts_got_old = 0, src_lost_old = 0;
  };

  explicit FrameLedger(int n_cards) : pos_(static_cast<size_t>(n_cards), kNone) {}

  // The longest one card hands a packet over after another.
  static constexpr uint64_t kHandOverUs = 1000;

  void on_packet(const Pkt& p);
  // Time passed with no packet: now_us on the clock of Pkt::us, read when
  // every packet stamped before it has been given to on_packet().
  void settle(uint64_t now_us);
  // The rate the drone is commanded to send at. A frame heard at another
  // rate was sent before the last change took effect: its counts book as old.
  void set_rate(uint8_t mcs) { rate_ = mcs; }
  const Counts& counts(int sid) const { return counts_[sid & 1]; }

  // For a source seq of layer sid: 1 = lost, its frame is dead and it is one
  // of the packets the frame is short of (ask for it), 0 = its frame is
  // whole, can still heal or gets what it needs from the sources before
  // this one, or the packet is not proven lost, -1 = no record of that frame.
  int verdict(uint8_t sid, uint32_t seq) const;
  // True when the frame holding this source seq is dead.
  bool dead(uint8_t sid, uint32_t seq) const;
  // True when every packet of every frame sent before the frame holding
  // this seq is settled: nothing of them is still to come but a re-send.
  bool settled_before(uint8_t sid, uint32_t seq) const;
  // True while the frame holding this source seq is incomplete, not dead and
  // not fully settled: packets of it are still to come.
  bool may_heal(uint8_t sid, uint32_t seq) const;
  // Every source seq of layer sid to ask for now (verdict() == 1), ascending
  // through the record.
  std::vector<uint32_t> wanted(uint8_t sid) const;
  // The first source seq of the oldest frame of layer sid on record.
  std::optional<uint32_t> oldest_seq(uint8_t sid) const;

  // Frames that died since the last call, oldest first; at most kMaxNewDead
  // are kept between two calls.
  std::vector<Dead> take_dead() { std::vector<Dead> d; d.swap(new_dead_); return d; }
  uint64_t dead_count(int sid) const { return dead_n_[sid & 1]; }
  uint64_t lost_packets() const { return lost_n_; }
  uint64_t late_packets() const { return late_n_; }   // delivered after being called lost
  uint64_t missing_frames() const { return missing_n_; }
  uint64_t resets() const { return resets_; }

 private:
  static constexpr int kMaxPkts = 256;      // most packets one frame's code covers, repairs included
  static constexpr size_t kKeep = 64;       // frames remembered
  static constexpr size_t kMaxNewDead = 256;
  struct Frame {
    uint64_t id = 0;
    uint8_t sid = 0, n = 0, r = 0, mcs = 255;
    uint32_t first_seq = 0;
    std::bitset<kMaxPkts> got, lost;
    int got_n = 0;
    bool dead = false;
  };
  using Pos = std::pair<int64_t, int>;   // (unwrapped frame, place in frame)
  static constexpr Pos kNone{-1, -1};

  Frame* find(uint64_t id);
  const Frame* find_seq(uint8_t sid, uint32_t seq) const;
  static int want(const Frame& f);
  void close(const Frame& f);
  bool old(uint8_t mcs) const { return rate_ != 255 && mcs != 255 && mcs != rate_; }
  void scan();
  void reset();

  std::deque<Frame> frames_;   // ascending id, gaps allowed
  std::vector<Pos> pos_;       // per card: the furthest place it delivered
  std::deque<std::pair<uint64_t, Pos>> passed_;   // when the leading card reached each place
  Pos aged_ = kNone;           // the leading card's place one hand-over time ago
  uint64_t now_us_ = 0;
  Pos cursor_{0, 0};           // everything before it is settled
  bool have_ = false;
  uint64_t newest_ = 0;        // unwrapped id of the newest frame seen
  std::vector<Dead> new_dead_;
  uint64_t dead_n_[2] = {0, 0};
  Counts counts_[2];
  uint8_t rate_ = 255;
  // Where the last settled frame of each layer ended, and the rate it was heard at.
  struct End { bool have = false; uint32_t seq = 0; uint8_t mcs = 255; };
  End end_[2];
  uint64_t lost_n_ = 0, late_n_ = 0, missing_n_ = 0, resets_ = 0;
};

}  // namespace maburgs
