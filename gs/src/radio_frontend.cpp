#include "radio_frontend.h"

#include <functional>

#include <libusb.h>
#include <pthread.h>
#include <sched.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <ios>
#include <memory>

#include "AdapterCaps.h"
#include "RxPacket.h"
#include "RxSense.h"
#include "UsbDeviceLock.h"
#include "UsbOpen.h"
#include "IRtlRadio.h"
#include "WiFiDriver.h"
#include "logger.h"
#include "mabur/ht40.h"
#include "mabur/node.h"

namespace maburgs {
namespace {
uint64_t mono_us_now() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}
}  // namespace

// --- device management (mirrors drone/src/main.cpp bring-up) ----------------

RadioFrontend::RadioFrontend(Cfg cfg, BodyQueue& out)
    : cfg_(cfg), out_(out), width_(cfg.width_mhz) {}
RadioFrontend::~RadioFrontend() { stop(); }

bool RadioFrontend::open_and_start() {
  open_error_.clear();
  if (cfg_.usb_fd >= 0) {
#if !defined(LIBUSB_API_VERSION) || LIBUSB_API_VERSION < 0x0100010A
#error "libusb >= 1.0.27 required (libusb_init_context)"
#endif
    const struct libusb_init_option init_opts[] = {
        {LIBUSB_OPTION_NO_DEVICE_DISCOVERY, {0}},
    };
    const int init_rc = libusb_init_context(&usb_ctx_, init_opts, 1);
    if (init_rc != 0) {
      open_error_ = "libusb_init rc=" + std::to_string(init_rc);
      return false;
    }
    const int wrc = libusb_wrap_sys_device(usb_ctx_, static_cast<intptr_t>(cfg_.usb_fd), &handle_);
    if (wrc != 0 || handle_ == nullptr) {
      open_error_ = "wrap_sys_device rc=" + std::to_string(wrc);
      libusb_exit(usb_ctx_);
      usb_ctx_ = nullptr;
      handle_ = nullptr;
      return false;
    }
  } else {
    if (libusb_init(&usb_ctx_) != 0) { open_error_ = "libusb_init"; return false; }
    // Two ways to name the device. Auto-scan (the default) hands us a
    // physical port, which survives the card re-enumerating at a new address;
    // an explicit [[radio.cards]] entry names the index-th VID/PID match, as
    // it always did. by_port keeps precedence only while cfg_.ids is empty --
    // a non-empty ids list (the web page's chooser) is never a port probe.
    libusb_device** list = nullptr;
    const ssize_t n = libusb_get_device_list(usb_ctx_, &list);
    int match = 0;
    libusb_device* dev = nullptr;
    for (ssize_t i = 0; i < n; ++i) {
      if (cfg_.by_port && cfg_.ids.empty()) {
        if (device_at_port(list[i], cfg_.port)) { dev = list[i]; break; }
        continue;
      }
      libusb_device_descriptor dd;
      if (libusb_get_device_descriptor(list[i], &dd) != 0) continue;
      if (!usb_id_matches(cfg_, dd.idVendor, dd.idProduct)) continue;
      if (match++ == cfg_.index) { dev = list[i]; break; }
    }
    if (dev == nullptr || libusb_open(dev, &handle_) != 0) {
      open_error_ = "no device";
      if (list) libusb_free_device_list(list, 1);
      libusb_exit(usb_ctx_);
      usb_ctx_ = nullptr;
      handle_ = nullptr;
      return false;
    }
    libusb_free_device_list(list, 1);
  }

  logger_ = std::make_shared<Logger>();
  const bool do_reset = cfg_.usb_fd < 0;
  int rc = devourer::claim_interface_then_reset(handle_, 0, logger_, do_reset, usb_lock_);
  if (rc != 0) {
    open_error_ = "claim failed rc=" + std::to_string(rc);
    libusb_close(handle_);
    libusb_exit(usb_ctx_);
    handle_ = nullptr;
    usb_ctx_ = nullptr;
    return false;
  }

  devourer::DeviceConfig dev_cfg;
  dev_cfg.rx.enable_with_tx = true;  // TX+RX duplex: mandatory on the 8822E
  // Keep FCS-failed frames (RCR ACRC32|AICV on the 8822E) so they can be
  // counted per card (crc_fail) and per stream; nothing in them is decoded.
  // on_packet() below lets crc_err frames past the SA filter; the aggregator
  // counts them and keeps them out of the seq walk.
  dev_cfg.rx.keep_corrupted = true;
  // Absolute idle floor (jgr3-nhm-abs-floor): only the with_nhm=true read
  // pays for it (the scout's dwell read and the one-off caps read). The
  // 1 Hz A record uses with_nhm=false and must stay a handful of register
  // reads (bench-checked).
  dev_cfg.rx.abs_noise_floor = true;
  // Debug passthrough: devourer's env->config translation lives in its
  // examples/, not the library, so these two register-dump levers (used to
  // diff a live card against the vendor kernel's end state) must be wired
  // here explicitly. Inert unless the env vars are set.
  dev_cfg.debug.dump_canary = std::getenv("DEVOURER_DUMP_CANARY") != nullptr;
  dev_cfg.debug.bb_dump = std::getenv("DEVOURER_BB_DUMP") != nullptr;
  // MAC carrier sense ON (chip default) -- same decision as maburd, see the
  // block in drone/src/main.cpp: ON because a blind GS send kills a drone
  // PPDU on both of these cards and carrier sense on BOTH ends removes that
  // (docs/findings/2026-09-23-cca-on.md). The two must move together:
  // GS-only carrier sense measured WORSE than blind
  // (docs/findings/2026-08-14-rcf-uplink-loss.md §6). RadioFrontend is
  // constructed per card, so every card gets the flag
  // and logs its own bring-up line below -- inert on RX-only cards, since
  // this gates TX only.
  dev_cfg.tuning.disable_cca = false;
  // Same pins as maburd (see drone/src/main.cpp): data sends never cancel a
  // multi-packet bulk-OUT (a mid-transfer timeout wedges the TX endpoint),
  // and RX stays on the heap path, not zerocopy.
  dev_cfg.tx.no_cancel_multipkt = true;
  dev_cfg.usb.rx_zerocopy = false;
  // The card hands a received packet over at once and does not hold it for
  // about 1 ms to batch it: the loss record (frame_ledger.h) waits for the
  // other card only as long as two cards can differ in handing one packet
  // over. This needs a host that wakes fast (the receive thread's priority
  // below, the CPU settings in the start script): on a slow-waking host the
  // many small transfers spread the cards further apart, not closer.
  dev_cfg.rx.agg_timeout = 1;
  // (The 0x41e8 protect_pathb_agc knob was chased here too — exonerated:
  // the real path-B killer was the DPDT pin-mux, fixed by devourer's eFEM
  // pinmux port; see DEVOURER_DPDT_MODE in RtlJaguar3Device.)
  driver_ = std::make_unique<WiFiDriver>(logger_);
  // Realtek-only controls follow (energy/NHM reads, FastRetune, TX power),
  // so a radio that is not an IRtlRadio is refused like an unsupported chip.
  if (auto radio = driver_->CreateRadio(handle_, usb_ctx_, usb_lock_, dev_cfg);
      radio && dynamic_cast<IRtlRadio*>(radio.get()))
    device_.reset(static_cast<IRtlRadio*>(radio.release()));
  if (!device_) { open_error_ = "unsupported chip"; stop(); return false; }
  // width_, not the constructor's cfg_.width_mhz: a set_width() that landed
  // while the card was down (the core's width resync) is the width a revive
  // must come up at.
  // devourer's register reads throw std::ios_base::failure when the transfer
  // fails, which is every read on a pulled USB card (LIBUSB_ERROR_NO_DEVICE).
  // Any control call can be in flight at that instant (a dwell, the window
  // sampler, a reopen), so each one below turns the throw into a failed call;
  // the RX loop then ends by itself and the card lifecycle sees !alive().
  // Bring-up catches any std::exception: a batched register write or a
  // firmware load on a pulled card fails as a plain std::runtime_error, and a
  // config refusal (the ACK responder) is reported, not an abort.
  try {
    device_->InitWrite(width() == 40
                           ? SelectedChannel{cfg_.channel, mabur::ht40_offset(cfg_.channel), CHANNEL_WIDTH_40}
                           : SelectedChannel{cfg_.channel, 0, CHANNEL_WIDTH_20});
    channel_.store(cfg_.channel, std::memory_order_release);
    rx_channel_.store(cfg_.channel, std::memory_order_release);
    {
      const devourer::AdapterCaps ac = device_->GetAdapterCaps();
      const RxEnergy e = device_->GetRxEnergy(/*with_nhm=*/true);
      caps_.valid = ac.supported;
      // "?" rather than "": the scan.log C record is a positional,
      // space-separated line, so an empty field silently shifts every column
      // after it. devourer returns a null chip_name on an unrecognised chip
      // and generation_name can return an empty string for an unmapped
      // generation.
      caps_.chip = (ac.chip_name && *ac.chip_name) ? ac.chip_name : "?";
      const char* gen = devourer::generation_name(ac.generation);
      caps_.gen = (gen && *gen) ? gen : "?";
      caps_.tx_chains = ac.tx_chains;
      caps_.rx_chains = ac.rx_chains;
      caps_.bw_mask = ac.bw_mask;
      caps_.tune5g_lo = ac.tune_5g.valid ? ac.tune_5g.min_mhz : 0;
      caps_.tune5g_hi = ac.tune_5g.valid ? ac.tune_5g.max_mhz : 0;
      caps_.fast_retune = ac.fastretune_ok;
      caps_.fa_ok = e.valid_fa;
      caps_.igi_ok = e.valid_igi;
      caps_.nhm_ok = e.valid_nhm;
      caps_.floor_ok = e.valid_noise_floor;
    }
  } catch (const std::exception& e) {
    open_error_ = e.what();
    stop();
    return false;
  }
  // Bring-up record for the non-standard MAC state requested via
  // dev_cfg.tuning.disable_cca above. devourer logs its own carrier-sense line at
  // info, and the production cross-build compiles info out
  // (DEVOURER_LOG_MAX_LEVEL=WARN), so without this the deployed daemon leaves no
  // trace of which way it was built. Once per card, tagged with card_id,
  // since RadioFrontend is constructed per card. Records what maburgs
  // REQUESTED of devourer for this card, not a register readback.
  std::fprintf(stderr,
               "maburgs radio card %d: MAC carrier sense (CCA+EDCCA) requested %s\n",
               static_cast<int>(cfg_.card_id),
               dev_cfg.tuning.disable_cca
                   ? "OFF -- TX will not defer to co-channel traffic"
                   : "ON -- TX defers to any decodable 802.11 preamble (chip default)");
  ready_.store(true, std::memory_order_release);
  alive_.store(true, std::memory_order_release);
  rx_thread_ = std::thread([this] {
    // Real-time, so a packet is stamped and queued when its card hands it
    // over, not when the scheduler gets to this thread. Refused without the
    // right to (a test host): the thread then runs at normal priority.
    sched_param sp{};
    sp.sched_priority = 5;
    if (const int rc = ::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &sp))
      std::fprintf(stderr, "maburgs radio card %d: real-time receive thread refused (%s)\n",
                   static_cast<int>(cfg_.card_id), std::strerror(rc));
    device_->StartRxLoop([this](const Packet& pkt) { on_packet(pkt); });
    alive_.store(false, std::memory_order_release);
  });
  return true;
}

