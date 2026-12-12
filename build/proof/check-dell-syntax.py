import concurrent.futures
import json
import pathlib
import shlex
import subprocess
import sys

root = pathlib.Path.cwd()
base = root
build = root / 'build/dell-unified-kernel'
commands = json.loads((build / 'compile_commands.json').read_text())
files = {pathlib.Path(entry['file']).name: entry for entry in commands}
changed = ('procfs_vfs', 'process', 'device_discovery', 'syscall_drm', 'profiler', 'flight_recorder', 'flight_recorder_runtime',
           'kernel', 'syscall_process', 'syscall_exec', 'input', 'keyboard', 'shell', 'ksymtab',
           'xhci_mod', 'core_dump', 'core_autodump', 'net', 'scheduler')

def check(name):
    substitute = name in ('flight_recorder', 'flight_recorder_runtime')
    if name == 'xhci_mod':
        lines = subprocess.check_output(['ninja', '-t', 'commands', 'drivers/xhci_xhci_mod.o'],
                                        cwd=build, text=True).splitlines()
        try:
            command = next(part for line in reversed(lines) for part in line.split(' && ')
                           if '/bin/clang++ ' in part and 'src/drivers/xhci/xhci_mod.cpp' in part)
        except StopIteration:
            return name, 1, 'missing exact xHCI command'
    else:
        entry = files.get(('profiler' if substitute else name)+'.cpp')
        if not entry:
            return name, 1, 'missing prior compiler command'
        command = entry['command']
    args = shlex.split(command)
    kept = []
    i = 0
    while i < len(args):
        arg = args[i]
        i += 1
        if arg in ('-o','-MT','-MF','-MQ'):
            i += 1
            continue
        if arg in ('-MD','-MMD','-c'):
            continue
        if str(base/'src') in arg:
            arg = arg.replace(str(base/'src'), str(root/'src'), 1)
            if substitute and arg.endswith('/profiler.cpp'):
                arg = arg.removesuffix('profiler.cpp')+name+'.cpp'
        kept.append(arg)
    ran = subprocess.run(kept+['-fsyntax-only'],cwd=build,text=True,capture_output=True)
    return name, ran.returncode, ran.stderr

failed = 0
with concurrent.futures.ThreadPoolExecutor(max_workers=4) as group:
    for name, rc, err in group.map(check, changed):
        print(name, 'PASS' if not rc else 'FAIL', err, flush=True)
        failed |= rc
sys.exit(bool(failed))
