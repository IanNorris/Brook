#!/usr/bin/env python3
"""Host test for the Dell Steam launcher's ownership and cleanup.

Headless: a private Xvfb display and private PulseAudio, never the host
desktop. A fake Steam tree stands in for SteamRT: its "client" maps a window
with WM_CLASS steam, checks the launcher's Pulse server with pactl, and starts
a descendant in its own session that ignores SIGTERM.

    nix-shell -p xvfb pulseaudio --run 'python3 scripts/test_brook_steam_launcher.py'

Skips (exit 0) if Xvfb, pulseaudio or pactl is missing.
"""
import importlib.util
import json
import os
from pathlib import Path
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import textwrap
import time
import unittest
from unittest import mock

LAUNCHER = Path(__file__).resolve().parent / 'workloads/brook_steam_launcher.py'
PACKAGER = Path(__file__).resolve().parent / 'package_steam_launcher.py'
spec = importlib.util.spec_from_file_location('brook_steam_launcher', LAUNCHER)
steam = importlib.util.module_from_spec(spec)
spec.loader.exec_module(steam)
# The Dell's /nix/profile/bin/python3 is python3-minimal, without _ctypes.
NO_CTYPES = ("import runpy, sys; sys.modules['ctypes'] = None; path = sys.argv[1]; "
             "sys.argv = sys.argv[1:]; runpy.run_path(path, run_name='__main__')")

FAKE_BWRAP = '''#!{python}
import os, sys
import json
open({record!r} + '/bwrap.json', 'w').write(json.dumps(sys.argv[1:]))
rest = sys.argv[sys.argv.index('--') + 1:]
rest[0] = sys.executable if rest[0] == '/nix/profile/bin/python3' else rest[0]
os.execv(rest[0], rest)
'''

FAKE_HELPER = '''#!{python}
import argparse, os, subprocess, sys
parser = argparse.ArgumentParser()
parser.add_argument('--client'); parser.add_argument('--display'); parser.add_argument('--pulse-server')
args, _ = parser.parse_known_args()
open({record!r} + '/helper.json', 'w').write(__import__('json').dumps(dict(
    argv=sys.argv, display=args.display, pulse=args.pulse_server, outer_pulse=os.environ.get('PULSE_SERVER'),
    software=os.environ.get('LIBGL_ALWAYS_SOFTWARE'), ui_scale=os.environ.get('STEAM_FORCE_DESKTOPUI_SCALING'),
    wow64=os.environ.get('PROTON_USE_WOW64'))))
env = dict(os.environ, DISPLAY=args.display)
steam = args.client + '/steamrt64/steam'
sys.exit(subprocess.call([steam, {fake_steam!r}], executable=sys.executable, env=env))
'''

FAKE_STEAM = '''
import os, signal, socket, struct, subprocess, sys, time
sys.path.insert(0, {launcher_dir!r})
from brook_steam_launcher import XConnection
record, mode = {record!r}, {mode!r}
signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))  # Steam: normal shutdown
x = XConnection(os.environ['DISPLAY'])
def send(opcode, detail, body):
    body += b'\\0' * (-len(body) % 4)
    x.sock.sendall(struct.pack('<BBH', opcode, detail, 1 + len(body) // 4) + body)
def sync():
    x.request(43, 0)  # GetInputFocus round trip
wid = x.resource_base | 1
send(1, 0, struct.pack('<IIhhHHHHII', wid, x.root, 10, 10, 200, 100, 0, 1, 0, 0))
cls = b'steam\\0Steam\\0'
send(18, 0, struct.pack('<IIIB3xI', wid, 67, 31, 8, len(cls)) + cls)
send(8, 0, struct.pack('<I', wid)); sync()
pactl = subprocess.run(['pactl', 'info'], capture_output=True, text=True)
open(record + '/pactl.txt', 'w').write(pactl.stdout + pactl.stderr)
open(record + '/proton-env.txt', 'w').write(subprocess.check_output(
    [{python!r}, '-c', 'import os; print(os.environ.get("PROTON_USE_WOW64", ""))'], text=True))
stubborn = subprocess.Popen([{python!r}, '-c',
    'import os,signal,time; os.setsid(); signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(600)'])
open(record + '/stubborn.pid', 'w').write(str(stubborn.pid))
if mode == 'tray':
    time.sleep(3)
    send(10, 0, struct.pack('<I', wid)); sync()  # close to "tray": no window, still running
while True:
    time.sleep(1)
'''


