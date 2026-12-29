# The GS core (`GsCore`) and its host contract

`GsCore` (`gs/src/gs_core.{h,cpp}`) is the ground station's link logic as
one object: the receive path, the link state machine, the ladder, the
channel and hop wiring (`ChannelCore`, `docs/channel-select.md`), the NACK,
the calibration session, the MAVLink tunnel and the drone parameter client.
A **host** owns the process around it and drives it once per loop pass.
There are two: `maburgs` (`run_radio` in `gs/src/main.cpp`), and the
browser GS's `maburgs::GsEngine` (`gs/src/gs_engine.{h,cpp}`, `docs/web-gs.md`
"Design"), which runs it on its roster (threaded live, unthreaded in its
replay and tests), shows its AUs, MSP and MAVLink on the page, and reaches
it from the page's requests between passes instead of from poll callbacks.

## What it is and is not

- It is the link side only: no video output, no OSD, no player, no
  recording. Whole access units leave through `GsHost::video`.
- It is one composition, the one `maburgs` flies. There are no
  alternative link configurations to select; `Config` and `GsOpts` set its
  numbers and switches.
- It needs at least one card. There is no receive-only mode: the core
  beacons and sends control frames, so a roster with no card is not a
  valid construction.
- It opens no socket, file or USB device, reads no clock or environment,
  sleeps only through `host.sleep_ms`, installs no signal handler and prints
  nothing. Everything it needs from the process comes through `GsHost` and
  `GsLogs` (`gs/src/gs_host.h`). `test_gs_core_boundary` enforces this by
  grepping `gs_core.h`/`gs_core.cpp`, comments included.

## The host contract

| The host owns | The core owns |
|---|---|
| card discovery, open, close, reopen, backoff, `LinkCard::tick` | the receive path, link state, ladder, TX-card selection, control frames |
| the receive queue and its drain | channel pin, boot scout, in-flight hop, relocate |
| both clocks, sleeping, run-nonce randomness | NACK, demand refresh, RCF slotting |
| the AU ring, the doorbell, the video output | frame reassembly (`FrameStream`), AU latency stamps |
| the debug-log session: open, rotate, close | the rows written into the logs the host gives it |
| the sockets: calibration, live config, MAVLink, record, MSP, stats | the calibration session, MAVLink tunnel, parameter client, MSP sink |
| the stats exporter and its cadence | the snapshot (`fill_stats`) |
| the config file, `GsConfigApplier`, the remembered-channel store | the live objects a live key changes (the `GsApplyHooks` link half) |

Members of the class carry no trailing underscore (`cal_session`, `chan`,
`vrx`, `nack_on`, ...): the methods name them plainly, as a loop names its
locals.

### Construction

```
GsCore(const Config&, uint8_t start_ch, int n_usb, std::vector<LinkCard*> cards,
       GsHost&, GsLogs&, GsOpts)
```

`cards` is the whole roster, USB first (`n_usb` of them). The core keeps a
copy of `Config` and of `GsOpts`; it keeps references to `host` and `logs`,
which must outlive it. Copied at construction, so set before it:
`host.log`, `now_ms`, `now_us`, `sleep_ms`, `store_channel`, `random_u32`,
and `logs.cal` (the calibration log's pointer is taken once; the host
clearing its own `logs` later does not reach the core). `msp_out` is copied each time
`msp_start` builds the MSP sink (at boot and on every live `msp.enable` on),
so set it before that call. Every other `GsHost` function is called through `host` on
each use, so the host may fill the poll callbacks after construction. `logs` is read on every use.

### The loop

One pass, in this order, on one thread (the core thread):

1. The host's card lifecycle, then `LinkCard::tick` on every card.
2. `begin_pass(pass_ms)` - the pass's clock read.
3. The host drains its receive queue (it may block), reads
   `batch_drain_us`, and calls `on_rx(body, batch_drain_us)` for each body.
4. The host re-reads its millisecond clock *after* the drain and calls
   `tick(drained_ms, dump_now)`. `dump_now` forces an off-cadence stats
   line and, when ctl.log is open, an off-cadence ctl.log `S` row.
