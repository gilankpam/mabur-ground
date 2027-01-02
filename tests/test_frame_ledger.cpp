// FrameLedger, exact loss from the send order.
#include "mtest.h"
#include "frame_ledger.h"
using maburgs::FrameLedger;

namespace {
// Frame f of layer sid holds n sources and r repairs; its first source seq is 100*f.
FrameLedger::Pkt pk(int card, int f, int place, int n = 4, int r = 2, int sid = 0) {
  FrameLedger::Pkt p;
  p.card = static_cast<uint8_t>(card);
  p.sid = static_cast<uint8_t>(sid);
  p.frame_no = static_cast<uint16_t>(f);
  p.n = static_cast<uint8_t>(n);
  p.r = static_cast<uint8_t>(r);
  p.repair = place >= n;
  p.idx = static_cast<uint8_t>(p.repair ? place - n : place);
  p.seq = static_cast<uint32_t>(100 * f + (p.repair ? 0 : place));
  return p;
}
}  // namespace

TEST(one_card_a_hole_the_repairs_cover_is_not_dead) {
  FrameLedger L(1);
  for (int k : {0, 2, 3, 4, 5}) L.on_packet(pk(0, 7, k));
  CHECK(L.lost_packets() == 1);
  CHECK(!L.dead(0, 701));
  CHECK(L.verdict(0, 701) == 0);   // lost, but the frame healed
  CHECK(L.dead_count(0) == 0);
}

TEST(one_card_dead_the_moment_losses_exceed_the_repairs) {
  FrameLedger L(1);
  L.on_packet(pk(0, 7, 0));
  L.on_packet(pk(0, 7, 3));   // 1 and 2 lost: as many as repairs, may still heal
  CHECK(!L.dead(0, 700));
  L.on_packet(pk(0, 7, 5));   // repair 0 lost too: three lost, two repairs
  CHECK(L.dead(0, 700));
  // One packet short. The ask carries the frame's own protection, 6 packets
  // for every 4 it is short of: two here.
  CHECK(L.verdict(0, 701) == 1);
  CHECK(L.verdict(0, 702) == 1);
  CHECK(L.verdict(0, 700) == 0);   // delivered
  CHECK(L.verdict(0, 999) == -1);  // no such frame on record
  const auto d = L.take_dead();
  CHECK(d.size() == 1 && d[0].first_seq == 700 && d[0].n == 4);
}

TEST(a_tail_loss_is_known_when_the_next_frame_starts) {
  FrameLedger L(1);
  L.on_packet(pk(0, 7, 0));
  CHECK(L.dead_count(0) == 0);          // nothing later heard: nothing proven
  L.on_packet(pk(0, 8, 0, 4, 2, 1));    // the next frame: all of frame 7's rest is lost
  CHECK(L.dead_count(0) == 1);
  CHECK(L.settled_before(1, 800));
}

TEST(a_dead_frame_asks_for_its_shortfall_with_the_frames_own_margin_not_every_lost_source) {
  FrameLedger L(1);
  // 12 sources, 6 repairs: sources 1 to 8 lost, 10 of 18 delivered.
  for (int k : {0, 9, 10, 11, 12, 13, 14, 15, 16, 17}) L.on_packet(pk(0, 7, k, 12, 6));
  CHECK(L.dead(0, 700));
  // Two packets short of twelve, asked at 18 for every 12: the first three
  // lost sources, not all eight.
  CHECK(L.verdict(0, 701) == 1);
  CHECK(L.verdict(0, 702) == 1);
  CHECK(L.verdict(0, 703) == 1);
  CHECK(L.verdict(0, 704) == 0);
  CHECK(L.verdict(0, 708) == 0);
  // One re-send lands: one short, two asked, the earliest still missing.
  FrameLedger::Pkt re = pk(0, 7, 1, 12, 6);
  re.retx = true;
  L.on_packet(re);
  CHECK(L.verdict(0, 701) == 0);
  CHECK(L.verdict(0, 702) == 1);
  CHECK(L.verdict(0, 703) == 1);
  CHECK(L.verdict(0, 704) == 0);
  // A second one, any of them, makes the frame whole: twelve of eighteen.
  re = pk(0, 7, 3, 12, 6);
  re.retx = true;
  L.on_packet(re);
  CHECK(L.verdict(0, 702) == 0);
  CHECK(!L.dead(0, 700));
}

TEST(a_frame_without_repairs_asks_for_exactly_what_it_lost) {
  FrameLedger L(1);
  for (int k : {0, 3}) L.on_packet(pk(0, 7, k, 4, 0));
  L.on_packet(pk(0, 8, 0, 4, 0, 1));
  CHECK(L.dead(0, 700));
  CHECK(L.verdict(0, 701) == 1);
  CHECK(L.verdict(0, 702) == 1);
}