def alive(pid):
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    try:
        with open(f'/proc/{pid}/status') as status:
            return not any(line.startswith('State:') and 'Z' in line for line in status)
    except OSError:
        return False


class AudioSelectionTest(unittest.TestCase):
    def test_selection_and_restart(self):
        desktop = f'unix:/tmp/brook-{os.geteuid()}/pulse/native'
        with mock.patch.dict(os.environ, {}, clear=True), mock.patch.object(steam, 'socket_accepts') as accepts:
            self.assertEqual(steam.Steam(steam.parse_arguments([])).pulse_server, desktop)
            os.environ['PULSE_SERVER'] = 'unix:/run/pressure-vessel/pulse/native'
            accepts.return_value = False
            self.assertEqual(steam.Steam(steam.parse_arguments([])).pulse_server, desktop)
            os.environ['PULSE_SERVER'] = 'unix:/tmp/missing-session/native'
            self.assertEqual(steam.Steam(steam.parse_arguments([])).pulse_server, desktop)
            accepts.return_value = True
            os.environ['PULSE_SERVER'] = 'unix:/run/user/1000/brook-steam-pulse-133/native'
            self.assertEqual(steam.Steam(steam.parse_arguments([])).pulse_server, desktop)
            os.environ['PULSE_SERVER'] = 'unix:/run/user/1000/pulse/native'
            current = steam.Steam(steam.parse_arguments([]))
            self.assertEqual(current.pulse_server, os.environ['PULSE_SERVER'])
            explicit = steam.Steam(steam.parse_arguments(['--pulse-server', 'unix:/tmp/test-native']))
            self.assertEqual(explicit.pulse_server, 'unix:/tmp/test-native')
            silent = steam.Steam(steam.parse_arguments(['--no-pulse']))
            self.assertTrue(silent.pulse_server.endswith('/pulse/disabled'))
            with tempfile.TemporaryDirectory() as tmp, mock.patch.object(steam, 'BROOK', Path(tmp)), \
                    mock.patch.object(Path, 'is_socket', return_value=True):
                current.display = ':0'
                os.environ['PULSE_CLIENTCONFIG'] = '/run/pressure-vessel/pulse/config'
                env, _ = current.environment()
                self.assertEqual(env['PULSE_CLIENTCONFIG'], '/etc/pulse/client.conf')
                self.assertEqual(env['PULSE_SERVER'], current.pulse_server)
                profile = Path(tmp) / 'client.conf'
                profile.write_text('autospawn = no\n')
                os.environ['PULSE_CLIENTCONFIG'] = str(profile)
                self.assertEqual(current.environment()[0]['PULSE_CLIENTCONFIG'], str(profile))
                argv = current.command({})
                bind = argv.index('--ro-bind-try')
                self.assertEqual(argv[bind + 1:bind + 3], ['/run/user/1000/pulse/native'] * 2)
                self.assertEqual(argv[argv.index('--pulse-server') + 1], current.pulse_server)
                self.assertIn('autospawn = no', (Path(tmp) / 'steam-private-etc/pulse/client.conf').read_text())

    def test_client_container_keeps_imported_socket_and_config(self):
        # Feed the real helper a tiny SteamRT layout. Replay its inner shell
        # with the address and client config that PV supplies after import.
        spec = importlib.util.spec_from_file_location('client_check', LAUNCHER.with_name('steam_client_check.py'))
        helper = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(helper)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            client = root / 'client'
            runtime = client / 'steamrt64/pv-runtime/steam-runtime-steamrt'
            (runtime / 'steamrt3c_platform_test/files').mkdir(parents=True)
            for tool in ('bin/steam-runtime-supervisor', 'libexec/steam-runtime-tools-0/srt-client-container'):
                path = runtime / 'pressure-vessel' / tool
                path.parent.mkdir(parents=True)
                path.touch()
            desktop = 'unix:/tmp/brook-1000/pulse/native'
            argv = ['check', '--client', str(client), '--log-dir', str(root), '--pulse-server', desktop]
            outer = {'XDG_RUNTIME_DIR': '/run/user/1000', 'PULSE_CLIENTCONFIG': '/etc/pulse/client.conf'}
            with mock.patch.object(sys, 'argv', argv), mock.patch.dict(os.environ, outer), \
                    mock.patch.object(Path, 'resolve', lambda path, **kw: path.absolute()), \
                    mock.patch.object(subprocess, 'run', return_value=subprocess.CompletedProcess([], 0)) as run, \
                    mock.patch('builtins.print'):
                self.assertEqual(helper.main(), 0)
            env = run.call_args.kwargs['env']
            self.assertEqual(env['PULSE_SERVER'], desktop)
            self.assertEqual(env['XDG_RUNTIME_DIR'], outer['XDG_RUNTIME_DIR'])
            command = run.call_args.args[0]
            inside = command[command.index('--') + 1:command.index(str(runtime / 'pressure-vessel/bin/steam-runtime-supervisor'))]
            inside += ['/bin/sh', '-c', 'echo "$PULSE_SERVER $PULSE_CLIENTCONFIG"']
            mapped = 'unix:/run/pressure-vessel/pulse/native'
            config = '/run/pressure-vessel/pulse/config'
            self.assertEqual(subprocess.check_output(inside, env=dict(PULSE_SERVER=mapped, PULSE_CLIENTCONFIG=config),
                                                     text=True).strip(), f'{mapped} {config}')
            self.assertEqual(subprocess.check_output(inside, env={}, text=True).strip(), outer['PULSE_CLIENTCONFIG'])


