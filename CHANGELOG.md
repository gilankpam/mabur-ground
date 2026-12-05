# Changelog

Each `## vX.Y.Z` section is written before that version is tagged and
becomes the top of its GitHub release. The `**Changes**` lines inside it, up
to the first blank line, are what the goggles menu and the upgrade package
show: keep them short, `- ` bullets, no blank line inside the block. Use
`###` headings inside a section. Releases before this file:
https://github.com/gilankpam/mabur-ground/releases

## v0.4.0

A minor release: the GS keeps the drone's radio width on its ladder's.
Pairs with drone v0.4.x.

### Highlights

- **Drone width follows the ladder.** The GS sets the drone's new
  `RADIO_WIDTH` parameter to its own width (40 if any rung or the pin is
  40, else 20), at link-up and on every ladder change. With an all-20
  ladder the drone now flies 20 MHz too. (#19)
  - A width the drone refuses (its channel set can't do 40) is held and not
    retried until the drone re-links or the ladder moves.
  - Auto walls wait until the drone's width matches, so they calibrate once.
  - `RADIO_WIDTH` is managed by the GS: `vtx set` refuses it and the web
    GS's VTX tab hides it.
  - The sideport gains `link.drone_width`. A drone that stays on another
    width for 5 s is logged once (an older drone always is).
- **Pinned channel holds.** With the GS pinned to a channel the drone
  wasn't on, the link dropped every second or so: a stale pre-hop
  acknowledgement sent the GS back to the old channel. A confirmed hop now
  wins. (#18)

### Upgrading

- Drone first: Firmware › Drone (v0.4.0). Then GS: Firmware › Ground
  station › Check online (Stable).

**Changes**
- GS sets the drone's radio width from the ladder
- Fix: pinned channel no longer drops the link
- Needs drone v0.4.0

## v0.3.1

A patch release: **record on arm**. Pairs with drone v0.3.x; the drone needs
v0.3.1 to send its arm state.

### Highlights

- **Record on arm.** Recording › **Record on arm** starts a recording when
  the drone arms, to wherever REC records. **Stop after disarm** (At once /
  5 / 10 / 30 s) ends it after a disarm; re-arming in time keeps one
  recording. (#13, thanks @mikecarr)
  - Off by default (`[dvr] record_on_arm`, `disarm_stop_s`); both apply at once.
  - The row warns "No arm state from drone" when none arrives: a drone
    before v0.3.1, the drone's `msp.enable` off, or an FC that doesn't
    answer `MSP_STATUS`.
  - An unknown arm state never starts or stops a recording; pressing REC
    cancels a pending stop.
- The sideport gains `drone.armed` (true / false / null).

### Known limits

- Recording stops only on a disarm the GS sees: land and pull the drone's
  battery within the stop delay, and the GS keeps recording until you
  press REC.

### Upgrading

- GS: Firmware › Ground station › Check online (Stable). Drone: v0.3.1
  from Firmware › Drone, for the arm state.

**Changes**
- Record on arm: Recording › Record on arm
- Needs drone v0.3.1 for the arm state