TEST(a_frame_that_dies_while_still_arriving_asks_as_its_losses_grow) {
  FrameLedger L(1);
  // 6 sources, 2 repairs. Sources 1, 2, 3 lost: dead with half the frame still to come.
  L.on_packet(pk(0, 7, 0, 6, 2));
  L.on_packet(pk(0, 7, 4, 6, 2));
  CHECK(L.dead(0, 700));
  CHECK(L.verdict(0, 701) == 1);   // three lost, two repairs: one short, two asked (8 for every 6)
  CHECK(L.verdict(0, 702) == 1);
  CHECK(L.verdict(0, 703) == 0);
  L.on_packet(pk(0, 7, 6, 6, 2));  // source 5 lost as well: two short, three asked
  CHECK(L.verdict(0, 703) == 1);
  CHECK(L.verdict(0, 705) == 0);
}

TEST(a_card_is_waited_for_one_hand_over_time_and_no_longer) {
  auto at = [](FrameLedger::Pkt p, uint64_t us) { p.us = us; return p; };
  FrameLedger L(2);
  L.on_packet(at(pk(0, 7, 0), 10000));
  L.on_packet(at(pk(1, 7, 0), 10010));
  L.on_packet(at(pk(0, 7, 2), 10300));   // card 0 missed place 1
  L.settle(10300 + FrameLedger::kHandOverUs - 1);
  CHECK(L.lost_packets() == 0);          // card 1 may still hand it over
  L.settle(10300 + FrameLedger::kHandOverUs);
  CHECK(L.lost_packets() == 1);          // it did not: lost, with card 1 still at place 0
  L.on_packet(at(pk(1, 7, 1), 12000));   // handed over after all: counted as late
  CHECK(L.late_packets() == 1);
}

TEST(a_packet_the_other_card_hands_over_in_time_is_not_lost) {
  auto at = [](FrameLedger::Pkt p, uint64_t us) { p.us = us; return p; };
  FrameLedger L(2);
  L.on_packet(at(pk(0, 7, 0), 10000));
  L.on_packet(at(pk(1, 7, 0), 10010));
  L.on_packet(at(pk(0, 7, 2), 10300));
  L.on_packet(at(pk(1, 7, 1), 10900));
  L.on_packet(at(pk(1, 7, 2), 10900));
  L.settle(20000);
  CHECK(L.lost_packets() == 0);
  CHECK(L.late_packets() == 0);
}

TEST(two_cards_a_packet_is_not_lost_until_both_have_passed_it) {
  FrameLedger L(2);
  L.on_packet(pk(0, 7, 0));
  L.on_packet(pk(1, 7, 0));
  L.on_packet(pk(0, 7, 2));   // card 0 missed place 1; card 1 has not passed it
  CHECK(L.lost_packets() == 0);
  L.on_packet(pk(1, 7, 1));   // card 1 delivers it a moment later
  L.on_packet(pk(1, 7, 2));
  CHECK(L.lost_packets() == 0);
  CHECK(L.late_packets() == 0);
  L.on_packet(pk(0, 7, 4));   // both cards miss place 3
  L.on_packet(pk(1, 7, 4));
  CHECK(L.lost_packets() == 1);
}

TEST(a_deaf_card_is_waited_for_one_hand_over_time_only) {
  auto at = [](FrameLedger::Pkt p, uint64_t us) { p.us = us; return p; };
  FrameLedger L(2);
  L.on_packet(at(pk(1, 6, 0, 4, 2, 1), 9000));               // card 1 goes deaf after this (an enhance frame)
  for (int k : {0, 3}) L.on_packet(at(pk(0, 7, k), 10000));  // card 0: two holes in frame 7
  L.on_packet(at(pk(0, 8, 0, 4, 2, 1), 10100));              // the next frame starts
  CHECK(L.dead_count(0) == 0);                               // card 1 still has its hand-over time
  L.settle(10100 + FrameLedger::kHandOverUs);
  CHECK(L.dead_count(0) == 1);
}

TEST(frames_sent_back_to_back_still_wait_for_the_other_card) {
  auto at = [](FrameLedger::Pkt p, uint64_t us) { p.us = us; return p; };
  FrameLedger L(2);
  // Three small frames reach card 0 within 0.2 ms; it hears only the first
  // packet of frame 7. Card 1 hands all of frame 7 over 0.5 ms later.
  L.on_packet(at(pk(0, 7, 0, 4, 0), 10000));
  L.on_packet(at(pk(0, 8, 0, 1, 0, 1), 10100));
  L.on_packet(at(pk(0, 9, 0, 1, 0), 10200));
  CHECK(L.lost_packets() == 0);
  for (int k = 0; k < 4; ++k) L.on_packet(at(pk(1, 7, k, 4, 0), 10600));
  L.settle(20000);
  CHECK(L.late_packets() == 0);
  CHECK(L.dead_count(0) == 0);
}

