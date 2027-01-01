#!/usr/bin/env python3
"""The real maburgs loop (no --dry-run) against a fake mabur-relay, with
--no-usb so it never opens a USB device on the host.

argv: maburgs binary, maburd binary, MABUR_DIR.
"""
import json, os, re, shutil, signal, socket, struct, subprocess, sys, tempfile, time, unittest

if len(sys.argv) >= 4:
    MABURGS, MABURD, MABUR_DIR = sys.argv[1:4]
    del sys.argv[1:4]
else:
    MABURGS, MABURD, MABUR_DIR = 'build/gs/maburgs', 'build/mabur/drone/maburd', 'third_party/mabur'
ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
sys.path.insert(0, os.path.join(ROOT, 'tests', 'integration'))
sys.path.insert(0, os.path.join(MABUR_DIR, 'tests', 'integration'))
from fake_relay import HELLO, TX, FakeRelay, load_frames

# The one 40 MHz rung web/tests/test_relay_e2e.py's OVERLAY flies: 136 is
# HT40- only, so the receiver width must derive 40.
RUNG = '[[link.ladder]]\nmcs = 0\nbw = 40\noverhead_base = 0.5\noverhead_enh = 0.25\n\n'


def sub1(text, pat, new):
    out, n = re.subn(pat, new, text, flags=re.M)
    assert n == 1, f'{pat!r} matched {n} times in the bundle config'
    return out


def free_udp_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('127.0.0.1', 0)); p = s.getsockname()[1]; s.close()
    return p


def write_cfg(tmp, name, relays, stats_ports=None, cards=False, mav_port=None):
    with open(os.path.join(ROOT, 'gs', 'bundle', 'maburgs.default.toml')) as f:
        t = f.read()
    t = sub1(t, r'^channels\s*=.*$', 'channels = [136]')
    t = sub1(t, r'^relays\s*=.*$', 'relays = [%s]' % ', '.join(f'"{r}"' for r in relays))
    t = sub1(t, r'^key_file\s*=.*$', f'key_file = "{tmp}/no-such.key"')
    t = sub1(t, r'(?:^\[\[link\.ladder\]\]\n(?:(?!\[).*\n)*)+', RUNG)
    stats_ports = stats_ports or (free_udp_port(), free_udp_port())
    t = sub1(t, r'^port = 8300\b.*$', f'port = {stats_ports[0]}')
    t = sub1(t, r'^port = 8302\b.*$', f'port = {stats_ports[1]}')
    t = sub1(t, r'^path\s*=\s*"/dev/shm/mabur-au".*$', f'path = "{tmp}/au"')
    t = sub1(t, r'^socket\s*=\s*"/run/mabur-au.sock".*$', f'socket = "{tmp}/au.sock"')
    t = sub1(t, r'^port\s*=\s*14550\b.*$', f'port = {mav_port or free_udp_port()}')
    t = sub1(t, r'^dir\s*=\s*"/media/dvr/log".*$', f'dir = "{tmp}"')
    if cards:
        for k in (r'\[\[radio\.cards\]\]', 'usb_vid', 'usb_pid', 'index'):
            t = sub1(t, rf'^#({k})', r'\1')
    p = os.path.join(tmp, name)
    with open(p, 'w') as f: f.write(t)
    return p


def make_frames(tmp):
    # As tests/integration/run_gs_e2e.sh builds frames.bin: the fixture
    # through maburd --dry-run with one RCF delivered after frame 1.
    from mabur_rc import pack_rcf, encode_profile
    w = pack_rcf(1, encode_profile(4, 20), 25, 25)
    with open(os.path.join(tmp, 'rc.bin'), 'wb') as f:
        f.write(struct.pack('<II', 1, len(w))); f.write(w)
    subprocess.run([MABURD, '-c', os.path.join(MABUR_DIR, 'bundle', 'mabur.default.toml'),
                    '--dry-run', '--in', os.path.join(ROOT, 'tests', 'fixtures', 'frame_stream.bin'),
                    '--out', os.path.join(tmp, 'frames.bin'), '--rc-in', os.path.join(tmp, 'rc.bin')],
                   check=True, capture_output=True, timeout=30)
    return load_frames(os.path.join(tmp, 'frames.bin'))


