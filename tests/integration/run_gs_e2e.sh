#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
BUILD=${BUILD:-build}
# maburd and the drone bundle come from the pinned mabur (or MABUR_DIR).
export MABUR_DIR="${MABUR_DIR:-$PWD/third_party/mabur}"
MABURD="${MABURD:-$BUILD/mabur/drone/maburd}"
MABURGS=$BUILD/gs/maburgs
FIX=tests/fixtures/frame_stream.bin
GSCFG=gs/bundle/maburgs.default.toml
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# BLOCKS_PER_PACKET=2|4 runs the same checks against a drone set to that many
# FEC blocks per packet (the GS has no setting for it: it follows the drone).
# The recovery counts in the seed comments below are for 1 block; at 2 and 4
# only the checks themselves hold.
DRONE_CFG="${DRONE_CFG:-$MABUR_DIR/bundle/mabur.default.toml}"
BLOCKS=${BLOCKS_PER_PACKET:-1}
if [ "$BLOCKS" != 1 ]; then
  { cat "$DRONE_CFG"; printf '\n[fec]\nblocks_per_packet = %s\n' "$BLOCKS"; } > "$TMP/drone.toml"
  DRONE_CFG="$TMP/drone.toml"
fi

# RCF delivered after frame 1 (same trick as run_host_e2e.sh). 2-stream
# space: the fixture alternates
# TRAIL_R/TRAIL_N on its 12 P frames, so classify_frame routes 6 of them to
# sid 1 (enh) -- and the RCF IS needed for reachability here (MAX_RANGE
# sheds sid 1 until it lands), on top of exercising the RCF path and
# dropping the FEC overhead from the boot default (0.5) to 0.25 partway
# through, same as run_host_e2e.sh's RCF check.
python3 - "$TMP/rc.bin" <<'EOF'
import sys, os, struct
# Packed by tests/integration/mabur_rc.py: RC_VERSION read from rc_proto.h, tag under the dry-run replay session (1,1).
sys.path.insert(0, os.path.join(os.environ["MABUR_DIR"], "tests", "integration"))
from mabur_rc import pack_rcf, encode_profile
w = pack_rcf(1, encode_profile(4, 20), 25, 25)
with open(sys.argv[1], "wb") as f:
    f.write(struct.pack("<II", 1, len(w))); f.write(w)
EOF
"$MABURD" -c "$DRONE_CFG" --dry-run --in "$FIX" \
  --out "$TMP/frames.bin" --rc-in "$TMP/rc.bin"
python3 tests/integration/verify_blocks.py "$TMP/frames.bin" "$BLOCKS"

# maburgs captures each reassembled AU via --out-aus (PR C: the RTP output
# is gone), so verify_aus.py compares NAL lists against the fixture frames.
# --require-all iterates every sid present in the fixture (both 0 and 1
# here), so this is already a both-streams-present assertion; --min-stream1
# is added anyway for symmetry with --min-stream0 and to be explicit about
# what's being gated.
echo "== clean: all 13 frames recovered NAL-exact, both streams =="
"$MABURGS" -c "$GSCFG" --dry-run --in "$TMP/frames.bin" --out-aus "$TMP/aus0.bin" \
  2> "$TMP/clean.err"
python3 tests/integration/verify_aus.py "$TMP/aus0.bin" "$FIX" --require-all \
  --min-stream0 1.0 --min-stream1 1.0
grep -qE 'refresh_requests=0$' "$TMP/clean.err" || { echo "clean replay must not ask for a refresh"; cat "$TMP/clean.err"; exit 1; }

echo "== an old config with block-counted keys still starts and names them once =="
{ printf '[fec]\nsymbol_size = 332\nseq_horizon = 512\n\n'; cat "$GSCFG"; } > "$TMP/old.toml"
"$MABURGS" -c "$TMP/old.toml" --dry-run --in "$TMP/frames.bin" 2> "$TMP/old.err"
[ "$(grep '^config: ' "$TMP/old.err")" = \
  "config: 2 old key(s) ignored, they follow the drone now: fec.symbol_size, fec.seq_horizon" ] || {
  echo "old keys not named exactly once"; cat "$TMP/old.err"; exit 1; }
! grep -q 'ignored' "$TMP/clean.err" || { echo "the shipped config carries an old key"; exit 1; }

echo "== 15% single-card loss: both streams must fully deliver =="
# Seed pinned to 23: the fixture's P frames are one symbol plus one repair
# (one body each at the drone's default of 1 FEC block per packet), so a bad
# LCG roll that takes both loses the frame, and one that takes a stream's
# very first body loses that frame too (a repair alone cannot anchor the
# stream's seqs). Neither is a decoder bug. Verified against this exact
# fixture+seed: repairs rebuild 3 base symbols and 1 enh symbol, and both
# streams clear (stream 0 7/7, stream 1 6/6); the loss floor is a property
# of this fixture's geometry, not a promise every seed holds.
"$MABURGS" -c "$GSCFG" --dry-run --in "$TMP/frames.bin" \
  --drop-pct 15 --seed 23 --out-aus "$TMP/aus1.bin"
python3 tests/integration/verify_aus.py "$TMP/aus1.bin" "$FIX" \
  --min-stream0 1.0 --min-stream1 1.0

echo "== 2 cards, 20% independent loss each: union recovers everything, both streams =="
# Seed pinned to 2: --cards N round-robins *frames* across cards rather than
# duplicating them, so each body lands on exactly one card's independent
# per-card LCG drop roll, and a short fixture can correlate that roll onto the
# same body's sources+repairs and rank-deficient the GF(256) solve. That is a
# genuine FEC-capacity edge, not a decoder bug. Whole-frame units make it
# sharper than the pre-frame-shm packet stream did: ONE unrecoverable body
# can cost a whole frame. Seed 2 rebuilds one base symbol from a repair and
# clears both streams.
"$MABURGS" -c "$GSCFG" --dry-run --in "$TMP/frames.bin" \
  --cards 2 --drop-pct 20 --seed 2 --out-aus "$TMP/aus2.bin"
python3 tests/integration/verify_aus.py "$TMP/aus2.bin" "$FIX" --require-all \
  --min-stream0 1.0 --min-stream1 1.0

echo "== 40% loss past the FEC: a lost or truncated AU must raise a refresh request =="
# Seed 87 truncates a base AU and skips a whole AU mid-stream (frames_out
# truncated=1), so this run arms on a base hole and on an AU the stream
# skipped ("lost": the skipped AU's layer is unknown, so it counts as base;
# the AU emitted after the skip carries it). AUs lost after the fixture's
# last AU have no successor to carry them and arm nothing here. The
# fixture's only IRAP is its first frame, so the request never heals and
# the count stays at 1.
"$MABURGS" -c "$GSCFG" --dry-run --in "$TMP/frames.bin" \
  --drop-pct 40 --seed 87 --out-aus "$TMP/aus3.bin" 2> "$TMP/lossy.err" || true
grep -E 'refresh_requests=[1-9]' "$TMP/lossy.err" || { echo "lossy replay produced no refresh request"; cat "$TMP/lossy.err"; exit 1; }

echo "== all GS E2E checks passed =="