TEST(a_late_packet_no_longer_counts_against_the_frames_repairs) {
  auto at = [](FrameLedger::Pkt p, uint64_t us) { p.us = us; return p; };
  FrameLedger L(2);
  // 8 sources, 2 repairs. Card 0 misses sources 1 and 2; card 1 hands them
  // over after they were called lost.
  L.on_packet(at(pk(0, 7, 0, 8, 2), 10000));
  L.on_packet(at(pk(1, 7, 0, 8, 2), 10000));
  L.on_packet(at(pk(0, 7, 3, 8, 2), 10100));
  L.settle(10100 + FrameLedger::kHandOverUs);
  CHECK(L.lost_packets() == 2);
  L.on_packet(at(pk(1, 7, 1, 8, 2), 12000));
  L.on_packet(at(pk(1, 7, 2, 8, 2), 12000));
  CHECK(L.late_packets() == 2);
  // One real loss, source 4, with both repairs still to come: the frame heals.
  L.on_packet(at(pk(0, 7, 5, 8, 2), 13000));
  L.settle(13000 + FrameLedger::kHandOverUs);
  CHECK(L.lost_packets() == 3);
  CHECK(!L.dead(0, 700));
  CHECK(L.dead_count(0) == 0);
}

TEST(dead_frames_nobody_takes_do_not_pile_up) {
  FrameLedger L(1);
  // Every frame loses three of four; the seqs run on, so no frame is missing.
  for (int f = 0; f < 1000; ++f) {
    auto p = pk(0, f, 0, 4, 0);
    p.seq = 4 * static_cast<uint32_t>(f);
    L.on_packet(p);
  }
  CHECK(L.dead_count(0) == 999);
  CHECK(L.take_dead().size() == 256);
}

TEST(a_resend_fills_its_place_without_moving_the_card) {
  FrameLedger L(1);
  L.on_packet(pk(0, 7, 0));
  L.on_packet(pk(0, 8, 0, 4, 2, 1));
  CHECK(L.dead(0, 700));
  for (int k : {1, 2, 3}) { auto p = pk(0, 7, k); p.retx = true; L.on_packet(p); }
  CHECK(!L.dead(0, 700));          // whole again
  CHECK(L.late_packets() == 0);    // a re-send is not a wrong call
  CHECK(L.verdict(0, 701) == 0);
}

TEST(a_frame_nobody_heard_is_lost_once_the_next_one_starts) {
  FrameLedger L(1);
  for (int k = 0; k < 6; ++k) L.on_packet(pk(0, 7, k));
  CHECK(L.verdict(0, 900) == -1);       // nothing after it on record yet
  for (int k = 0; k < 6; ++k) L.on_packet(pk(0, 8, k, 4, 2, 1));
  L.on_packet(pk(0, 11, 0));            // base frame 9 (seqs 900..) never arrived
  CHECK(L.verdict(0, 900) == 1);
  CHECK(L.verdict(0, 903) == 1);
  CHECK(L.verdict(0, 1100) == 0);
  CHECK(L.verdict(0, 1200) == -1);
}

TEST(a_new_encoder_starts_the_record_over) {
  FrameLedger L(1);
  L.on_packet(pk(0, 5000, 0));
  L.on_packet(pk(0, 3, 0));
  CHECK(L.resets() == 1);
  L.on_packet(pk(0, 3, 1));
  CHECK(L.lost_packets() == 0);
}

// The header's n and r are a byte each and nothing authenticates them: a pair
// no encoder sends must not put places on record that the record cannot hold.
TEST(a_forged_frame_larger_than_any_encoder_sends_is_ignored) {
  FrameLedger L(1);
  L.on_packet(pk(0, 7, 100, 255, 255));
  CHECK(L.verdict(0, 800) == -1);
  L.on_packet(pk(0, 8, 0));
  CHECK(L.lost_packets() == 0);
  CHECK(L.dead_count(0) == 0);
  // The largest frame the code can build is still on record.
  L.on_packet(pk(0, 9, 0, 128, 128));
  L.on_packet(pk(0, 10, 0));
  CHECK(L.dead(0, 900));
}

MTEST_MAIN

namespace {
// As pk(), with the layer's source seqs running on from `first`.
FrameLedger::Pkt at(int f, int place, uint32_t first, int sid = 0, int mcs = 255) {
  FrameLedger::Pkt p = pk(0, f, place, 4, 2, sid);
  p.seq = first + (p.repair ? 0 : static_cast<uint32_t>(place));
  p.mcs = static_cast<uint8_t>(mcs);
  return p;
}
}  // namespace

