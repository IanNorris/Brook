import json
from pathlib import Path
import shlex
import subprocess as sp

root = Path.cwd()
base = root.parent/'dell-unified-9dec'
build = base/'build/dell-unified-kernel'
commands = {Path(row['file']).stem: row['command'] for row in json.loads((build/'compile_commands.json').read_text())}

def check(name, command, generic=True):
    kept = []
    args = iter(shlex.split(command))
    for arg in args:
        if arg in ('-o', '-MT', '-MF', '-MQ'):
            next(args)
        elif arg in ('-MD', '-MMD', '-c') or (not generic and arg == '-DBROOK_GENERIC_INSTALL=1'):
            continue
        else:
            kept.append(arg.replace(str(base/'src'),str(root/'src')))
    print(name, 'generic=', generic, flush=True)
    sp.run([*kept, '-fsyntax-only'], cwd=build, check=True)

for name in ('mouse','input','lastlog','ksymtab','kernel','generic_startup'):
    check(name,commands[name])
    check(name,commands[name],False)
for name in ('xhci','xhci_bootstrap'):
    lines=sp.check_output(['ninja','-t','commands',f'drivers/{name}_xhci_mod.o'],cwd=build,text=True).splitlines()
    check(name,next(part for line in reversed(lines) for part in line.split(' && ')
                    if '/bin/clang++ ' in part and 'src/drivers/xhci/xhci_mod.cpp' in part))
