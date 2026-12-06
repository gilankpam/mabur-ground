#!/usr/bin/env bash
# WebGs AU output == maburgs --dry-run --out-aus on the same frame file,
# clean and lossy. webgs runs Spotter
# mode (always decodes, like the dry-run, which negotiates no session) with
# --fixed-gap: the dry-run has no GapTimeoutPolicy. Then the gs-mode replay
# (the GS core behind a synthetic DISC_ACK, --fake-ack) must deliver the
# spotter's AUs byte for byte: its session is open before the first body,
# so the session gate costs it no AU.
set -euo pipefail
cd "$(dirname "$0")/../.."
: "${BUILD:?}"
MABURGS=$BUILD/gs/maburgs
WEBGS=$BUILD/web/webgs
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# frames.bin + gs.toml (same config on both sides, au_ring off): shared with
# web/tests/test_wasm_parity.sh.
bash tests/integration/web_frames_gen.sh "$TMP"

for spec in "0 1" "5 7" "15 3"; do
  set -- $spec; drop=$1; seed=$2
  rm -f "$TMP/ref.aus" "$TMP/web.aus"
  "$MABURGS" -c "$TMP/gs.toml" --dry-run --in "$TMP/frames.bin" --drop-pct "$drop" \
      --seed "$seed" --out-aus "$TMP/ref.aus" 2>/dev/null
  "$WEBGS" replay "$TMP/frames.bin" "$TMP/web.aus" -c "$TMP/gs.toml" --mode spotter \
      --drop-pct "$drop" --seed "$seed" --fixed-gap 2>"$TMP/spotter.err"
  [ -s "$TMP/ref.aus" ] || { echo "FAIL: maburgs wrote no AUs drop=$drop seed=$seed"; exit 1; }
  cmp "$TMP/ref.aus" "$TMP/web.aus" || { echo "FAIL: AU mismatch drop=$drop seed=$seed"; exit 1; }
  "$WEBGS" replay "$TMP/frames.bin" "$TMP/gs.aus" -c "$TMP/gs.toml" --mode gs --fake-ack \
      --drop-pct "$drop" --seed "$seed" 2>"$TMP/gs.err"
  sp_aus=$(grep -o 'aus_out=[0-9]*' "$TMP/spotter.err")
  gs_aus=$(grep -o 'aus_out=[0-9]*' "$TMP/gs.err")
  [ -n "$sp_aus" ] && [ "$sp_aus" = "$gs_aus" ] || {
    echo "FAIL: gs replay $gs_aus vs spotter $sp_aus drop=$drop seed=$seed"; exit 1; }
  cmp "$TMP/web.aus" "$TMP/gs.aus" || { echo "FAIL: gs replay AU bytes drop=$drop seed=$seed"; exit 1; }
  echo "ok drop=$drop seed=$seed ($(stat -c %s "$TMP/ref.aus") bytes, gs $gs_aus)"
done
echo "== web_au_parity passed =="