TEST(settled_packets_and_sources_are_counted_per_layer) {
  FrameLedger L(1);
  for (int k : {0, 2, 3, 4, 5}) L.on_packet(at(7, k, 700));           // one source lost, healed
  for (int k : {0, 5}) L.on_packet(at(8, k, 300, 1));                 // three sources and a repair lost: dead
  L.on_packet(at(9, 0, 704));
  const auto& b = L.counts(0);
  CHECK(b.pkts == 6 && b.pkts_got == 5);
  CHECK(b.src == 4 && b.src_lost == 0);
  const auto& e = L.counts(1);
  CHECK(e.pkts == 6 && e.pkts_got == 2);
  CHECK(e.src == 4 && e.src_lost == 3);
  CHECK(b.pkts_old == 0 && e.pkts_old == 0 && e.src_lost_old == 0);
}

TEST(a_frame_heard_at_another_rate_than_the_commanded_one_counts_as_old) {
  FrameLedger L(1);
  L.set_rate(3);
  for (int k : {0, 5}) L.on_packet(at(7, k, 700, 0, 5));   // still at the rate before the step down
  for (int k : {0, 5}) L.on_packet(at(8, k, 704, 0, 3));
  L.on_packet(at(9, 0, 708, 0, 3));
  const auto& c = L.counts(0);
  CHECK(c.pkts == 12 && c.pkts_got == 4);
  CHECK(c.pkts_old == 6 && c.pkts_got_old == 2);
  CHECK(c.src_lost == 6 && c.src_lost_old == 3);
}

TEST(a_frame_nobody_heard_is_dead_and_its_sources_are_lost) {
  FrameLedger L(1);
  for (int k = 0; k < 6; ++k) L.on_packet(at(7, k, 700));
  for (int k = 0; k < 6; ++k) L.on_packet(at(8, k, 300, 1));
  // Base frame 9 (seqs 704 to 707) and enhance frame 10 never arrived.
  for (int k = 0; k < 6; ++k) L.on_packet(at(11, k, 708));
  CHECK(L.dead_count(0) == 0);                    // frame 11 is not settled yet
  for (int k = 0; k < 6; ++k) L.on_packet(at(12, k, 308, 1));
  CHECK(L.dead_count(0) == 1);
  CHECK(L.counts(0).src == 12 && L.counts(0).src_lost == 4);
  const auto d = L.take_dead();
  REQUIRE(d.size() == 1);
  CHECK(d[0].sid == 0 && d[0].first_seq == 704 && d[0].n == 4);
  CHECK((L.wanted(0) == std::vector<uint32_t>{704, 705, 706, 707}));
  // The enhance frame is known once a later enhance frame is settled.
  L.on_packet(at(13, 0, 712));
  CHECK(L.dead_count(1) == 1);
  CHECK(L.counts(1).src_lost == 4);
}

TEST(wanted_lists_what_verdict_asks_for) {
  FrameLedger L(1);
  for (int k : {0, 9, 10, 11, 12, 13, 14, 15, 16, 17}) L.on_packet(pk(0, 7, k, 12, 6));
  L.on_packet(pk(0, 8, 0, 4, 2, 1));
  std::vector<uint32_t> v;
  for (uint32_t s = 700; s < 712; ++s)
    if (L.verdict(0, s) == 1) v.push_back(s);
  CHECK(!v.empty());
  CHECK(L.wanted(0) == v);
  CHECK(L.wanted(1).empty());
}

TEST(a_frame_can_heal_until_it_is_dead_or_settled) {
  FrameLedger L(1);
  CHECK(!L.may_heal(0, 700));            // not on record
  L.on_packet(pk(0, 7, 0));
  L.on_packet(pk(0, 7, 2));              // source 1 lost, the repairs are still to come
  CHECK(L.may_heal(0, 700));
  L.on_packet(pk(0, 7, 5));              // 3 and the first repair lost too: dead
  CHECK(!L.may_heal(0, 700));
  FrameLedger M(1);
  for (int k : {0, 2, 3, 4}) M.on_packet(pk(0, 7, k));
  CHECK(!M.may_heal(0, 700));            // whole
}

TEST(the_oldest_frame_on_record_names_the_floor) {
  FrameLedger L(1);
  CHECK(!L.oldest_seq(0));
  L.on_packet(at(7, 0, 700));
  L.on_packet(at(8, 0, 300, 1));
  CHECK(L.oldest_seq(0) == 700u);
  CHECK(L.oldest_seq(1) == 300u);
  // The record keeps 64 frames: the floor follows the oldest one left.
  for (int f = 9; f < 9 + 80; ++f) L.on_packet(at(f, 0, 704 + 4 * static_cast<uint32_t>(f - 9)));
  CHECK(L.oldest_seq(0) == 704u + 4 * 16);
}
