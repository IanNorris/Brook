#!/usr/bin/env python3
"""QEMU guest test for inotify and NETLINK_ROUTE, plus headless Chromium.

Runs against an already booted, bridge-enabled full desktop QEMU guest (for
example a scripts/run-qemu.sh --bridge launch with a Chromium profile on
/nix and the user home on /data, BROOK_NET_RESTRICT=0). Never targets
physical machines. Inside nix-shell:

  BROOK_VM_REGISTRY=... scripts/test_inotify_netlink_qemu.py --session ID --output DIR

Builds src/tests/test_inotify_netlink_guest (static musl), serves it over a
loopback HTTP server the guest reaches through QEMU user networking
(10.0.2.2), and runs:
  - inotify on /data (ext2), /tmp, /dev/shm (tmpfs) as uid 1000 and on the
    root filesystem's /etc as root (FAT in QEMU images);
  - the bind-mount suite in a private mount namespace (uid 1000 through a
    user namespace, and root);
  - the NETLINK_ROUTE suite (groups, link/address/route dumps);
  - headless Chromium --dump-dom with a NetLog, reporting wall time, the
    DNS configuration it loaded and whether its built-in resolver ran.
Writes DIR/result.json. Exit status 0 only when every section passes.
"""
import argparse, http.server, json, os, subprocess, sys, threading, time, uuid
from pathlib import Path

root = Path(__file__).resolve().parents[1]

CHROMIUM = r'''#!/nix/profile/bin/bash
export HOME=/data/home XDG_CACHE_HOME=/data/home/.cache XDG_CONFIG_HOME=/data/home/.config
profile=$(mktemp -d /data/home/.cache/inotnl-chromium.XXXXXX)
start=$(date +%s%N)
/nix/profile/bin/chromium --headless=new --user-data-dir="$profile" --no-first-run --disable-gpu \
  --enable-logging=stderr --log-net-log="$profile/netlog.json" --dump-dom "$1" \
  > "$profile/dom.html" 2> "$profile/stderr.log"
status=$?
end=$(date +%s%N)
echo "CHROMIUM exit=$status ms=$(( (end-start)/1000000 )) dom_bytes=$(wc -c < "$profile/dom.html")"
while IFS= read -r line; do
  case "$line" in *inotify*|*NETLINK*|*netlink*|*watch*failed*|*AddressTracker*) echo "STDERR $line";; esac
done < "$profile/stderr.log"
/nix/profile/bin/curl -s -T "$profile/netlog.json" "http://$2/up/$3"
'''


class Bridge:
    def __init__(self, session):
        self.session = session

    def call(self, tool, arguments):
        out = subprocess.run([sys.executable, str(root / 'tools/vm_bridge/server.py'), '--call', tool,
                              '--arguments', json.dumps(dict(arguments, session=self.session))],
                             capture_output=True, text=True, env=dict(os.environ, BROOK_ROOT=str(root)))
        envelope = json.loads(out.stdout)
        if 'content' not in envelope: raise RuntimeError(envelope)
        return json.loads(envelope['content'][0]['text'])

    def run(self, argv, uid=None, timeout=600):
        request = {'request_id': uuid.uuid4().hex, 'argv': argv, 'wait_s': 20}
        if uid is not None: request['uid'] = uid
        job = self.call('vm_guest_run', request)
        if 'operation_id' not in job: raise RuntimeError(job)
        text, offset, deadline = '', 0, time.monotonic() + timeout
        while True:
            out = job.get('stdout') or {}
            text += out.get('text', '')
            offset = out.get('next_offset', offset)
            if job.get('state') == 'completed': break
            if time.monotonic() > deadline: raise TimeoutError(' '.join(argv))
            job = self.call('vm_job', {'operation_id': job['operation_id'], 'stdout_offset': offset, 'wait_s': 20})
        return (job.get('exit') or {}).get('code'), text


