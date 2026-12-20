"""Guest-side: play one public video page in a private Chromium profile and record media health.

Usage (on Brook, uid 1000):
  python3 chromium_media_probe.py WORK WRAPPER URL [seconds] [extra chromium flags...]

Launches Chromium through WRAPPER with a private profile (BROOK_CHROMIUM_PROFILE) and a
DevTools port, then records what chrome://media-internals would show: the DevTools Media
domain's player properties, events, messages and errors. Every two seconds it also samples
the page's <video> element (currentTime, getVideoPlaybackQuality, buffered range, readyState,
the player error overlay text). Console errors and exceptions are kept as well.
Writes WORK/events.jsonl and prints one MEDIA_PROBE_RESULT JSON line. Signs in to nothing;
a consent interstitial is dismissed with its "Reject all" button only.
"""
import base64, json, os, select, socket, struct, subprocess, sys, time, urllib.request
from pathlib import Path

PORT = 9339


class DevTools:
    def __init__(self, ws_url):
        rest = ws_url.split('//', 1)[1]
        hostport, path = rest.split('/', 1)
        host, port = hostport.split(':')
        self.socket = socket.create_connection((host, int(port)), timeout=30)
        self.buffer = bytearray()
        key = base64.b64encode(os.urandom(16)).decode()
        self.socket.sendall((f'GET /{path} HTTP/1.1\r\nHost: {hostport}\r\nUpgrade: websocket\r\n'
                             f'Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n').encode())
        while b'\r\n\r\n' not in self.buffer:
            self.fill(time.monotonic() + 30)
        head, _, rest = bytes(self.buffer).partition(b'\r\n\r\n')
        if b' 101 ' not in head.split(b'\r\n', 1)[0]:
            raise RuntimeError('DevTools websocket upgrade refused')
        self.buffer = bytearray(rest)
        self.seq = 0
        self.events = []

    def fill(self, deadline):
        # Own buffer plus select: a timed-out read never corrupts the stream.
        left = deadline - time.monotonic()
        if left <= 0 or not select.select([self.socket], [], [], left)[0]:
            raise TimeoutError
        chunk = self.socket.recv(1 << 16)
        if not chunk:
            raise EOFError('DevTools closed')
        self.buffer += chunk

    def take(self, n, deadline):
        while len(self.buffer) < n:
            self.fill(deadline)
        data = bytes(self.buffer[:n]); del self.buffer[:n]
        return data

    def send(self, payload):
        size = len(payload)
        if size < 126:
            header = bytes([0x81, 128 | size])
        elif size < 65536:
            header = bytes([0x81, 254]) + struct.pack('>H', size)
        else:
            header = bytes([0x81, 255]) + struct.pack('>Q', size)
        mask = os.urandom(4)
        self.socket.sendall(header + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))

    def frame_ready(self):
        # True when one whole frame is already buffered.
        b = self.buffer
        if len(b) < 2: return False
        n, off = b[1] & 127, 2
        if n == 126:
            if len(b) < 4: return False
            n, off = struct.unpack('>H', b[2:4])[0], 4
        elif n == 127:
            if len(b) < 10: return False
            n, off = struct.unpack('>Q', b[2:10])[0], 10
        return len(b) >= off + n

    def recv(self, timeout=None):
        deadline = time.monotonic() + (timeout if timeout is not None else 3600)
        parts = []
        while True:
            # Wait for one whole buffered frame, so a timeout never splits one.
            while not self.frame_ready():
                self.fill(deadline if not parts else time.monotonic() + 30)
            b0, b1 = self.take(2, deadline)
            n = b1 & 127
            if n == 126: n = struct.unpack('>H', self.take(2, deadline))[0]
            elif n == 127: n = struct.unpack('>Q', self.take(8, deadline))[0]
            parts.append(self.take(n, deadline))
            if b0 & 0x80:
                return json.loads(b''.join(parts))

    def call(self, method, **params):
        self.seq += 1
        self.send(json.dumps(dict(id=self.seq, method=method, params=params)).encode())
        while True:
            m = self.recv(30)
            if m.get('id') == self.seq:
                if 'error' in m: raise RuntimeError(m['error'])
                return m['result']
            if 'method' in m:
                self.events.append(m)

    def pump(self, seconds):
        end = time.monotonic() + seconds
        while (left := end - time.monotonic()) > 0:
            try:
                m = self.recv(left)
            except TimeoutError:
                break
            if 'method' in m:
                self.events.append(m)


