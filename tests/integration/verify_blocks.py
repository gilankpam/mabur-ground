#!/usr/bin/env python3
"""Usage: verify_blocks.py BODIES N -- the drone's dry-run output really packs
N FEC blocks per video packet. maburgs --dry-run logs nothing when it follows
the drone, but its decoder drops every block of another size than the one it
is set to. So once this has shown the drone sends N, byte-exact AUs out of
maburgs prove that it followed."""
import os, sys
sys.path.insert(0, os.path.join(os.environ["MABUR_DIR"], "tools", "bench"))
import decode_bodies as db

# SBI header: byte 3 = stream id (0 base, 1 enh), byte 6 = blocks in the body.
bodies = (db.strip_to_body(f)[1] for f in db.read_frames(sys.argv[1]))
most = max((b[6] for b in bodies if b[3] & 0x7F <= 1), default=0)
assert most == int(sys.argv[2]), f"video packets carry up to {most} blocks, not {sys.argv[2]}"
