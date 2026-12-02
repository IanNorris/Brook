#!/usr/bin/env python3
"""Exercise the real maintenance receiver against private preallocated files."""
import argparse,hashlib,json,os,socket,subprocess,sys,time,uuid
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parents[1]/'tools'))
from hardware_update_protocol import record,authenticate,line,upload,promote as promote_client,KERNEL_MAX,LEGACY_KERNEL_MAX,KERNEL_16M_MARKER,INITRD_MAX
p=argparse.ArgumentParser(description=__doc__);p.add_argument('--program',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
a=p.parse_args();out=a.output.resolve();out.mkdir(parents=True,exist_ok=False)
key=uuid.uuid4().hex;boot=uuid.uuid4().hex;tx=uuid.uuid4().hex
(out/'key').write_text(key)
import struct
kernel=bytearray(4096);kernel[:7]=b'\x7fELF\x02\x01\x01'
struct.pack_into('<HHIQQ',kernel,16,2,62,1,0xffffffff80000000,64)
struct.pack_into('<HHH',kernel,52,64,56,1)
struct.pack_into('<IIQQQQQ',kernel,64,1,1,0,0xffffffff80000000,0,len(kernel),len(kernel))
kernel=bytes(kernel);initrd=bytes(510)+b'\x55\xaa'
for slot in 'AB':
    (out/slot).mkdir()
    for name,size,data in [('KERNEL.ELF',LEGACY_KERNEL_MAX,kernel),('INITRD.IMG',INITRD_MAX,initrd)]:
        with (out/slot/name).open('wb') as f:f.write(data);f.truncate(size)
(out/'SELECT0.BIN').write_bytes(record(1,0,kernel,initrd));(out/'SELECT1.BIN').write_bytes(bytes(128))
files=list((out/'A').iterdir())+list((out/'B').iterdir())+[out/'SELECT0.BIN',out/'SELECT1.BIN']
def hashes():
    result={}
    for p in files:
        with p.open('rb') as stream:result[str(p.relative_to(out))]=hashlib.file_digest(stream,'sha256').hexdigest()
    return result
def run_case(name,action,expected,unchanged=True,failure=None,boot_slot=None,extra=()):
    before=hashes()
    with socket.socket() as r:r.bind(('127.0.0.1',0));port=r.getsockname()[1]
    env={**os.environ,'BROOK_UPDATE_TEST_ROOT':str(out),'BROOK_UPDATE_TEST_KEY':str(out/'key'),
        'BROOK_UPDATE_TEST_LOCK':str(out/'lock'),'BROOK_UPDATE_TEST_PORT':str(port)}
    if failure:env['BROOK_UPDATE_TEST_FAILURE']=failure
    if boot_slot is not None:
        (out/'boot-slot').write_bytes(boot_slot)
        env['BROOK_UPDATE_TEST_BOOT_SLOT']=str(out/'boot-slot')
    else:
        env.pop('BROOK_UPDATE_TEST_BOOT_SLOT',None)
    with (out/(name+'.log')).open('w') as log:
        proc=subprocess.Popen([str(a.program.resolve()),boot,tx,*extra],env=env,stdout=log,stderr=subprocess.STDOUT)
        try:
            deadline=time.monotonic()+5
            while 'HWUPDATE_LISTENING' not in (out/(name+'.log')).read_text():
                assert proc.poll() is None,(name,proc.returncode)
                assert time.monotonic()<deadline;time.sleep(.01)
            action(port)
            assert proc.wait(timeout=10)==expected,(name,proc.returncode)
        finally:
            if proc.poll() is None:proc.terminate();proc.wait(timeout=5)
    if unchanged:assert hashes()==before,name+' modified files'
    return {'case':name,'exit':expected,'unchanged':unchanged}
def auth_bad(port):
    with socket.create_connection(('127.0.0.1',port)) as c:
        c.sendall(b'BRUPLOAD'+b'0'*32+boot.encode()+tx.encode());assert line(c)['code']==10
def stale(port):
    with socket.create_connection(('127.0.0.1',port)) as c:
        c.sendall(b'BRUPLOAD'+key.encode()+b'0'*32+tx.encode());assert line(c)['code']==10
def transfer(port,mode):
    with socket.create_connection(('127.0.0.1',port)) as c:
        plan=authenticate(c,key,boot,tx);raw=record(plan['generation'],plan['slot'],kernel,initrd)
        if mode=='oversize':
            import struct,zlib
            raw=bytearray(raw);struct.pack_into('<Q',raw,24,KERNEL_MAX+1);struct.pack_into('<I',raw,124,zlib.crc32(raw[:124]));c.sendall(raw);assert line(c)['code']==16;return
        c.sendall(raw)
        if mode=='interrupted':c.sendall(kernel[:30]);return
        c.sendall(kernel+(bytes(512) if mode=='corrupt' else initrd))
        if mode=='corrupt':assert line(c)['code']==19;return
        assert line(c)['state']=='staged'
        if mode=='staged':return
        c.sendall(b'ACTIVATE');assert line(c)['state']=='activated'
results=[run_case('unauthorized',auth_bad,10),run_case('stale-boot',stale,10)]
for mode,expected in [('oversize',16),('interrupted',18),('corrupt',19),('staged',22)]:
    results.append(run_case(mode,lambda port,m=mode:transfer(port,m),expected))
results.append(run_case('activate',lambda port:transfer(port,'activate'),0,False))
assert (out/'SELECT1.BIN').read_bytes()==record(2,1,kernel,initrd)

# The old preallocated slot negotiates its actual limit and never writes an
# oversized transfer. A 16 MiB slot requires the matching loader marker.
def capacity_upload(port, capacity, data, activate):
    with socket.create_connection(('127.0.0.1',port)) as connection:
        plan=authenticate(connection,key,boot,tx)
        assert plan.get('kernel_max',LEGACY_KERNEL_MAX)==capacity, plan
        connection.sendall(record(plan['generation'], plan['slot'], data, initrd))
        if len(data)>capacity:
            assert line(connection)['code']==16
            return
        connection.sendall(data+initrd)
        assert line(connection)['state']=='staged'
        if activate:
            connection.sendall(b'ACTIVATE')
            assert line(connection)['state']=='activated'

large=kernel.ljust(KERNEL_MAX,b'\0')
results.append(run_case('legacy-slot-rejects-8m-plus-one',
    lambda port:capacity_upload(port,LEGACY_KERNEL_MAX,large[:LEGACY_KERNEL_MAX+1],False),16))
with (out/'A/KERNEL.ELF').open('r+b') as stream:stream.truncate(KERNEL_MAX)
def rejected_enlarged_slot(port):
    with socket.create_connection(('127.0.0.1',port)) as connection:
        connection.sendall(b'BRUPLOAD'+key.encode()+boot.encode()+tx.encode())
        assert line(connection)['code']==32
results.append(run_case('16m-physical-slot-with-legacy-efi',rejected_enlarged_slot,32))
(out/'EFI/BOOT').mkdir(parents=True)
(out/'EFI/BOOT/BOOTX64.EFI').write_bytes(b'MZ'.ljust(64,b'\0')+KERNEL_16M_MARKER)
results.append(run_case('16m-slot-stages-full-payload',
    lambda port:capacity_upload(port,KERNEL_MAX,large,False),22))
(out/'EFI/BOOT/BOOTX64.EFI').unlink()
(out/'EFI/BOOT').rmdir(); (out/'EFI').rmdir()
with (out/'A/KERNEL.ELF').open('r+b') as stream:stream.truncate(LEGACY_KERNEL_MAX)

def operational_failure(port):
    with socket.create_connection(('127.0.0.1',port)) as c:
        c.sendall(b'BRUPLOAD'+key.encode()+boot.encode()+tx.encode());assert line(c)['code']==27
for failure in ['alloc','read']:
    results.append(run_case('newest-'+failure+'-failure',operational_failure,27,failure=failure))
# Valid metadata with a corrupt newest payload must preserve the older working
# slot, choose the other slot, and advance beyond the damaged generation.
with (out/'B/KERNEL.ELF').open('r+b') as f:f.write(b'bad')
results.append(run_case('fallback-active',lambda port:transfer(port,'activate'),0,False))
assert (out/'SELECT1.BIN').read_bytes()==record(3,1,kernel,initrd)
# A correctly hashed but structurally invalid newer ELF is not the active slot.
bad=bytearray(kernel);struct.pack_into('<Q',bad,32,2**64-1);bad=bytes(bad)
with (out/'B/KERNEL.ELF').open('r+b') as f:f.write(bad)
(out/'SELECT1.BIN').write_bytes(record(4,1,bad,initrd))
a_before=(out/'A/KERNEL.ELF').read_bytes()
results.append(run_case('malformed-newest-elf',lambda port:transfer(port,'activate'),0,False))
assert (out/'SELECT1.BIN').read_bytes()==record(5,1,kernel,initrd)
assert (out/'A/KERNEL.ELF').read_bytes()==a_before
# Equal generations referring to different pairs fail closed before staging.
(out/'SELECT0.BIN').write_bytes(record(5,0,kernel,initrd))
def conflict(port):
    with socket.create_connection(('127.0.0.1',port)) as c:
        c.sendall(b'BRUPLOAD'+key.encode()+boot.encode()+tx.encode());assert line(c)['code']==12
results.append(run_case('conflicting-records',conflict,12))
# Promotion rewrites only the newest selector; the older payload and selector
# stay intact. A subsequent ordinary update must choose the opposite slot.
kernel_b=bytearray(kernel);kernel_b[400]^=1;kernel_b=bytes(kernel_b)
initrd_b=bytes([1])+initrd[1:]
with (out/'B/KERNEL.ELF').open('r+b') as f:f.write(kernel_b)
with (out/'B/INITRD.IMG').open('r+b') as f:f.write(initrd_b)
(out/'SELECT0.BIN').write_bytes(record(7,0,kernel,initrd))
(out/'SELECT1.BIN').write_bytes(record(8,1,kernel_b,initrd_b))
def promote(port,mode):
    with socket.create_connection(('127.0.0.1',port)) as c:
        c.sendall(b'BRPROMOT'+key.encode()+boot.encode()+tx.encode())
        plan=line(c);assert plan=={'state':'promote_ready','generation':9,'slot':0,'selector':1},plan
        proposed=record(9,0,kernel,initrd)
        if mode=='bad':proposed=record(9,1,kernel,initrd)
        c.sendall(proposed)
        if mode=='bad':assert line(c)['code']==16;return
        assert line(c)['state']=='staged'
        if mode=='staged':return
        c.sendall(b'ACTIVATE')
        result=line(c)
        if mode=='write-failure':assert result['code']==25,result
        else:assert result['state']=='promoted'
results.append(run_case('promote-mismatched',lambda port:promote(port,'bad'),16))
results.append(run_case('promote-staged',lambda port:promote(port,'staged'),22))
def reject_unexpected_generation(port):
    try:promote_client('127.0.0.1',port,key,boot,tx,0,kernel,initrd,True,expected_generation=10)
    except RuntimeError:pass
    else:raise AssertionError('unexpected generation accepted')
results.append(run_case('promote-generation-guard',reject_unexpected_generation,16))
saved_selector=(out/'SELECT0.BIN').read_bytes()
saved_payloads={name:value for name,value in hashes().items() if name.startswith(('A/','B/'))}
results.append(run_case('promote',lambda port:promote_client('127.0.0.1',port,key,boot,tx,0,kernel,initrd,True),0,False))
assert (out/'SELECT0.BIN').read_bytes()==saved_selector
assert (out/'SELECT1.BIN').read_bytes()==record(9,0,kernel,initrd)
after_promotion=hashes();assert all(after_promotion[name]==value for name,value in saved_payloads.items())
results.append(run_case('update-after-promotion',lambda port:transfer(port,'activate'),0,False))
assert (out/'SELECT0.BIN').read_bytes()==record(10,1,kernel,initrd)
assert (out/'SELECT1.BIN').read_bytes()==record(9,0,kernel,initrd)
after_update=hashes();assert all(after_update[name]==value for name,value in saved_payloads.items() if name.startswith('A/'))
# An uncertain publication must retain the update lock and the old selector.
# A torn newer selector has an invalid CRC; the loader can still use the old
# record, assuming unrelated FAT metadata was not damaged.
import zlib
for failure in ('selector-short','selector-fsync'):
    (out/'SELECT0.BIN').write_bytes(record(7,0,kernel,initrd))
    (out/'SELECT1.BIN').write_bytes(record(8,1,kernel,initrd))
    results.append(run_case('promote-'+failure,lambda port:promote(port,'write-failure'),25,False,failure))
    assert (out/'lock').exists()
    assert (out/'SELECT0.BIN').read_bytes()==record(7,0,kernel,initrd)
    newest=(out/'SELECT1.BIN').read_bytes()
    if failure=='selector-short':assert zlib.crc32(newest[:124])!=struct.unpack_from('<I',newest,124)[0]
    assert hashes()['A/KERNEL.ELF']==saved_payloads['A/KERNEL.ELF']
    assert hashes()['A/INITRD.IMG']==saved_payloads['A/INITRD.IMG']
    (out/'lock').unlink()
def rejected_promotion(port,code):
    with socket.create_connection(('127.0.0.1',port)) as c:
        c.sendall(b'BRPROMOT'+key.encode()+boot.encode()+tx.encode());assert line(c)['code']==code
(out/'SELECT0.BIN').write_bytes(record(7,0,kernel,initrd))
(out/'SELECT1.BIN').write_bytes(record(8,0,kernel,initrd))
results.append(run_case('promote-same-slot',lambda port:rejected_promotion(port,28),28))
(out/'SELECT0.BIN').write_bytes(record(7,0,kernel_b,initrd))
(out/'SELECT1.BIN').write_bytes(record(8,1,kernel,initrd))
results.append(run_case('promote-invalid-older',lambda port:rejected_promotion(port,28),28))
(out/'SELECT0.BIN').write_bytes(record(7,0,kernel,initrd))
(out/'SELECT1.BIN').write_bytes(record(2**64-1,1,kernel,initrd))
results.append(run_case('promote-generation-overflow',lambda port:rejected_promotion(port,14),14))
# System ESP selection follows live loader provenance even when both disk
# pairs hash correctly and the loader deliberately chose the older one.
older=record(41,0,kernel,initrd)
newer=record(42,1,kernel_b,initrd_b)
(out/'SELECT0.BIN').write_bytes(older)
(out/'SELECT1.BIN').write_bytes(newer)
with (out/'B/KERNEL.ELF').open('r+b') as f:f.write(kernel_b)
with (out/'B/INITRD.IMG').open('r+b') as f:f.write(initrd_b)
(out/'BOOTSTAT.BIN').write_bytes(bytes(1024))
def boot_context(mode, generation=0, slot=0, selector=None):
    return struct.pack('<IIQII32s',1,mode,generation,slot,0,
                       hashlib.sha256(selector).digest() if selector is not None else bytes(32))
def rejected_system(port,code):
    with socket.create_connection(('127.0.0.1',port)) as c:
        c.sendall(b'BRUPLOAD'+key.encode()+boot.encode()+tx.encode());assert line(c)['code']==code
def confirm_plan_then_abort(port,generation,slot,selector):
    with socket.create_connection(('127.0.0.1',port)) as c:
        assert authenticate(c,key,boot,tx)=={
            'state':'ready','generation':generation,'slot':slot,'selector':selector}
results.append(run_case('tracked-legacy-unknown',lambda port:rejected_system(port,29),29))
results.append(run_case('tracked-no-slot',lambda port:rejected_system(port,29),29,
                        boot_slot=boot_context(0)))
results.append(run_case('tracked-explicit-recovery',lambda port:confirm_plan_then_abort(port,43,0,0),16,
                        boot_slot=boot_context(2)))
results.append(run_case('malformed-live-boot-key',lambda port:rejected_system(port,29),29,
                        boot_slot=boot_context(3,41,0,older)))
results.append(run_case('stale-live-generation',lambda port:rejected_system(port,29),29,
                        boot_slot=boot_context(1,40,0,older)))
results.append(run_case('malformed-live-abi-length',lambda port:rejected_system(port,29),29,
                        boot_slot=boot_context(1,41,0,older)[:-1]))
results.append(run_case('live-selector-digest-mismatch',lambda port:rejected_system(port,29),29,
                        boot_slot=boot_context(1,41,0,newer)))
live=boot_context(1,41,0,older)
def swap_selector_during_stage(port):
    with socket.create_connection(('127.0.0.1',port)) as c:
        plan=authenticate(c,key,boot,tx)
        assert (plan['generation'],plan['slot'],plan['selector'])==(43,1,1),plan
        c.sendall(record(43,1,kernel,initrd)+kernel+initrd)
        assert line(c)['state']=='staged'
        (out/'SELECT0.BIN').write_bytes(record(40,0,kernel,initrd))
        c.sendall(b'ACTIVATE')
        assert line(c)['code']==30
before=hashes()
results.append(run_case('selectors-change-after-stage',swap_selector_during_stage,30,False,boot_slot=live))
assert all(hashes()[name]==digest for name,digest in before.items() if name!='SELECT0.BIN')
(out/'SELECT0.BIN').write_bytes(older)
def upload_live_fallback(port):
    with socket.create_connection(('127.0.0.1',port)) as c:
        plan=authenticate(c,key,boot,tx)
        assert (plan['generation'],plan['slot'],plan['selector'])==(43,1,1),plan
        c.sendall(record(43,1,kernel,initrd)+kernel+initrd)
        assert line(c)['state']=='staged'
        c.sendall(b'ACTIVATE')
        assert line(c)['state']=='activated'
before=hashes()
results.append(run_case('update-while-running-fallback',upload_live_fallback,0,False,boot_slot=live))
after=hashes()
assert all(after[name]==digest for name,digest in before.items() if name.startswith('A/'))
assert (out/'SELECT0.BIN').read_bytes()==older
assert (out/'SELECT1.BIN').read_bytes()==record(43,1,kernel,initrd)

# The digest attests that the loader authenticated and decoded the exact
# running pair. These opaque fixture bytes stand in for that stored envelope.
# The updater accepts it only in this role, and never publishes it remotely.
compressed_kernel=b'BRKCMP01'+kernel[8:]
compressed_initrd=b'BRKCMP01'+initrd[8:]
for name,data in [('KERNEL.ELF',compressed_kernel),('INITRD.IMG',compressed_initrd)]:
    with (out/'A'/name).open('r+b') as f:f.write(data)
compressed_record=record(41,0,compressed_kernel,compressed_initrd)
(out/'SELECT0.BIN').write_bytes(compressed_record)
(out/'SELECT1.BIN').write_bytes(record(42,1,kernel,initrd))
live=boot_context(1,41,0,compressed_record)
with (out/'A/INITRD.IMG').open('r+b') as f:f.write(b'broken!!')
results.append(run_case('verified-compressed-byte-changed',lambda port:rejected_system(port,29),29,
                        boot_slot=live))
with (out/'A/INITRD.IMG').open('r+b') as f:f.write(compressed_initrd)
results.append(run_case('recovery-does-not-promote-compressed',
                        lambda port:rejected_promotion(port,28),28,boot_slot=boot_context(2)))
before=hashes()
results.append(run_case('update-while-running-verified-compressed',upload_live_fallback,0,False,boot_slot=live))
after=hashes()
assert all(after[name]==digest for name,digest in before.items() if name.startswith('A/'))
assert (out/'SELECT0.BIN').read_bytes()==compressed_record
assert (out/'SELECT1.BIN').read_bytes()==record(43,1,kernel,initrd)

# Three-slot operator controls and upload use preallocated files. The booted
# B and pinned A pairs stay byte-identical even when C is the newest trial.
import zlib
slot_records=[]
for slot,letter in enumerate('ABC'):
    path=out/letter
    path.mkdir(exist_ok=True)
    for name,size,data in [('KERNEL.ELF',LEGACY_KERNEL_MAX,kernel),('INITRD.IMG',INITRD_MAX,initrd)]:
        with (path/name).open('wb') as stream:
            stream.write(data)
            stream.truncate(size)
    raw=record(51+slot,slot,kernel,initrd)
    slot_records.append(raw)
    (out/f'SELECT{slot}.BIN').write_bytes(raw)
    if slot==2:files.extend([path/'KERNEL.ELF',path/'INITRD.IMG',out/'SELECT2.BIN'])
for index in range(2):
    (out/f'ROUTE{index}.BIN').write_bytes(bytes(128))
    files.append(out/f'ROUTE{index}.BIN')
def bank(indices):
    sector=bytearray(512)
    struct.pack_into('<8sQ32s',sector,0,b'BRKSLT01',1,b'd'*32)
    for entry,slot,starts in indices:
        struct.pack_into('<Q32sII',sector,48+entry*48,51+slot,
                         hashlib.sha256(slot_records[slot]).digest(),starts,0)
    struct.pack_into('<I',sector,508,zlib.crc32(sector[:508]))
    return sector+bytes(512)
(out/'BOOTSTAT.BIN').write_bytes(bank([(0,0,0),(1,1,0)]))
(out/'BOOTST3.BIN').write_bytes(bank([(0,2,2)]))
(out/'boot-slot').write_bytes(boot_context(1,52,1,slot_records[1]))
def command(*args,expected=0):
    env={**os.environ,'BROOK_UPDATE_TEST_ROOT':str(out),'BROOK_UPDATE_TEST_KEY':str(out/'key'),
        'BROOK_UPDATE_TEST_LOCK':str(out/'lock'),'BROOK_UPDATE_TEST_PORT':'1235',
        'BROOK_UPDATE_TEST_BOOT_SLOT':str(out/'boot-slot')}
    run=subprocess.run([str(a.program.resolve()),'--slots',*args],env=env,text=True,capture_output=True)
    assert run.returncode==expected,(args,run.returncode,run.stdout,run.stderr)
    return json.loads(run.stdout) if expected==0 else None
before=hashes()
assert command('promote','C',expected=33) is None
assert hashes()==before
assert command('pin','A')['restart_required'] is False
assert command('promote','B')['restart_required'] is False
assert command('promote','A')['restart_required'] is True
assert command('list')['slots']==[
    dict(slot='A',generation=51,confirmed=True,running=False,preferred=True,pinned=True),
    dict(slot='B',generation=52,confirmed=True,running=True,preferred=False,pinned=False),
    dict(slot='C',generation=53,confirmed=False,running=False,preferred=False,pinned=False)]
assert command('rollback')['restart_required'] is False
after=hashes()
assert all(after[name]==digest for name,digest in before.items() if not name.startswith('ROUTE'))
def upload_third(port):
    with socket.create_connection(('127.0.0.1',port)) as connection:
        plan=authenticate(connection,key,boot,tx)
        assert (plan['slot'],plan['generation'],plan['selector'])==(2,54,2),plan
        connection.sendall(record(54,2,kernel,initrd)+kernel+initrd)
        assert line(connection)['state']=='staged'
        connection.sendall(b'ACTIVATE')
        assert line(connection)['state']=='activated'
before=hashes()
results.append(run_case('three-slot-upload-preserves-pin',upload_third,0,False,
                        boot_slot=boot_context(1,52,1,slot_records[1])))
after=hashes()
assert all(after[name]==digest for name,digest in before.items() if not name.startswith('C/') and name!='SELECT2.BIN')
assert (out/'SELECT2.BIN').read_bytes()==record(54,2,kernel,initrd)
# Publishing generation 54 superseded the promotion preference and retained the pin.
listed=command('list')['slots']
assert listed[0]['pinned'] and listed[2]['preferred'] and not listed[2]['confirmed']

# Catalog migration rechecks the installed loader, and copies confirmed and
# unconfirmed legacy pairs without changing the original selectors or health.
catalog_boot = out / 'boot-catalog'
def catalog(*args, expected=0):
    env = {**os.environ, 'BROOK_UPDATE_TEST_ROOT': str(out),
           'BROOK_UPDATE_TEST_KEY': str(out/'key'), 'BROOK_UPDATE_TEST_LOCK': str(out/'lock'),
           'BROOK_UPDATE_TEST_PORT': '1235', 'BROOK_UPDATE_TEST_BOOT_SLOT': str(out/'boot-slot'),
           'BROOK_UPDATE_TEST_BOOT_CATALOG': str(catalog_boot)}
    result = subprocess.run([str(a.program.resolve()), '--catalog', *args], env=env,
                            text=True, capture_output=True)
    assert result.returncode == expected, (args, result.returncode, result.stdout, result.stderr)
    return json.loads(result.stdout.split(' ', 1)[1]) if not expected else None

def catalog_attest(slot, token=0, healthy=False):
    catalog_boot.write_bytes(struct.pack('<QQQQQ32s32s', int(slot['id'], 16), token,
                        len(kernel), len(initrd), healthy, bytes.fromhex(slot['kernel_sha256']),
                        bytes.fromhex(slot['initrd_sha256'])))

legacy = {**hashes(), **{name: (out/name).read_bytes()
    for name in ('BOOTSTAT.BIN', 'BOOTST3.BIN')}}
catalog('migrate', expected=41)
assert not (out/'BOOT0.TBL').exists()
loader = out/'EFI/BOOT/BOOTX64.EFI'
loader.parent.mkdir(parents=True)
loader.write_bytes(bytes(128) + 'BROOK-BOOT-CATALOG-1'.encode('utf-16-le') + bytes(2))
# A torn first migration table must not supersede the still-valid legacy boot.
(out/'BOOT0.TBL').write_bytes(b'torn catalog')
migrated = catalog('migrate')
assert migrated['restart_required'] and (out/'BOOT0.TBL').read_bytes() == (out/'BOOT1.TBL').read_bytes()
assert (out/'BOOTCAT.OK').read_bytes() == b''
slots = catalog('list', '0', '0')
assert slots['active'] == migrated['id'] and slots['running'] is None
slot_a, slot_b, slot_c = slots['slots']
assert slot_a['pinned'] and slot_a['verified_order'] > 0
assert slot_b['id'] == migrated['id'] and slot_b['verified_order'] > slot_a['verified_order']
assert slot_c['verified_order'] == 0
assert all(slot['verified_date'] is None for slot in slots['slots'])
assert legacy == {**hashes(), **{name: (out/name).read_bytes()
    for name in ('BOOTSTAT.BIN', 'BOOTST3.BIN')}}
catalog_attest(slot_b)
catalog('remove', slot_a['id'], expected=45)
assert catalog('activate', slot_b['id'])['restart_required'] is False
assert catalog('activate', slot_c['name'])['restart_required'] is True
slots = catalog('list', '0', '0')
assert slots['active'] == slot_c['id'] and slots['running'] == slot_b['id']
ticket_dir = out/'SETS'/slot_c['id']
ticket, = ticket_dir.glob('TRY*.BIN')
token = int(ticket.stem[3:], 16)
ticket.rename(ticket.with_suffix('.RUN'))
catalog_attest(slot_c, token)
catalog('verify', expected=45)
catalog_attest(slot_c, token + 1, True)
catalog('verify', expected=45)
catalog_attest(slot_c, token, True)
assert catalog('verify')['id'] == slot_c['id']
verified_c = catalog('list', '0', '0')['slots'][-1]
assert verified_c['verified_order'] > slot_b['verified_order'] and verified_c['verified_date']

# A new transfer on catalog media retains the legacy authenticated wire
# and extends the catalog. Legacy commands must never mutate this media.
os.environ['BROOK_UPDATE_TEST_BOOT_CATALOG'] = str(catalog_boot)
upload_ids = []
def send_catalog(port, activate):
    with socket.create_connection(('127.0.0.1', port)) as connection:
        ready = authenticate(connection,key,boot,tx)
        generation = ready['generation']
        assert ready == dict(state='ready',generation=generation,slot=0,selector=0), ready
        assert generation > int(slot_c['id'], 16)
        upload_ids.append(generation)
        connection.sendall(record(generation,0,kernel,initrd) + kernel + initrd)
        assert line(connection) == dict(state='staged',storage_modified=False)
        if activate:
            connection.sendall(b'ACTIVATE')
            assert line(connection) == dict(state='activated',generation=generation,slot=0,reboot_required=True)

upload_args = ('--require-catalog', 'Fresh candidate', '-', 'amd64-commit', '1234')
prior = catalog('list', '0', '0')
results.append(run_case('catalog-staged-only',lambda port:send_catalog(port,False),22,extra=upload_args))
assert catalog('list', '0', '0') == prior
results.append(run_case('catalog-authorized-activation',lambda port:send_catalog(port,True),0,extra=upload_args))
new_slots = catalog('list', '0', '0')
added = new_slots['slots'][-1]
assert len(upload_ids) == 2 and upload_ids[0] == upload_ids[1]
assert new_slots['active'] == added['id'] == f'{upload_ids[0]:016x}'
assert (added['name'], added['tag'], added['commit'], added['build_time'], added['verified_date']) == (
    'Fresh candidate', '', 'amd64-commit', 1234, None)
assert new_slots['running'] == slot_c['id']
assert legacy == {**hashes(), **{name: (out/name).read_bytes()
    for name in ('BOOTSTAT.BIN', 'BOOTST3.BIN')}}
results.append({'case': 'catalog-migration-controls-and-health-confirmation', 'exit': 0,
                'legacy_unchanged': True})

(out/'result.json').write_text(json.dumps({'passed':True,'cases':results},indent=2)+'\n')
print('HARDWARE_UPDATE_HOST_PASS')