SAMPLE = r"""(() => {
  const v = document.querySelector('video');
  const err = document.querySelector('.ytp-error, .ytp-error-content-wrap-reason');
  const r = {t: performance.now(), url: location.href.slice(0, 120),
             overlay: err ? err.innerText.slice(0, 200) : null};
  if (!v) return r;
  const q = v.getVideoPlaybackQuality ? v.getVideoPlaybackQuality() : {};
  r.ct = v.currentTime; r.paused = v.paused; r.ended = v.ended; r.rs = v.readyState; r.ns = v.networkState;
  r.w = v.videoWidth; r.h = v.videoHeight; r.rate = v.playbackRate;
  r.err = v.error ? {code: v.error.code, msg: v.error.message} : null;
  r.dropped = q.droppedVideoFrames; r.total = q.totalVideoFrames;
  r.buf = v.buffered.length ? [v.buffered.start(0), v.buffered.end(v.buffered.length - 1)] : null;
  try { const p = document.querySelector('#movie_player');
        if (p && p.getStatsForNerds) { const s = p.getStatsForNerds();
          r.nerds = {codecs: s.codecs, res: s.resolution, dropped: s.dropped_frames,
                     buffer: s.buffer_health_seconds, conn: s.bandwidth_kbps}; } } catch (e) {}
  return r;
})()"""

CONSENT = r"""(() => {
  const b = [...document.querySelectorAll('button')].find(x => /reject all/i.test(x.innerText || x.ariaLabel || ''));
  if (b) { b.click(); return true; } return false;
})()"""

PLAY = r"""(() => { const v = document.querySelector('video'); if (v && v.paused) { v.play().catch(()=>{}); return 'play'; }
  return v ? 'playing' : 'none'; })()"""


def main():
    work, wrapper, url = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
    secs = float(sys.argv[4]) if len(sys.argv) > 4 else 60
    extra = sys.argv[5:]
    work.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, BROOK_CHROMIUM_PROFILE=str(work / 'profile'))
    log = (work / 'browser.log').open('w')
    proc = subprocess.Popen([wrapper, f'--remote-debugging-port={PORT}', '--autoplay-policy=no-user-gesture-required',
                             '--enable-logging=stderr', '--v=0', *extra, 'about:blank'],
                            stdout=log, stderr=log, env=env)
    result = {'url': url, 'extra': extra, 'samples': [], 'errors': [], 'messages': [], 'props': {}, 'console': []}
    try:
        end = time.monotonic() + 40
        target = None
        while time.monotonic() < end and target is None:
            try:
                tabs = json.load(urllib.request.urlopen(f'http://127.0.0.1:{PORT}/json', timeout=3))
                target = next((t for t in tabs if t.get('type') == 'page'), None)
            except OSError:
                time.sleep(0.5)
        if target is None:
            raise RuntimeError('no DevTools page target')
        dt = DevTools(target['webSocketDebuggerUrl'])
        for domain in ('Media', 'Runtime', 'Log', 'Page'):
            dt.call(f'{domain}.enable')
        dt.call('Page.navigate', url=url)
        t0 = time.monotonic()
        consent_done = False
        while time.monotonic() - t0 < secs:
            dt.pump(2)
            try:
                if not consent_done:
                    consent_done = dt.call('Runtime.evaluate', expression=CONSENT, returnByValue=True)['result'].get('value') or False
                s = dt.call('Runtime.evaluate', expression=SAMPLE, returnByValue=True)['result'].get('value')
                if s and s.get('paused') and s.get('ct', 0) == 0:
                    dt.call('Runtime.evaluate', expression=PLAY, returnByValue=True)
            except (RuntimeError, OSError) as e:
                s = {'eval_error': repr(e)[:200]}
            if s is not None:
                s['wall'] = round(time.monotonic() - t0, 2)
                result['samples'].append(s)
        with (work / 'events.jsonl').open('w') as f:
            for m in dt.events:
                f.write(json.dumps(m) + '\n')
        for m in dt.events:
            meth, p = m['method'], m.get('params', {})
            if meth == 'Media.playerErrorsRaised':
                result['errors'].extend(p.get('errors', []))
            elif meth == 'Media.playerMessagesLogged':
                result['messages'].extend(x for x in p.get('messages', []) if x.get('level') in ('error', 'warning'))
            elif meth == 'Media.playerPropertiesChanged':
                for prop in p.get('properties', []):
                    result['props'][prop['name']] = prop['value'][:200]
            elif meth == 'Media.playerEventsAdded':
                result.setdefault('events', []).extend(e.get('value', '')[:160] for e in p.get('events', []))
            elif meth == 'Runtime.exceptionThrown':
                result['console'].append(p.get('exceptionDetails', {}).get('text', '')[:200])
            elif meth == 'Log.entryAdded' and p.get('entry', {}).get('level') == 'error':
                result['console'].append(p['entry'].get('text', '')[:200])
        result['events'] = result.get('events', [])[-40:]
        result['messages'] = result['messages'][-40:]
        result['console'] = result['console'][-20:]
        try:
            browser = json.load(urllib.request.urlopen(f'http://127.0.0.1:{PORT}/json/version', timeout=3))
            DevTools(browser['webSocketDebuggerUrl']).call('Browser.close')
        except Exception:
            pass
    except Exception as e:
        result['error'] = repr(e)[:400]
    finally:
        try:
            proc.wait(timeout=20)
        except subprocess.TimeoutExpired:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill(); proc.wait()
        result['exit'] = proc.returncode
    (work / 'result.json').write_text(json.dumps(result, indent=1))
    print('MEDIA_PROBE_RESULT ' + json.dumps(result), flush=True)


if __name__ == '__main__':
    main()
