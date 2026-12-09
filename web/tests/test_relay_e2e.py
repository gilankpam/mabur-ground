#!/usr/bin/env python3
"""webgs live --relay against a fake mabur-relay v4 (UDP). argv[1] = webgs binary."""
import socket, struct, subprocess, sys, threading, time, unittest, json
import tempfile, os, atexit

WEBGS = sys.argv.pop(1) if len(sys.argv) > 1 else 'build/web/webgs'
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tests', 'integration'))
from fake_relay import FRAME, HELLO, TUNE, STATUS, TX, hdr, status, qos_frame, FakeRelay

def overlay(text):
    f = tempfile.NamedTemporaryFile('w', suffix='.toml', delete=False)
    f.write(text); f.close()
    atexit.register(os.unlink, f.name)
    return f.name

# The bundle's set does not hold 136: a one-member set so --ch 136 is a
# member. channel = "auto" (not a pin), so a relay-only GS roster takes the
# core's relay search-only path (no boot scan) rather than the pin's. The
# ladder's one 40 MHz rung is what derives the receiver width below (136 is
# HT40- only, no 20 MHz pair test here) -- the bundle's own all-20 ladder
# would derive 20 instead.
OVERLAY = overlay('[radio]\nchannels = [136]\nchannel = "auto"\n'
                   '\n[link]\nstatic_mcs = -1\nmax_mcs = 7\n'
                   '\n[[link.ladder]]\nmcs = 0\nbw = 40\noverhead_base = 0.5\noverhead_enh = 0.25\n')
# What the page sends at 20 MHz for a set with no 40 MHz pair: no width key
# under [radio] (there is none any more) and a ladder at 20, so the loader
# checks the set at the derived width, 20, not the bundle's 40.
LINK20 = ('\n[link]\nstatic_mcs = -1\nstatic_bw = 20\nmax_mcs = 7\n'
          '\n[[link.ladder]]\nmcs = 0\nbw = 20\noverhead_base = 0.5\noverhead_enh = 0.25\n')
OVERLAY_GS20 = overlay('[radio]\nchannels = [165]\nchannel = 165\n' + LINK20)
OVERLAY_SP20 = overlay('[radio]\nchannels = [165]\nchannel = "auto"\n' + LINK20)


# w=None (the default) omits --w, so the CLI derives the width from the
# overlay's [link] (maburgs::derived_width) instead of asserting one that
# might disagree with it; pass w= explicitly only to exercise a page pick
# that itself needs checking against that derivation.
def run_webgs(port, mode, secs, ch=136, w=None, ov=OVERLAY):
    args = [WEBGS, 'live', '--relay', f'127.0.0.1:{port}', '--mode', mode,
            '--ch', str(ch), '--secs', str(secs), '--overlay', ov]
    if w is not None:
        args += ['--w', str(w)]
    return subprocess.run(args, capture_output=True, text=True, timeout=30)

def stats(out):
    return [json.loads(l[6:]) for l in out.splitlines() if l.startswith('STATS ')]

def bodies(st):
    return sum(c['frames'] for c in st['cards'])

