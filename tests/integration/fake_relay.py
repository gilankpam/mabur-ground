"""Fake mabur-relay v4 (UDP) shared by the web and daemon e2e tests."""
import socket, struct, threading

FRAME, HELLO, TUNE, STATUS, TX = 1, 2, 3, 4, 5

def hdr(t): return struct.pack('<HBB', 0x524D, 4, t)
def status(state, ch, sec, you_own, tune_id=0):
    # v4 STATUS is 51 bytes: the v3 47-byte layout (header + tune_id/state/
    # channel/sec/owner/you_own + 9 zeroed u32 counters) plus tx_scan_drop
    # (u32) appended at offset 47. No SURVEY feed needed for this test.
    return hdr(STATUS) + struct.pack('<HBBBBB', tune_id, state, ch, sec, 1, you_own) + b'\0' * 40
def relay_frame(seq, dot11):
    return hdr(FRAME) + struct.pack('<IBBBBbbbbI', seq, 136, 2, 0x04, 4, -40, -42, -95, -95, seq) + dot11
def qos_frame(seq, dot_seq):
    d = bytes([0x88, 0, 0, 0]) + b'\xff' * 6 + bytes([0x57, 0x42, 0x75, 0x05, 0xd6, 0x00]) * 2
    d += struct.pack('<H', dot_seq << 4) + b'\0\0' + bytes(range(40))
    return relay_frame(seq, d)

def load_frames(path):
    # maburd --dry-run --out file: u32-LE length, then [radiotap | dot11 | body];
    # returns each record with the radiotap header (LE u16 length at offset 2) stripped.
    # Malformed records are skipped as gs/src/frame_file_source.cpp does; a
    # zero length or a short read ends the file.
    with open(path, 'rb') as f: b = f.read()
    out, i = [], 0
    while i + 4 <= len(b):
        n = struct.unpack_from('<I', b, i)[0]; i += 4
        rec = b[i:i + n]; i += n
        if n == 0 or len(rec) < n: break
        if n < 4: continue
        rl = struct.unpack_from('<H', rec, 2)[0]
        if rl + 1 > n: continue
        out.append(rec[rl:])
    return out

class FakeRelay:
    def __init__(self, own=True, answer=True, tune_fail=False, frames=None):
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.s.bind(('127.0.0.1', 0)); self.port = self.s.getsockname()[1]
        self.own, self.answer, self.stop = own, answer, False
        self.tune_fail = tune_fail
        self.frames = frames   # None: synthetic flood; else cycle these 802.11 frames
        self.stolen = False   # another client took ownership mid-session
        self.got, self.peer, self.tuned = [], None, None
        threading.Thread(target=self.run, daemon=True).start()
    def steal(self):
        # Another UDP subscriber takes ownership: the relay stays tuned on
        # our channel (state 0), but you_own flips to 0 for us.
        self.own = False
        self.stolen = True
    def run(self):
        self.s.settimeout(0.05); seq = 0
        while not self.stop:
            try:
                b, a = self.s.recvfrom(4096); self.peer = a; self.got.append(b)
                t = b[3]
                if t == TUNE: self.tuned = (b[6], b[7])
                if self.answer and t in (HELLO, TUNE):
                    if self.tune_fail:
                        # State 2 (mid-retune/refused) on a channel other
                        # than what was requested: we own the relay but it
                        # never reaches our channel/sec.
                        self.s.sendto(status(2, 100, 0, 1), a)
                    elif self.stolen:
                        ch, sec = self.tuned or (0, 0)
                        self.s.sendto(status(0, ch, sec, 0), a)
                    else:
                        ch, sec = self.tuned or (0, 0)
                        self.s.sendto(status(0 if self.own else 3, ch, sec, 1 if self.own else 0), a)
            except socket.timeout: pass
            if self.peer and self.answer and self.own:
                for _ in range(20):
                    f = (qos_frame(seq, seq & 0xFFF) if self.frames is None
                         else relay_frame(seq, self.frames[seq % len(self.frames)]))
                    self.s.sendto(f, self.peer); seq += 1
    def types(self): return [b[3] for b in self.got]