def serve(directory, port):
    class Handler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a, **k): super().__init__(*a, directory=str(directory), **k)
        def log_message(self, *a): pass
        def do_PUT(self):
            length = int(self.headers.get('Content-Length', 0))
            (directory / Path(self.path).name).write_bytes(self.rfile.read(length))
            self.send_response(201); self.end_headers()
    server = http.server.ThreadingHTTPServer(('127.0.0.1', port), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def netlog_summary(path):
    log = json.loads(path.read_text())
    names = {v: k for k, v in log['constants']['logEventTypes'].items()}
    base = int(log['events'][0]['time'])
    summary = {'dns_config': None, 'dns_task': False, 'system_task': False, 'first_resolution_ms': None}
    for event in log['events']:
        name = names.get(event['type'], '')
        if name == 'DNS_CONFIG_CHANGED' and summary['dns_config'] is None:
            params = event.get('params', {})
            summary['dns_config'] = {'nameservers': len(params.get('nameservers', [])), 'hosts': params.get('num_hosts'),
                                     'at_ms': int(event['time']) - base}
        summary['dns_task'] |= name == 'HOST_RESOLVER_DNS_TASK'
        summary['system_task'] |= name == 'HOST_RESOLVER_SYSTEM_TASK'
        if name == 'HOST_RESOLVER_MANAGER_JOB' and event.get('phase') == 2 and summary['first_resolution_ms'] is None:
            summary['first_resolution_ms'] = int(event['time']) - base
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--session', required=True)
    parser.add_argument('--output', type=Path, required=True, help='New directory for the probe and results')
    parser.add_argument('--port', type=int, default=9150, help='Loopback HTTP port the guest reaches as 10.0.2.2')
    parser.add_argument('--url', default='https://example.com')
    parser.add_argument('--skip-chromium', action='store_true')
    args = parser.parse_args()
    out = args.output.resolve(); out.mkdir(parents=True, exist_ok=False)
    subprocess.run([os.environ['MUSL_CC'], '-static', '-Wall', '-Wextra', '-Werror', '-O2',
                    str(root / 'src/tests/test_inotify_netlink_guest/main.c'), '-o', str(out / 'INOTNL.ELF')], check=True)
    (out / 'chromium-dns.sh').write_text(CHROMIUM)
    server = serve(out, args.port)
    host = '10.0.2.2:%d' % args.port
    bridge = Bridge(args.session)
    results, ok = {}, True

    def section(name, argv, uid=None, expect='INOTNL netlink OK'):
        nonlocal ok
        code, text = bridge.run(argv, uid)
        lines = text.splitlines()
        passed = code == 0 and any(l.startswith(expect) for l in lines) and not any(' FAIL ' in l for l in lines)
        results[name] = {'exit': code, 'pass': passed, 'lines': [l for l in text.splitlines() if 'step' not in l][-30:]}
        ok &= passed
        print('INOTNL_QEMU %s %s' % (name, 'PASS' if passed else 'FAIL'), flush=True)
        return text

    for name in ('INOTNL.ELF', 'chromium-dns.sh'):
        code, _ = bridge.run(['/nix/profile/bin/curl', '-sS', '-o', '/data/home/' + name, 'http://%s/%s' % (host, name)])
        if code: raise RuntimeError('guest download of %s failed (%s)' % (name, code))
    bridge.run(['/nix/profile/bin/chmod', '755', '/data/home/INOTNL.ELF'])
    tag = uuid.uuid4().hex[:8]  # fresh directories: earlier runs may have left root-owned ones
    _, mounts = bridge.run(['/nix/profile/bin/cat', '/proc/mounts'])
    etc = 'fat:/etc/inotnl-' + tag if any(l.split()[1:3] == ['/', 'fatfs'] for l in mounts.splitlines() if len(l.split()) > 2) else '/etc/inotnl-' + tag
    probe = '/data/home/INOTNL.ELF'
    section('inotify-user', [probe, 'inotify'] + [d + tag for d in ('/data/home/inotnl-', '/tmp/inotnl-', '/dev/shm/inotnl-')], expect='INOTNL inotify OK')
    section('inotify-root', [probe, 'inotify', etc, '/data/inotnl-' + tag], uid=0, expect='INOTNL inotify OK')
    section('bind-user', [probe, 'bind', '/data/home/inotnl-src-' + tag, '/data/home/inotnl-bind-' + tag], expect='INOTNL bind OK')
    section('bind-root', [probe, 'bind', '/data/inotnl-src-' + tag, '/data/inotnl-bind-' + tag], uid=0, expect='INOTNL bind OK')
    section('netlink', [probe, 'netlink'])
    if not args.skip_chromium:
        name = 'netlog-%s.json' % uuid.uuid4().hex[:8]
        code, text = bridge.run(['/nix/profile/bin/bash', '/data/home/chromium-dns.sh', args.url, host, name])
        line = next((l for l in text.splitlines() if l.startswith('CHROMIUM ')), '')
        fields = dict(f.split('=', 1) for f in line.split()[1:] if '=' in f)
        summary = netlog_summary(out / name) if (out / name).exists() else {}
        config = summary.get('dns_config') or {}
        passed = (fields.get('exit') == '0' and int(fields.get('dom_bytes', 0)) > 0 and config.get('nameservers', 0) > 0 and
                  summary.get('dns_task') and not any(l.startswith('STDERR') for l in text.splitlines()))
        results['chromium'] = {'pass': bool(passed), 'run': fields, 'netlog': summary,
                               'stderr': [l for l in text.splitlines() if l.startswith('STDERR')]}
        ok &= bool(passed)
        print('INOTNL_QEMU chromium %s %s' % ('PASS' if passed else 'FAIL', json.dumps(results['chromium'])), flush=True)
    server.shutdown()
    (out / 'result.json').write_text(json.dumps({'pass': ok, 'sections': results}, indent=2) + '\n')
    print('INOTNL_QEMU', 'PASS' if ok else 'FAIL', flush=True)
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