class RelayE2E(unittest.TestCase):
    def test_gs_owned_tunes_receives_and_transmits(self):
        r = FakeRelay()
        p = run_webgs(r.port, 'gs', 3); r.stop = True
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(r.tuned, (136, 2))                      # 136 HT40-: sec 2
        self.assertIn(HELLO, r.types()); self.assertIn(TX, r.types())
        tx = [b for b in r.got if b[3] == TX][0]
        self.assertEqual((tx[4], tx[5]), (0, 0x03))              # MCS0, LDPC|STBC
        self.assertEqual(tx[6], 0x40)                            # probe-req control frame
        self.assertEqual(tx[16:22], bytes([0x57, 0x42, 0x75, 0x05, 0xd6, 0x00]))
        st = stats(p.stdout)[-1]
        self.assertEqual(st['radio'], 'relay'); self.assertEqual(st['relay_owned'], 1)
        self.assertGreater(bodies(st), 100); self.assertEqual(st['relay_gaps'], 0)
        self.assertEqual(st['link']['channel'], 136)
        self.assertEqual(len(st['cards']), 1)                    # revert: the line carries no sideport cards[] -> KeyError here
        self.assertEqual(st['scan']['state'], 'off')                # auto, relay-only roster: search-only
        self.assertIsNone(st['follow_state'])

    def test_gs_20mhz_set_passes_the_loader(self):
        # 165 has no 40 MHz pair: valid at 20 only. The overlay's all-20
        # ladder derives width 20, which is what lets the loader accept it.
        r = FakeRelay()
        p = run_webgs(r.port, 'gs', 3, ch=165, w=20, ov=OVERLAY_GS20); r.stop = True
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertNotIn('ERROR', p.stdout)
        self.assertEqual(r.tuned, (165, 0))
        st = stats(p.stdout)[-1]
        self.assertEqual(st['link']['channel'], 165); self.assertEqual(st['link']['op']['bw'], 20)

    def test_spotter_20mhz_set_passes_the_loader(self):
        r = FakeRelay()
        p = run_webgs(r.port, 'spotter', 3, ch=165, w=20, ov=OVERLAY_SP20); r.stop = True
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertNotIn('ERROR', p.stdout)

    def test_gs_refused_when_not_owner(self):
        r = FakeRelay(own=False)
        t0 = time.time(); p = run_webgs(r.port, 'gs', 10); r.stop = True
        self.assertNotEqual(p.returncode, 0)
        self.assertIn('ERROR relay owned by another client', p.stdout)
        self.assertLess(time.time() - t0, 6)
        self.assertNotIn(TX, r.types())

    def test_spotter_is_refused_when_not_owner(self):
        # One relay, one client: the page is the relay's
        # tune owner in BOTH modes; a refusal is an operator error, not a listen-only path.
        r = FakeRelay(own=False)
        t0 = time.time(); p = run_webgs(r.port, 'spotter', 10); r.stop = True
        self.assertNotEqual(p.returncode, 0)
        self.assertIn('ERROR relay owned by another client', p.stdout)
        self.assertLess(time.time() - t0, 6)
        self.assertIn(TUNE, r.types())           # it did ask
        self.assertNotIn(TX, r.types())

    def test_spotter_owned_receives_without_tx(self):
        r = FakeRelay()
        p = run_webgs(r.port, 'spotter', 3); r.stop = True
        self.assertEqual(p.returncode, 0, p.stdout + p.stderr)
        self.assertEqual(r.tuned, (136, 2))
        self.assertNotIn(TX, r.types())
        st = stats(p.stdout)[-1]
        self.assertEqual(st['link']['channel'], 136)
        self.assertEqual(st['follow_state'], 'locked')   # the fake relay's frames arrive on 136 (FRAME header channel)
        self.assertEqual(st['follows'], 0)
        self.assertGreater(bodies(st), 100)

    def test_silent_relay_is_unreachable(self):
        r = FakeRelay(answer=False)
        t0 = time.time(); p = run_webgs(r.port, 'gs', 10); r.stop = True
        self.assertIn('ERROR relay unreachable', p.stdout)
        self.assertLess(time.time() - t0, 6)

    def test_gs_tune_failed(self):
        r = FakeRelay(tune_fail=True)
        t0 = time.time(); p = run_webgs(r.port, 'gs', 10); r.stop = True
        self.assertIn('ERROR relay cannot tune', p.stdout)
        self.assertLess(time.time() - t0, 6)
        self.assertNotIn(TX, r.types())

    def test_status_stops_is_lost(self):
        r = FakeRelay()
        def mute(): time.sleep(1.5); r.answer = False
        threading.Thread(target=mute, daemon=True).start()
        p = run_webgs(r.port, 'gs', 10); r.stop = True
        self.assertIn('ERROR relay lost', p.stdout)

    def test_gs_ownership_taken_mid_session_reports_and_exits(self):
        r = FakeRelay()
        def steal(): time.sleep(3); r.steal()
        threading.Thread(target=steal, daemon=True).start()
        t0 = time.time(); p = run_webgs(r.port, 'gs', 10); r.stop = True
        self.assertNotEqual(p.returncode, 0)
        self.assertIn('ERROR relay taken by another client', p.stdout)
        self.assertLess(time.time() - t0, 6)

    def test_gs_ownership_taken_late_reports_and_exits(self):
        # Theft past RemoteCard's 5 s refused-restart point: the page's card
        # never restarts, so the refusal is reported, not reset away.
        r = FakeRelay()
        def steal(): time.sleep(7); r.steal()
        threading.Thread(target=steal, daemon=True).start()
        t0 = time.time(); p = run_webgs(r.port, 'gs', 15); r.stop = True
        self.assertNotEqual(p.returncode, 0)
        self.assertIn('ERROR relay taken by another client', p.stdout)
        self.assertLess(time.time() - t0, 12)

    def test_spotter_ownership_taken_mid_session_reports_and_exits(self):
        # One relay, one client: a spotter owns the relay too, so losing it
        # mid-session is the same operator error as for a GS.
        r = FakeRelay()
        def steal(): time.sleep(1); r.steal()
        threading.Thread(target=steal, daemon=True).start()
        t0 = time.time(); p = run_webgs(r.port, 'spotter', 10); r.stop = True
        self.assertNotEqual(p.returncode, 0)
        self.assertIn('ERROR relay taken by another client', p.stdout)
        self.assertLess(time.time() - t0, 6)

if __name__ == '__main__':
    unittest.main()