void RadioFrontend::on_packet(const Packet& pkt) {
  rx_frames_.fetch_add(1, std::memory_order_relaxed);
  const auto& a = pkt.RxAtrib;
  RxMeta meta;
  meta.crc_err = a.crc_err;
  meta.data_rate = a.data_rate;
  meta.rssi[0] = a.rssi[0]; meta.rssi[1] = a.rssi[1];
  meta.snr[0] = a.snr[0];   meta.snr[1] = a.snr[1];
  meta.evm[0] = a.evm[0];   meta.evm[1] = a.evm[1];
  meta.physt = a.physt;
  meta.tsfl = a.tsfl;
  mabur::node::RxBody m;
  const RxVerdict v = fill_rx_body(pkt.Data.data(), pkt.Data.size(), meta, m);
  if (v == RxVerdict::Short) return;
  // Foreign traffic never reaches the queue: it polluted per-card EMAs and
  // the seq-loss walk. CRC-failed frames pass — a corrupt
  // SA proves nothing, and they never fed EMAs/seq anyway.
  if (v == RxVerdict::Foreign) {
    foreign_.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const uint64_t now = mono_us_now();
  if (!a.crc_err) {
    own_.fetch_add(1, std::memory_order_relaxed);
    // Own airtime, CRC-good own frames only.
    const uint16_t r = a.data_rate;
    const uint8_t mcs = (r >= 0x0C && r <= 0x13) ? static_cast<uint8_t>(r - 0x0C)
                        : (r >= 0x80 && r <= 0x87) ? static_cast<uint8_t>(r - 0x80) : 255;
    own_air_.on_frame(pkt.Data.size(), mcs, a.physt,
                      a.bw == 1 ? 40 : 20, a.stbc != 0, a.sgi != 0);
    own_air_us_.store(own_air_.total_us(), std::memory_order_relaxed);
    if (cfg_.usb_late_gauge) late_.add(static_cast<int64_t>(now), a.tsfl);
  }
  m.card_id = cfg_.card_id;
  m.mono_us = now;
  // Receive-channel provenance, stamped HERE -- on the producer thread, at
  // the moment the frame is lifted off this card -- so no amount of
  // queueing between here and the core loop can change it (mabur/node.h).
  m.rx_channel = rx_channel_.load(std::memory_order_acquire);
  const uint64_t mono = m.mono_us;
  const uint32_t tsfl = m.tsfl;
  out_.push(std::move(m));

  // rx_pace gauge (see header). uint32 subtraction handles the ~71 min TSF
  // wrap; the first body after start (last==0) only seeds.
  if (rp_last_mono_ != 0) {
    const uint64_t hd = mono - rp_last_mono_;
    const uint32_t td = tsfl - rp_last_tsfl_;
    if (hd < 5000 && td < 5000) {
      static constexpr uint32_t kEdge[kPaceBuckets - 1] = {
          100, 150, 200, 250, 300, 400, 600, 1200};
      ++rp_n_;
      rp_host_sum_ += hd;
      rp_tsfl_sum_ += td;
      int hb = kPaceBuckets - 1, tb = kPaceBuckets - 1;
      for (int i = 0; i < kPaceBuckets - 1; ++i) {
        if (hb == kPaceBuckets - 1 && hd <= kEdge[i]) hb = i;
        if (tb == kPaceBuckets - 1 && td <= kEdge[i]) tb = i;
      }
      ++rp_host_hist_[hb];
      ++rp_tsfl_hist_[tb];
    } else {
      ++rp_gaps_;
    }
  }
  rp_last_mono_ = mono;
  rp_last_tsfl_ = tsfl;
  if (rp_last_report_us_ == 0) rp_last_report_us_ = mono;
  if (mono - rp_last_report_us_ >= 5000000) {
    rp_last_report_us_ = mono;
    if (rp_n_ > 0) {
      char th[128], hh[128];
      int tp = 0, hp = 0;
      for (int i = 0; i < kPaceBuckets; ++i) {
        tp += std::snprintf(th + tp, sizeof(th) - static_cast<size_t>(tp),
                            "%s%llu", i ? "/" : "",
                            (unsigned long long)rp_tsfl_hist_[i]);
        hp += std::snprintf(hh + hp, sizeof(hh) - static_cast<size_t>(hp),
                            "%s%llu", i ? "/" : "",
                            (unsigned long long)rp_host_hist_[i]);
      }
      std::fprintf(stderr,
                   "maburgs rx_pace card %d: n=%llu gaps=%llu "
                   "tsfl_d mean=%llu hist<=100/150/200/250/300/400/600/1200/"
                   "inf=%s host_d mean=%llu hist=%s\n",
                   static_cast<int>(cfg_.card_id), (unsigned long long)rp_n_,
                   (unsigned long long)rp_gaps_,
                   (unsigned long long)(rp_tsfl_sum_ / rp_n_), th,
                   (unsigned long long)(rp_host_sum_ / rp_n_), hh);
    }
    rp_n_ = rp_gaps_ = rp_tsfl_sum_ = rp_host_sum_ = 0;
    for (int i = 0; i < kPaceBuckets; ++i)
      rp_tsfl_hist_[i] = rp_host_hist_[i] = 0;
  }
}

bool RadioFrontend::retune(uint8_t ch) {
  if (!ready_.load(std::memory_order_acquire) || !device_) return false;
  // Blind the body stamp for the duration of the move (the RX thread keeps
  // running through it). A frame the chip had already handed us before the
  // retune but that reaches on_packet() during it is then stamped 0 =
  // unknown instead of being mis-attributed to the new channel -- which is
  // what lets the hop's confirmation trust the stamp. The residual window
  // is USB-pipeline lag longer than FastRetune's own duration (~4 ms of
  // control transfers on this path); devourer exposes no RX flush to close
  // it outright.
  static const bool hopdbg = std::getenv("MABUR_HOP_DEBUG") != nullptr;
  const uint64_t dbg_t0 = hopdbg ? mono_us_now() : 0;
  const uint8_t dbg_from = channel_.load(std::memory_order_acquire);
  rx_channel_.store(0, std::memory_order_release);
  try {
    device_->FastRetune(ch, /*cache_rf=*/true);
  } catch (const std::ios_base::failure&) {
    return false;   // card gone: rx_channel_ stays 0 (unknown)
  }
  channel_.store(ch, std::memory_order_release);
  if (hopdbg)
    std::fprintf(stderr, "retunedbg card=%u tid=%lu %u->%u t0=%llu dur_us=%llu rf_central=%d\n",
                 static_cast<unsigned>(cfg_.card_id),
                 static_cast<unsigned long>(std::hash<std::thread::id>{}(std::this_thread::get_id()) % 100000),
                 static_cast<unsigned>(dbg_from), static_cast<unsigned>(ch),
                 static_cast<unsigned long long>(dbg_t0 / 1000),
                 static_cast<unsigned long long>(mono_us_now() - dbg_t0), tuned_central());
  rx_channel_.store(ch, std::memory_order_release);
  return true;
}

bool RadioFrontend::set_width(uint8_t ch, uint8_t width_mhz) {
  if (width_mhz == 40 && mabur::ht40_offset(ch) == 0) return false;
  const uint8_t was = width();
  // Desired state, like the channel: recorded even when the card is down so
  // the next open_and_start() (a revive) InitWrites at it. The caller still
  // sees false -- nothing was tuned now.
  width_.store(width_mhz, std::memory_order_release);
  if (!ready_.load(std::memory_order_acquire) || !device_) return false;
  rx_channel_.store(0, std::memory_order_release);   // same blinding as retune()
  try {
    device_->SetMonitorChannel(width_mhz == 40
                                   ? SelectedChannel{ch, mabur::ht40_offset(ch), CHANNEL_WIDTH_40}
                                   : SelectedChannel{ch, 0, CHANNEL_WIDTH_20});
  } catch (const std::ios_base::failure&) {
    return false;   // card gone
  }
  channel_.store(ch, std::memory_order_release);
  rx_channel_.store(ch, std::memory_order_release);
  std::fprintf(stderr, "maburgs radio: card %u width %u -> %u MHz on ch %u\n",
               static_cast<unsigned>(cfg_.card_id), static_cast<unsigned>(was),
               static_cast<unsigned>(width_mhz), static_cast<unsigned>(ch));
  return true;
}

ScoutEnergy RadioFrontend::read_energy(bool with_nhm) {
  ScoutEnergy out;
  if (!ready_.load(std::memory_order_acquire) || !device_) return out;
  RxEnergy e;
  try { e = device_->GetRxEnergy(with_nhm); } catch (const std::ios_base::failure&) { return out; }
  out.fa_valid = e.valid_fa;
  out.cca_ofdm = e.cca_ofdm;
  out.fa_ofdm = e.fa_ofdm;
  out.igi_valid = e.valid_igi;
  out.igi = e.igi;
  out.nhm_valid = e.valid_nhm;
  out.floor_valid = e.valid_noise_floor;
  out.floor_dbm = e.abs_noise_floor_dbm;
  return out;
}

ScoutEnergy RadioFrontend::read_energy_scout() {
  ScoutEnergy out;
  if (!ready_.load(std::memory_order_acquire) || !device_) return out;
  RxEnergy e;
  try { e = device_->GetRxEnergyScout(); } catch (const std::ios_base::failure&) { return out; }
  out.fa_valid = e.valid_fa;
  out.cca_ofdm = e.cca_ofdm;
  out.fa_ofdm = e.fa_ofdm;
  out.igi_valid = e.valid_igi;
  out.igi = e.igi;
  out.nhm_valid = e.valid_nhm;
  out.floor_valid = e.valid_noise_floor;
  out.floor_dbm = e.abs_noise_floor_dbm;
  return out;
}

bool RadioFrontend::arm_nhm_busy(uint16_t period_4us) {
  if (!ready_.load(std::memory_order_acquire) || !device_) return false;
  // shortcut: ticks are 4 us only at >= 20 MHz (8/16 us at 10/5) — fine while
  // the GS never runs narrowband; NhmBusy.period comes back in those ticks.
  try {
    return device_->ArmNhmBusy(uint32_t{period_4us} * 4) != 0;
  } catch (const std::ios_base::failure&) {
    return false;
  }
}

int RadioFrontend::tuned_central() {
  if (!ready_.load(std::memory_order_acquire) || !device_) return -1;
  try { return device_->ReadTunedCentral(); } catch (const std::ios_base::failure&) { return -1; }
}

NhmBusyRead RadioFrontend::read_nhm_busy() {
  NhmBusyRead out;
  if (!ready_.load(std::memory_order_acquire) || !device_) return out;
  NhmBusy b;
  try { b = device_->ReadNhmBusy(); } catch (const std::ios_base::failure&) { return out; }
  out.valid = b.valid;
  for (int i = 0; i < 12; ++i) out.buckets[i] = b.buckets[i];
  out.duration = b.duration;
  out.period = b.period;
  return out;
}

bool RadioFrontend::send_control(const std::vector<uint8_t>& body) {
  if (!ready_.load(std::memory_order_acquire) || !device_) {
    tx_fail_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  const auto frame = build_control_frame(tx_seq_, body.data(), body.size());
  tx_seq_ = static_cast<uint16_t>((tx_seq_ + 1) & 0xFFF);
  bool ok = false;
  try { ok = device_->send_packet(frame.data(), frame.size()); } catch (const std::ios_base::failure&) {}
  (ok ? tx_frames_ : tx_fail_).fetch_add(1, std::memory_order_relaxed);
  return ok;
}

void RadioFrontend::stop() {
  if (device_ && alive_.load(std::memory_order_acquire)) device_->StopRxLoop();
#ifdef __EMSCRIPTEN__
  // WebUSB has no transfer cancel (libusb's emscripten backend cancel is a
  // no-op): on a quiet channel the RX loop's pending transferIn calls never
  // complete and the join below would wait for the next received frame --
  // forever with the drone off. Releasing the interface makes Chrome abort
  // them (AbortError), which ends the loop. Re-claimed for Stop()'s de-init
  // writes. Moved here from web/src/web_main.cpp run_live.
  bool released_early = false;
  const uint64_t t_stop0 = mono_us_now();
  const bool had_rx = rx_thread_.joinable();
  if (rx_thread_.joinable()) {
    for (int waited = 0; alive_.load(std::memory_order_acquire) && waited < 300; waited += 10)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (alive_.load(std::memory_order_acquire) && handle_) {
      libusb_release_interface(handle_, 0);
      released_early = true;
    }
  }
#endif
  if (rx_thread_.joinable()) rx_thread_.join();
#ifdef __EMSCRIPTEN__
  if (released_early && handle_) libusb_claim_interface(handle_, 0);
  if (had_rx)
    std::fprintf(stderr, "maburgs radio card %d: teardown rx %llu ms%s\n", static_cast<int>(cfg_.card_id),
                 static_cast<unsigned long long>((mono_us_now() - t_stop0) / 1000),
                 released_early ? " (reads aborted)" : "");
#endif
  if (device_) {
    try { device_->Stop(); } catch (const std::ios_base::failure&) {}   // de-init reads on a gone card
  }
  device_.reset();
  driver_.reset();
  ready_.store(false, std::memory_order_release);
  alive_.store(false, std::memory_order_release);
  if (handle_) { libusb_release_interface(handle_, 0); libusb_close(handle_); handle_ = nullptr; }
  // Release the per-adapter advisory lock (claim_interface_then_reset filled
  // it) or the next open_and_start() on this same card refuses with "already
  // in use by another devourer process" — the process deadlocks against its
  // own stale lock and a replugged card can never reopen (bench).
  usb_lock_.reset();
  if (usb_ctx_) { libusb_exit(usb_ctx_); usb_ctx_ = nullptr; }
}

bool RadioFrontend::ready() const { return ready_.load(std::memory_order_acquire); }
bool RadioFrontend::alive() const { return alive_.load(std::memory_order_acquire); }
uint64_t RadioFrontend::rx_frames() const { return rx_frames_.load(std::memory_order_relaxed); }
uint64_t RadioFrontend::foreign() const { return foreign_.load(std::memory_order_relaxed); }
uint64_t RadioFrontend::tx_frames() const { return tx_frames_.load(std::memory_order_relaxed); }
uint64_t RadioFrontend::tx_fail() const { return tx_fail_.load(std::memory_order_relaxed); }

void RadioFrontend::take_usb_late(int64_t& p99_us, int64_t& max_us) {
  if (!cfg_.usb_late_gauge) { p99_us = max_us = 0; return; }
  late_.take(p99_us, max_us);
}

}  // namespace maburgs