5. `fill_stats(sin, drained_ms)`, only when the host's exporter will emit.
   It takes the NACK and latency windows, so calling it speculatively
   drops them. It is not part of the pass otherwise.

`shutdown()` ends the run: call it before the cards are stopped.

### The two clocks

The host reads the pass clock and the post-drain clock and hands them in
as `begin_pass` / `tick` arguments; everything else the core reads is
`GsHost::now_ms` (the scout's and the window sampler's stamps, the
refresh requester, the parameter verbs) and `GsHost::now_us` (RTT and
latency stamps). Both must be one steady clock, the timebase of
`RxBody::mono_us`. Timeout and hold arithmetic runs on a clock at least as
new as every stamp it has seen, which is why `tick` takes the re-read.

### The log-pointer swap rule

`GsLogs` holds a raw pointer per log; null means that log is off.
The host may set or clear `ctl`, `probe`, `fec` and `scan` at any time on
the core thread, including from inside a `GsHost` callback: `maburgs`
opens and closes its debug-log session from `poll_ctl` (a live
`debug_log.enable`), inside `tick`, and rotates the open logs' files from
`link_session_started`, inside `on_rx`. The core reads the pointer on every use and
holds none across a callback. The host must null a pointer before it frees
that log, and must never touch `logs` from another thread. `cal` is read
only at construction.

## Fields

`GsHost` (every function runs on the core thread except `now_ms`, `now_us`
and `sleep_ms`, see Threads):

| Field | What it is |
|---|---|
| `video` | `FrameStream::Callbacks`: begin_frame, frame_data, end_frame, frame_tail |
| `link_session_started()` | fires once per newly adopted drone `vtx_nonce`, the first link included; the host decides whether to rotate its log session |
| `log(line)` | one line, no trailing newline |
| `mav_to_peer(p, n)` | a MAVLink packet for the ground app |
| `msp_out(p, n)` | an MSP datagram for the OSD |
| `poll_cal()` | the calibration control port, called once per `tick` |
| `poll_mav()` | the MAVLink endpoint, once per `tick` |
| `poll_ctl(now_ms)` | record, live config and refresh requests, once per `tick` |
| `counters()` | `HostCounters`: AU ring, receive queue and MAVLink peer, for the stats line and the sideport |
| `now_ms`, `now_us` | the steady clock |
| `sleep_ms(ms)` | a channel dwell's observation window: on the scout and in-flight threads, and on the core thread when a burst runs there (see Threads) |
| `random_u32()` | the automatic wall run's run nonces (not the rendezvous nonce: `GsOpts::rz_nonce`) |
| `store_channel(ch)` | remember the channel; false = could not write |

A drone restart is seen two ways, depending on how long the drone is
silent. A new drone that answers the GS's 1 Hz SESSION keep-alive within
`link_lost_ms` (1 s, fixed) is adopted inside SESSION: the session takes the
new nonce and the video tail stays on. A longer silence (a `maburd` process
restart is one) drops the link to BEACONING first: the video tail goes off,
then on again when the new session opens, and a frame half assembled when
the drone went silent never leaves as complete. Either way
`link_session_started` fires once, when the GS adopts the new drone's
`vtx_nonce`; it is only that signal, the link does not act on it.

`GsLogs`: `ctl`, `probe`, `fec`, `scan`, `cal` pointers, as above.