@unittest.skipUnless(all(shutil.which(t) for t in ('Xvfb', 'pulseaudio', 'pactl')), 'needs Xvfb, pulseaudio, pactl')
class LauncherTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.number = next(n for n in range(87, 120) if not os.path.exists(f'/tmp/.X11-unix/X{n}'))
        cls.display = f':{cls.number}'
        cls.xvfb = subprocess.Popen(['Xvfb', cls.display, '-nolisten', 'tcp', '-screen', '0', '640x480x24'],
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        deadline = time.monotonic() + 10
        while not os.path.exists(f'/tmp/.X11-unix/X{cls.number}'):
            assert time.monotonic() < deadline and cls.xvfb.poll() is None, 'Xvfb did not start'
            time.sleep(0.1)
        time.sleep(0.3)

    @classmethod
    def tearDownClass(cls):
        cls.xvfb.terminate()
        cls.xvfb.wait(5)

    def setUp(self):
        self.root = Path(tempfile.mkdtemp(prefix='brook-steam-test-'))
        self.addCleanup(shutil.rmtree, self.root, True)
        home = self.root / 'home'
        client = home / 'steam-20261022/client'
        bwrap = client / 'steamrt64/pv-runtime/steam-runtime-steamrt/pressure-vessel/libexec/steam-runtime-tools-0/srt-bwrap'
        provider = home / '.local/share/brook/steam-provider-20261103'
        for directory in (bwrap.parent, provider, self.root / 'record', self.root / 'run'):
            directory.mkdir(parents=True)
        self.record = self.root / 'record'
        bwrap.write_text(FAKE_BWRAP.format(python=sys.executable, record=str(self.record)))
        (client / 'steamrt64/steam').write_text('#!/bin/false\n')
        (provider / 'ld-linux-x86-64.so.2').write_text('')
        (provider / 'ld.so.cache').write_text('')
        (self.root / 'resolv.conf').write_text('')
        for path in (bwrap, client / 'steamrt64/steam', provider / 'ld-linux-x86-64.so.2'):
            path.chmod(0o755)
        self.env = dict(
            {k: v for k, v in os.environ.items() if k not in ('DISPLAY', 'WAYLAND_DISPLAY', 'PULSE_SERVER', 'DBUS_SESSION_BUS_ADDRESS')},
            BROOK_STEAM_USER_HOME=str(home), BROOK_STEAM_RESOLV=str(self.root / 'resolv.conf'),
            XDG_RUNTIME_DIR=str(self.root / 'run'), DISPLAY=self.display)
        self.home = home

    def helper(self, mode):
        steam = self.root / 'fake_steam.py'
        # sys.executable inside the fake client is its argv[0] (".../steamrt64/steam").
        steam.write_text(FAKE_STEAM.format(launcher_dir=str(LAUNCHER.parent), record=str(self.record), mode=mode,
                                           python=sys.executable))
        helper = self.root / 'helper.py'
        helper.write_text(FAKE_HELPER.format(python=sys.executable, record=str(self.record), fake_steam=str(steam)))
        helper.chmod(0o755)
        self.env['BROOK_STEAM_HELPER'] = str(helper)

    def command(self, args, no_ctypes=False):
        return [sys.executable, *(['-c', NO_CTYPES] if no_ctypes else []), str(LAUNCHER), *args]

    def launch(self, *args, no_ctypes=False, private=True):
        if private:
            args = ('--private-pulse', *args)
        return subprocess.Popen(self.command(args, no_ctypes), env=self.env,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

    def log(self):
        path = self.home / '.local/share/brook/steam-launcher.log'
        return path.read_text() if path.exists() else ''

    def wait_log(self, text, seconds):
        deadline = time.monotonic() + seconds
        while text not in self.log():
            self.assertLess(time.monotonic(), deadline, f'{text!r} not logged:\n{self.log()[-3000:]}')
            time.sleep(0.2)

    def assert_clean(self, launcher):
        stubborn = int((self.record / 'stubborn.pid').read_text())
        self.assertFalse(alive(stubborn), 'SIGTERM-ignoring descendant survived')
        self.assertEqual(list((self.root / 'run').iterdir()), [], 'Pulse runtime directory left behind')
        self.assertFalse((self.home / '.local/share/brook/steam-launcher.pid').exists())
        state = json.loads((self.home / '.local/share/brook/steam-launcher-state.json').read_text())
        self.assertEqual(state['state'], 'stopped')
        self.assertEqual(state['leftovers'], [])
        self.assertIn('Server Name: pulseaudio', (self.record / 'pactl.txt').read_text())
        helper = json.loads((self.record / 'helper.json').read_text())
        self.assertEqual(helper['display'], self.display)
        self.assertEqual(helper['wow64'], '1')
        self.assertEqual((self.record / 'proton-env.txt').read_text().strip(), '1')
        self.assertTrue(helper['pulse'].startswith('unix:' + str(self.root / 'run')))
        self.assertEqual(helper['outer_pulse'], helper['pulse'])
        self.assertIsNone(helper['software'])  # rootless GPU mode: no forced llvmpipe
        self.assertEqual(helper['ui_scale'], self.env.get('BROOK_STEAM_UI_SCALE'))

    def test_check_reports_display(self):
        self.helper('stay')
        result = subprocess.run([sys.executable, str(LAUNCHER), '--check', '--allow-no-glx'],
                                env=self.env, capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)
        report = json.loads(result.stdout[:result.stdout.rindex('}') + 1])
        self.assertEqual(report['display']['display'], self.display)
        self.assertIn('GLX', report['display']['extensions'])

    def test_missing_server_does_not_abort_or_spawn(self):
        self.helper('stay')
        helper = Path(self.env['BROOK_STEAM_HELPER'])
        server = f'unix:{self.root}/missing/native'
        helper.write_text(f'import os, sys\nassert os.environ["PULSE_SERVER"] == {server!r}\n'
                          'assert sys.argv[sys.argv.index("--pulse-server")+1] == os.environ["PULSE_SERVER"]\n')
        self.env['BROOK_STEAM_PULSEAUDIO'] = '/missing'
        launcher = self.launch('--pulse-server', server, private=False)
        launcher.communicate(timeout=20)
        self.assertEqual(launcher.returncode, 0, self.log()[-2000:])
        self.assertIn('PulseAudio unavailable', self.log())
        self.assertEqual(list((self.root / 'run').iterdir()), [])

    def test_session_is_reused_after_steam_restart(self):
        self.helper('tray')
        runtime = self.root / 'session'
        runtime.mkdir(mode=0o700)
        endpoint = runtime / 'native'
        session = subprocess.Popen(['pulseaudio', '-n', '--daemonize=no', '--exit-idle-time=-1',
                                    '--use-pid-file=no', '--log-target=stderr',
                                    '-L', f'module-native-protocol-unix socket={endpoint} auth-anonymous=1',
                                    '-L', 'module-null-sink sink_name=fixture_output'],
                                   env=dict(self.env, HOME=str(self.home), XDG_RUNTIME_DIR=str(runtime)),
                                   stderr=subprocess.DEVNULL)
        self.addCleanup(steam.stop_popen, session)
        deadline = time.monotonic() + 10
        while not steam.socket_accepts(endpoint):
            self.assertIsNone(session.poll())
            self.assertLess(time.monotonic(), deadline)
            time.sleep(0.1)
        self.env.update(PULSE_SERVER=f'unix:{endpoint}', BROOK_STEAM_PULSEAUDIO='/missing')
        for _ in range(2):
            launcher = self.launch('--windowless-grace', '1', private=False)
            launcher.communicate(timeout=40)
            self.assertEqual(launcher.returncode, 0, self.log()[-2000:])
            helper = json.loads((self.record / 'helper.json').read_text())
            self.assertEqual(helper['pulse'], self.env['PULSE_SERVER'])
            self.assertEqual(helper['outer_pulse'], helper['pulse'])
            self.assertEqual(self.binds()['/tmp'], '/tmp')
            self.assertIn('Default Sink: fixture_output', (self.record / 'pactl.txt').read_text())
            self.assertIsNone(session.poll())
            self.assertEqual(list((self.root / 'run').iterdir()), [])
        self.assertNotIn('pulse ready', self.log())

    def binds(self):
        argv = json.loads((self.record / 'bwrap.json').read_text())
        return {argv[i + 2]: argv[i + 1] for i, a in enumerate(argv) if a == '--bind'}

    def test_machine_id_and_etc(self):
        self.helper('tray')
        self.env['BROOK_STEAM_HOST_MACHINE_ID'] = ''  # no host ID: create a private one
        ids = []
        for _ in range(2):
            launcher = self.launch('--windowless-grace', '2', '--startup-timeout', '60')
            launcher.communicate(timeout=60)
            self.assertEqual(launcher.returncode, 0, self.log()[-3000:])
            binds = self.binds()
            self.assertEqual(binds['/etc/machine-id'], binds['/var/lib/dbus/machine-id'])
            ids.append(Path(binds['/etc/machine-id']).read_text())
            for name in ('hosts', 'nsswitch.conf', 'os-release', 'passwd', 'group', 'resolv.conf'):
                self.assertTrue(Path(binds['/etc/' + name]).is_file(), name)
        self.assertRegex(ids[0], r'^[0-9a-f]{32}\n$')
        self.assertEqual(ids[0], ids[1])  # created once, never regenerated
        self.assertIn('"machine_id": "private"', self.log())
        placeholder = self.root / 'placeholder-id'
        placeholder.write_text('0123456789abcdef0123456789abcdef\n')
        host = self.root / 'host-id'
        host.write_text('a' * 32 + '\n')
        self.env['BROOK_STEAM_HOST_MACHINE_ID'] = f'{placeholder}:{host}'
        launcher = self.launch('--windowless-grace', '2', '--startup-timeout', '60')
        launcher.communicate(timeout=60)
        self.assertEqual(self.binds()['/etc/machine-id'], str(host))  # placeholder skipped

    def test_check_without_ctypes(self):
        self.helper('stay')
        self.env['BROOK_STEAM_FULL_PYTHON'] = 'none'
        result = subprocess.run(self.command(['--probe', '--allow-no-glx'], no_ctypes=True),
                                env=self.env, capture_output=True, text=True, timeout=30)
        report = json.loads(result.stdout[:result.stdout.rindex('}') + 1])
        self.assertEqual(report['display']['display'], self.display)
        self.assertIn('ctypes', report['glx_probe']['error'])
        self.assertEqual(result.returncode, 1)  # the probe cannot run, everything else works

    def test_reexec_under_full_python(self):
        self.helper('tray')
        self.env['BROOK_STEAM_FULL_PYTHON'] = sys.executable
        launcher = self.launch('--windowless-grace', '3', '--startup-timeout', '60', no_ctypes=True)
        launcher.communicate(timeout=60)
        self.assertEqual(launcher.returncode, 0, self.log()[-3000:])
        self.assertIn('"subreaper": true', self.log())
        self.assert_clean(launcher)

    def test_windowless_without_subreaper(self):
        self.helper('tray')
        self.env['BROOK_STEAM_FULL_PYTHON'] = 'none'
        launcher = self.launch('--windowless-grace', '3', '--startup-timeout', '60', no_ctypes=True)
        launcher.communicate(timeout=60)
        self.assertEqual(launcher.returncode, 0, self.log()[-3000:])
        self.assertIn('no child subreaper', self.log())
        self.assert_clean(launcher)  # the orphaned SIGTERM-ignoring descendant was still killed

    def test_windowless_steam_is_ended(self):
        self.helper('tray')
        self.env['BROOK_STEAM_UI_SCALE'] = '2'  # the fake client records STEAM_FORCE_DESKTOPUI_SCALING
        started = time.monotonic()
        launcher = self.launch('--windowless-grace', '3', '--startup-timeout', '60')
        out, err = launcher.communicate(timeout=60)
        self.assertEqual(launcher.returncode, 0, err + self.log()[-3000:])
        self.assertIn('first steam window', self.log())
        self.assertIn('no Steam window for 3 s', self.log())
        self.assert_clean(launcher)
        self.assertIn('killing leftover client processes', self.log())
        self.assertLess(time.monotonic() - started, 40)

    def test_sigterm_and_single_instance(self):
        self.helper('stay')
        launcher = self.launch('--windowless-grace', '3')
        self.addCleanup(lambda: launcher.poll() is None and launcher.kill())
        self.wait_log('first steam window', 30)
        second = self.launch()
        second.communicate(timeout=20)
        self.assertEqual(second.returncode, 0)
        self.assertIn('already running', self.log())
        time.sleep(4)  # the window stays: no windowless shutdown
        self.assertIsNone(launcher.poll())
        stopped = time.monotonic()
        launcher.send_signal(signal.SIGTERM)
        launcher.communicate(timeout=40)
        self.assertEqual(launcher.returncode, 0, self.log()[-3000:])
        self.assertLess(time.monotonic() - stopped, 30)
        self.assertIn('signal SIGTERM', self.log())
        self.assert_clean(launcher)



class InstallTest(unittest.TestCase):
    def test_install_and_rollback(self):
        root = Path(tempfile.mkdtemp(prefix='brook-steam-install-'))
        self.addCleanup(shutil.rmtree, root, True)
        subprocess.run([sys.executable, str(PACKAGER), '--output', str(root / 'bundle')], check=True,
                       capture_output=True)
        dest = root / 'dest'
        dest.mkdir()
        (dest / 'brook-steam').write_text('old\n')
        env = dict(os.environ, BROOK_STEAM_INSTALL_DIR=str(dest))
        result = subprocess.run([sys.executable, str(root / 'bundle/install.py')], env=env,
                                capture_output=True, text=True, timeout=60)
        self.assertIn('launcher import ok', result.stdout, result.stdout + result.stderr)
        self.assertEqual((dest / 'brook-steam').read_bytes(), LAUNCHER.read_bytes())
        self.assertEqual(len(list(dest.glob('brook-steam.before-*'))), 1)
        subprocess.run([sys.executable, str(root / 'bundle/install.py'), '--rollback'], env=env, check=True,
                       capture_output=True)
        self.assertEqual((dest / 'brook-steam').read_text(), 'old\n')
        self.assertFalse((dest / 'steam-client-check.py').exists())


if __name__ == '__main__':
    unittest.main()