class RelayOnlyDaemon(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.mkdtemp()
        cls.addClassCleanup(shutil.rmtree, cls.tmp, True)
        # The real drone frames plus one truncated 802.11 header.
        cls.relay = FakeRelay(frames=make_frames(cls.tmp) + [b'\x88\x00' + b'\x00' * 8])
        cls.addClassCleanup(setattr, cls.relay, 'stop', True)
        cls.stats_socks = []
        for _ in range(2):
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.bind(('127.0.0.1', 0)); s.setblocking(False)
            cls.stats_socks.append(s); cls.addClassCleanup(s.close)
        cls.mav_port = free_udp_port()
        cfg = write_cfg(cls.tmp, 'gs.toml', [f'127.0.0.1:{cls.relay.port}'],
                        [s.getsockname()[1] for s in cls.stats_socks], mav_port=cls.mav_port)
        with open(cfg) as f: cls.cfg_text = f.read()
        cls.err_path = os.path.join(cls.tmp, 'stderr')
        with open(cls.err_path, 'w') as ef:
            cls.proc = subprocess.Popen([MABURGS, '-c', cfg, '--no-usb'], stderr=ef,
                                        stdout=subprocess.DEVNULL)
        cls.addClassCleanup(lambda: cls.proc.poll() is None and cls.proc.kill())
        t0 = time.time()
        while HELLO not in cls.relay.types() and time.time() - t0 < 5:
            assert cls.proc.poll() is None, 'maburgs exited:\n' + cls.err()
            time.sleep(0.05)
        assert HELLO in cls.relay.types(), 'no HELLO at the relay in 5 s:\n' + cls.err()
        # The first stats datagram comes from the loop, after every control
        # port has been opened (or warned about).
        cls.last_stats()
        for m in ('port 8400 unusable', 'port 8402 unusable', 'control port 8401 unusable'):
            assert m not in cls.err(), f'{m} (another maburgs running?):\n' + cls.err()

    @classmethod
    def tearDownClass(cls):
        cls.proc.send_signal(signal.SIGTERM)
        rc = cls.proc.wait(timeout=3)
        assert rc == 0, f'maburgs exit {rc} on SIGTERM:\n' + cls.err()

    @classmethod
    def err(cls):
        with open(cls.err_path) as f: return f.read()

    @classmethod
    def last_stats(cls, timeout=3):
        # Newest JSON datagram on the first stats socket, waiting for one.
        s, last, t0 = cls.stats_socks[0], None, time.time()
        while last is None and time.time() - t0 < timeout:
            try:
                while True: last = s.recv(65536)
            except BlockingIOError:
                if last is None: time.sleep(0.05)
        assert last is not None, 'no stats datagram:\n' + cls.err()
        return json.loads(last)

    @staticmethod
    def frames_out(st):
        # The sideport fields StatsExporter writes from StatsInput::frames_clean / frames_truncated.
        return st['link']['video']['clean'] + st['link']['video']['truncated']

    def wait_for(self, cond, secs):
        t0 = time.time()
        while not cond():
            self.assertLess(time.time() - t0, secs, 'timed out:\n' + self.err())
            time.sleep(0.05)

    def udp(self, port, msg):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.settimeout(2)
        try:
            s.sendto(msg.encode(), ('127.0.0.1', port))
            return s.recv(4096).decode().strip()
        finally:
            s.close()

    def sessions(self):
        return sorted(d for d in os.listdir(self.tmp)
                      if re.fullmatch(r'\d{4}', d) and os.path.isdir(os.path.join(self.tmp, d)))

    def size(self, sess, name):
        p = os.path.join(self.tmp, sess, name)
        return os.path.getsize(p) if os.path.exists(p) else -1

    def test_debug_log_live_toggle(self):
        self.assertEqual(self.sessions(), [])
        self.assertEqual(self.udp(8402, 'set debug_log.enable = true'), 'ok')
        self.wait_for(lambda: len(self.sessions()) == 1, 3)
        s1 = self.sessions()[0]
        for name in ('ctl.log', 'scan.log', 'fec.log', 'probe.log', 'au.log', 'flight.jsonl'):
            self.wait_for(lambda: self.size(s1, name) > 0, 3)
        a = self.size(s1, 'ctl.log'); f = self.size(s1, 'flight.jsonl')
        self.wait_for(lambda: self.size(s1, 'ctl.log') > a and self.size(s1, 'flight.jsonl') > f, 3)
        self.assertEqual(self.udp(8402, 'set debug_log.enable = false'), 'ok')
        self.wait_for(lambda: 'debug-log: off' in self.err(), 3)
        time.sleep(0.5); a = self.size(s1, 'ctl.log'); time.sleep(0.5)
        self.assertEqual(self.size(s1, 'ctl.log'), a)
        self.assertEqual(self.udp(8402, 'set debug_log.enable = true'), 'ok')
        self.wait_for(lambda: len(self.sessions()) == 2, 3)
        s2 = self.sessions()[1]
        self.wait_for(lambda: self.size(s2, 'ctl.log') > 0, 3)
        b = self.size(s2, 'ctl.log')
        self.wait_for(lambda: self.size(s2, 'ctl.log') > b, 3)
        self.assertEqual(self.udp(8402, 'set debug_log.enable = false'), 'ok')
        self.assertIsNone(self.proc.poll())

    def test_boots_relay_only(self):
        self.assertIn('cards: no USB radio; running relay-only (1 relay)', self.err())
        self.assertIn(f'cards: card 0 = relay 127.0.0.1:{self.relay.port}', self.err())
        self.assertIsNone(self.proc.poll())

    def test_never_touches_usb(self):
        self.assertNotIn('cards: scanning USB', self.err())
        self.assertNotRegex(self.err(), r'cards: card \d+ = [0-9a-f]{4}:[0-9a-f]{4} at usb')
        fd_dir = f'/proc/{self.proc.pid}/fd'
        fds = [os.readlink(os.path.join(fd_dir, n)) for n in os.listdir(fd_dir)]
        self.assertFalse([d for d in fds if d.startswith('/dev/bus/usb')], fds)

    def test_relay_owned_and_tuned(self):
        self.wait_for(lambda: self.relay.tuned == (136, 2), 5)

    def test_transmits_while_searching(self):
        self.wait_for(lambda: TX in self.relay.types(), 5)

    def test_stats_sideport(self):
        st = self.last_stats()
        self.assertEqual(st['v'], 1)
        self.assertEqual(len(st['cards']), 1)
        self.assertEqual(st['link']['state'], 'beaconing')
        self.assertEqual(st['link']['channel'], 136)

    def test_counts_relay_frames_but_emits_no_video(self):
        a = self.last_stats(); time.sleep(1.0); b = self.last_stats()
        self.assertGreater(b['cards'][0]['frames'], a['cards'][0]['frames'])
        self.assertEqual(self.frames_out(b), 0)
        # The zero above only means something if video bodies reached the
        # session gate: a stream is listed once it has bodies, and the gap
        # timeout adapts away from its configured floor as frames arrive.
        self.assertTrue(b['link']['streams'], b['link'])
        floor = int(re.search(r'^frame_gap_timeout_ms\s*=\s*(\d+)', self.cfg_text, re.M).group(1))
        # Its rate needs two looks a second apart, both after the first body.
        self.wait_for(lambda: self.last_stats()['link']['video']['gap_ms'][0] != floor, 3)
        self.assertNotRegex(self.err(), r'au_ring \S+ unusable; disabled')

    def test_survives_garbage_frames(self):
        time.sleep(1.0); self.assertIsNone(self.proc.poll())

    def test_live_config_get_set(self):
        self.assertEqual(self.udp(8402, 'get link.nack.enable'), 'ok true')
        self.assertEqual(self.udp(8402, 'set link.nack.enable = false'), 'ok')
        self.assertEqual(self.udp(8402, 'get link.nack.enable'), 'ok false')

    def test_cal_control_while_unlinked(self):
        self.assertTrue(self.udp(8400, 'status').startswith('ok '))
        self.assertTrue(self.udp(8400, 'start').startswith('err '))
        self.assertEqual(self.udp(8400, 'abort'), 'ok nothing running')


    def send(self, port, msg):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.sendto(msg if isinstance(msg, bytes) else msg.encode(), ('127.0.0.1', port)); s.close()

    def test_rec_port(self):
        self.send(8401, 'vtx_rec on')
        self.wait_for(lambda: 'maburgs: VTX record wish -> on' in self.err(), 2)
        self.send(8401, 'refresh no-such-reason')
        self.wait_for(lambda: 'maburgs: unknown refresh reason from the player: no-such-reason'
                      in self.err(), 2)

    def test_mavlink_endpoint_learns_its_peer(self):
        self.assertFalse(self.last_stats()['link']['mav']['peer'])
        self.send(self.mav_port, b'\xfd' + b'\x00' * 11)
        self.wait_for(lambda: self.last_stats()['link']['mav']['peer'], 3)

    def test_msp_live_toggle(self):
        was = self.udp(8402, 'get msp.enable')
        self.assertIn(was, ('ok true', 'ok false'))
        on_line, off_line = 'maburgs: MSP OSD -> udp', 'maburgs: MSP OSD off'
        flip = 'false' if was == 'ok true' else 'true'
        n_on, n_off = self.err().count(on_line), self.err().count(off_line)
        self.assertEqual(self.udp(8402, f'set msp.enable = {flip}'), 'ok')
        self.assertEqual(self.udp(8402, f'set msp.enable = {was[3:]}'), 'ok')
        self.wait_for(lambda: self.err().count(on_line) == n_on + 1
                      and self.err().count(off_line) == n_off + 1, 2)
        self.assertIsNone(self.proc.poll())

    def test_sigusr1_dumps_a_stats_line(self):
        n = self.err().count('stats: state=')
        for _ in range(3):
            self.proc.send_signal(signal.SIGUSR1); time.sleep(0.1)
        # The 1 Hz cadence alone gives at most one line in this window.
        self.wait_for(lambda: self.err().count('stats: state=') >= n + 3, 0.6)

    def test_ports_in_one_burst(self):
        socks = []
        for port, msg in ((8400, 'status'), (8402, 'get link.nack.enable')):
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.settimeout(2)
            s.sendto(msg.encode(), ('127.0.0.1', port)); socks.append(s)
        self.send(8401, 'vtx_rec off')
        for s in socks:
            self.assertTrue(s.recv(4096).decode().startswith('ok')); s.close()
        self.wait_for(lambda: 'maburgs: VTX record wish -> off' in self.err(), 2)


class NoUsbStartup(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def run_gs(self, cfg):
        return subprocess.run([MABURGS, '-c', cfg, '--no-usb'], capture_output=True,
                              text=True, timeout=2)

    def test_no_relays_exits_1(self):
        p = self.run_gs(write_cfg(self.tmp, 'gs.toml', []))
        self.assertEqual(p.returncode, 1, p.stderr)
        self.assertIn('error: no supported radio found on USB and no radio.relays', p.stderr)
        self.assertNotIn('cards: scanning USB', p.stderr)

    def test_explicit_cards_exits_2(self):
        p = self.run_gs(write_cfg(self.tmp, 'gs.toml', [], cards=True))
        self.assertEqual(p.returncode, 2, p.stderr)
        self.assertIn('error: --no-usb needs radio.cards empty', p.stderr)


if __name__ == '__main__':
    unittest.main()