`GsOpts`: `gaplog` (per-frame timing lines), `hop_debug` (per-body lines
while a hop is in flight), `threaded` (false: no scout or sampler thread,
`ChannelCore` steps inline - tests), `store_name` (what the "could not
write" line calls the remembered-channel store), `cal_log_path` (named on
the calibration start line), `rz_nonce` (nonzero pins the rendezvous nonce, a
replay; 0 draws it from the process's random device).

## Commands and live config

Called from the host's poll callbacks or the config hooks, on the core
thread. What reaches each in `maburgs`:

| Core method | Reached from |
|---|---|
| `calibration()`, `calibration_defaults()`, `calibration_width()` | `CalControl::poll`, the calibration port (8400), in `poll_cal` |
| `mavlink_tunnel()` | `MavEndpoint::poll`, the MAVLink UDP endpoint, in `poll_mav` |
| `set_rec_wish`, `set_snr_off`, `player_refresh` | `RecControl` (record port 8401) and its refresh requests, in `poll_ctl` |
| `extra_verb(verb, rest)` | live-config port 8402, any verb besides `set`/`get`: `observe <ms>` (the channel picker's measure lease) and the parameter client's (`vtx set`) |
| `set_pin`, `set_auto`, `pin_refusal` | `radio.channel` |
| `width_refusal`, `set_width` | the receiver width (`docs/gs-live-config.md`) |
| `set_static`, `replace_ladder` | the static pin and the ladder keys |
| `set_nack` | `link.nack.enable` |
| `msp_start`, `msp_stop` | `msp.enable` |
| `param_refresh(now_ms)` | no daemon caller; the web page's refresh: a new parameter list round, held rows kept |
| `pinned()`, `ctl_header()` | the host's debug-log headers |
| `loss_sim()` | `MABUR_LOSS_SIM` builds only: the loss-injection port |

Reads, for a host that shows the link (core thread only):

| Accessor | Returns |
|---|---|
| `vrx_controller()`, `parameters()`, `rtt()` | the link controller, the parameter host and the RTT estimator, const |
| `link_health()` | the ladder input of the last tick |
| `telem()`, `telem_rx_ms()` | the last parsed drone telemetry and its receive stamp |
| `tx_counts()` | control frames sent past the scout gate: all, RCFs, NACKs |
| `blocks_per_packet()` | the drone's FEC blocks per radio packet as last heard on the link's channel (1, 2 or 4; 1 until video arrives) |

Each live-config method changes a live object (`vrx`, `chan`, `nack_on`,
the MSP sink); the core reads those, never its boot `Config`, for a live
key. `docs/gs-live-config.md` is the per-key table.

## Card lifecycle and threads

The host calls `CardRoster::pass(core, now_ms)` once per loop, before the
core's `begin_pass` (`gs/src/card_roster.h`; `maburgs` and `GsEngine` both
do). It opens and reopens the cards with a backoff (`retry_ms`, 2 s), ticks
them, and tells the core: `on_card_died(i)` when a card is not alive;
`on_card_reopened(i)` after a successful reopen. `scout_working()` and
`scout_owns_card(i)` say whether the scout thread is on a card (the roster
does not stop a card under it). `hold_card(i)` returns the card's device
lock: the roster holds it around `stop()` and `open_and_start()`, so a
sampler pass or an in-flight dwell on that card finishes first.
`Opts::reopen_when_none_alive` is true for `maburgs`, which reopens its
last card too; `GsEngine` leaves it false, so a roster with no card alive
is left alone and the host ends its session. `Opts::reopen` opts single
cards out: such a card is reported dead every pass, stopped once (which
frees its device, so nothing reads it again), and never reopened (empty,
as in `maburgs`, = every card reopens). The web glue opts its USB
cards out, through `GsEngine::Opts::reopen`; the roster's log lines reach
`EngineIo::on_log`. The per-card and per-stream
rows of the stats snapshot are copied by `card_rows.h`, shared by
`fill_stats` and the spotter.

A host whose session ends on card loss (the web glue, the Quest) runs
`CardLoss` beside the roster (`gs/src/card_loss.h`). A USB card is lost
while it is not alive; a relay only after it was once owned, and then only
on `Lost`, `Taken` or `Refused` (a retune's not-tuned window is not a
loss). It logs `card <i> lost (<why>)` once per loss while another card
lives and `card <i> back` once the card is healthy again; when every card
is lost at once the host ends the session with the last loss's message.
`roster_stats_fields` in the same header writes the roster's part of the
stats line (`radio`, each relay's fields, the first USB card's
`usb_p99_us`/`usb_max_us`/`txfail`) for both hosts.

With `opts.threaded` the core owns three threads, all created by
`ChannelCore`: the scout thread (the boot scout), the in-flight thread (the
in-flight hop's dwells), both of which retune cards and sleep through
`host.sleep_ms`; and the window sampler (`WindowSampler`), which reads each
card's sensors on a cadence. Everything else, every public method and every
`GsHost` callback runs on the core thread, except the clocks and `sleep_ms`:
the scout, in-flight and sampler threads call `host.now_ms`, `host.now_us`
(the in-flight thread) and `host.sleep_ms`, and nothing else. `log`,
`store_channel`, the video and poll callbacks and every `GsLogs` object are
touched on the core thread only (the scout's log rows and lines are written
from the core thread's `tick`). A host's clocks and `sleep_ms` must
therefore be thread-safe; the rest need not be.
`shutdown()` joins them and must run before the cards are stopped and
destroyed; it is idempotent.

A dwell burst does not always leave the core thread. On a one-card GS (the
burst card is the TX card), with `opts.threaded` false, and for the measure
lease's burst on a one-card GS (`observe`), `ChannelCore` runs the burst's
dwells synchronously inside `tick`, and `tick` blocks in `host.sleep_ms`
for each dwell's observation window (tens of milliseconds per burst).

## The engine

`GsEngine` (`gs/src/gs_engine.{h,cpp}`) is the in-process host of `GsCore`
for a player that wants whole AUs, MSP snapshots, MAVLink and the stats
snapshot handed to it (`EngineIo`) instead of sockets and files. `Spotter`
(`gs/src/spotter.{h,cpp}`) is the receive-only one: no `GsCore`, never
transmits. Both implement `Engine` (`gs/src/engine.h`: `begin_pass`,
`on_rx`, `tick`, `stats`, one thread, one clock) and live in `mabur_gs_core`.
The web page and its replay are the users (`docs/web-gs.md` "Design").

A host that drives calibration itself reaches the core's session through
`calibration()`, `calibration_defaults()` and `calibration_width()` (the
arguments `CalControl::apply` takes), on the engine thread between passes.
`Opts::cal_log` (a `CalLog*` the host owns) and `Opts::cal_log_path` are
handed to the core at construction as `GsLogs::cal` and `GsOpts::cal_log_path`;
the defaults are a null log and `"none"`.

## Building it into a host

`gs/core_sources.cmake` sets `MABUR_GS_CORE_SOURCES`, the portable core's
source list as absolute paths, so any build tree can `include()` it. In
this tree `mabur_gs_core` is built from that list alone, and a host that
wants only the core links only it; the web GS's WASM page build, a tree of
its own, compiles the same list. `mabur_gs_host` holds the daemon's
parts (the AU ring and its doorbell and log, the UDP sink, the debug
session, the card scan, the live-config applier, the file source, the
update client and the stats exporter and sink) and links `mabur_gs_core`
PUBLIC; `maburgs` and `maburup` link it. The log classes are in the core
list because the core calls them through `GsLogs`.

## Tests

- `test_gs_core_e2e` (`tests/test_gs_core_e2e.cpp`): the real core, unthreaded on
  a fake clock, over two fake cards, against the drone's real `RcAgent`. The
  test is the host. Covers link-up, AU delivery, record and refresh,
  calibration to done, version mismatch (the update lane, the channel search
  stopping on the found drone), a dead card, live sets, log swaps between
  ticks and from inside `poll_ctl`, a drone restart inside and past
  `link_lost_ms`, a fade inside the drone's failsafe keeping the link
  session, the unlinked core, the probe expectation per AU, and the
  NACK: tagged requests under unrepairable loss, the counter over a
  same-nonce re-link and a new nonce, none with the switch off; and, on a
  one-card auto roster, a frame the scout's send gate drops left uncounted
  and without an RTT stamp.
- `test_gs_engine` (`tests/test_gs_engine.cpp`): the browser host on a fake card --
  every host callback set, page requests while unlinked, what the page reads.
- `gs_relay_e2e` (`tests/integration/test_gs_relay_e2e.py`): the real
  `maburgs` loop against a fake relay with `--no-usb`.
- `test_gs_core_boundary` (`tests/integration/check_core_boundary.sh`): the
  host-I/O grep above.
