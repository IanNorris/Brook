"""Opt-in Brook physical-machine TCP sessions; no QEMU or host desktop APIs."""
import contextlib
from contextvars import ContextVar
import re
import fcntl
import ipaddress
import json
import math
import os
from pathlib import Path
import stat
import sys
import time

import uuid
import hashlib
import zlib

from common import ROOT,write_json
from guest_transport import exchange,exchange_v3,validate_commands
from jobs import Jobs,GuestJobError,validate_id
import presence as agent_presence
from ui import Ui
from mc_activity import post_bridge_activity, report, tracked
if str(Path(__file__).resolve().parents[1]) not in sys.path:
    sys.path.insert(0,str(Path(__file__).resolve().parents[1]))

from binary_bridge import session_auth_mode
from hardware_bulk_workflow import frame_helper_actions
import relay_client

class HardwareBootChanged(GuestJobError):
    pass

class Hardware:
    def __init__(self,registry=None,*,presence=True):
        self.registry=Path(registry or os.environ.get('BROOK_HARDWARE_REGISTRY',ROOT/'build/hardware-bridge')).absolute()
        self.presence_enabled=presence
        self._last_bridge_activity={}
        self._presence_lease=ContextVar('hardware_presence',default=None)
        self.jobs=Jobs(self.registry,self.load_session,self.session_lock,self.guest,write_json,self.guest_batch,
                       presence=self.presence_operation)
        self.ui=Ui(self.registry,self.load_session,self.session_lock,self.guest,write_json,self.guest_batch)

    def activity(self, session, op, label):
        try:
            data = self.load_session(session, live=False)
        except (OSError, ValueError, KeyError):
            data = {}
        return report(data, op, label)

    def load_session(self,session,live=True):
        validate_id(session);directory=self.registry/session;path=directory/'session.json'
        if self.registry.is_symlink() or directory.is_symlink() or path.is_symlink():raise ValueError('Hardware registry must not be a symlink')
        info=path.stat()
        if not stat.S_ISREG(info.st_mode) or info.st_uid!=os.getuid():raise ValueError('Hardware descriptor must be owned by this user')
        data=json.loads(path.read_text())
        if data.get('session')!=session or data.get('owner_uid')!=os.getuid() or data.get('transport')!='guest_tcp':raise ValueError('Hardware identity mismatch')
        if live and data.get('state')!='running':raise RuntimeError('Hardware session is detached')
        self.endpoint(data['host'],data['port']);validate_id(data['guest_boot_id'])
        if data['guest_boot_id']=='0'*32:raise ValueError('Unset hardware boot identity')
        session_auth_mode(data)
        return data

    @staticmethod
    def endpoint(host,port):
        if not isinstance(host,str):raise ValueError('Use an explicit IPv4 string')
        address=ipaddress.IPv4Address(host)
        if address.is_multicast or address.is_unspecified or address.is_reserved or int(address)==0xffffffff:raise ValueError('Use an explicit unicast IPv4 address')
        if isinstance(port,bool) or not isinstance(port,int) or not 1<=port<=65535:raise ValueError('Invalid TCP port')
        return str(address),port

    @contextlib.contextmanager
    def session_lock(self,session,timeout=10,live=True):
        self.load_session(session,live)
        fd=os.open(self.registry/session/'operation.lock',os.O_CREAT|os.O_RDWR|os.O_NOFOLLOW,0o600)
        with os.fdopen(fd,'a') as lock:
            info=os.fstat(lock.fileno())
            if not stat.S_ISREG(info.st_mode) or info.st_uid!=os.getuid():raise ValueError('Invalid hardware operation lock')
            deadline=time.monotonic()+timeout
            while True:
                try:fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB);break
                except BlockingIOError:
                    if time.monotonic()>=deadline:raise TimeoutError('Hardware connection is busy')
                    time.sleep(.02)
            yield self.load_session(session,live)

    @staticmethod
    def guarded(data,command):
        # Jobs/UI already carry a kernel-enforced boot token. Their hex upload
        # chunks use the full protocol line; do not add another envelope.
        boot=data['guest_boot_id']
        if command.startswith(('bridge job ','bridge ui ')) and command.endswith(' '+boot):return command
        return 'bridge guard '+boot+' '+command

    @staticmethod
    def named_presence(data):
        caps=data.get('guest_capabilities',{})
        return session_auth_mode(data)=='v3' and caps.get('presence_named_api')==1

    @contextlib.contextmanager
    def presence_operation(self,session,label):
        current=self._presence_lease.get()
        if (not self.presence_enabled or not agent_presence.enabled() or not session
                or (relay_client.enabled() and os.environ.get("BROOK_MC_RELAY_CLASS") == "ro")):
            yield None
            return
        if current is not None and current.session==session:
            yield None
            return
        lease=agent_presence.OperationPresence(
            session,label,lambda command,named:self.send_presence(session,command,named))
        token=self._presence_lease.set(lease)
        try:
            yield lease
        except BaseException:
            lease.failed=True
            raise
        finally:
            try:
                lease.close()
            finally:
                self._presence_lease.reset(token)

    def send_presence(self,session,command,named):
        try:
            data=self.load_session(session)
            if named and not self.named_presence(data):
                raise agent_presence.PresenceGone('Named presence is not available')
            wire=command if named else self.guarded(data,command)
            return self._exchange(data,[wire],agent_presence.OPERATION_BEAT_TIMEOUT_S)[0]
        except (RuntimeError,ValueError,KeyError) as error:
            raise agent_presence.PresenceGone(str(error)) from error

    def _exchange(self,data,commands,timeout,progress=None,on_reply=None):
        arguments=(data['host'],data['port'],commands,timeout)
        if session_auth_mode(data)=='v3':
            from bridge_v3 import BridgeV3BootMismatch

            try:
                transport = ({"machine": data.get("machine"), "session": data.get("session_name")}
                             if relay_client.enabled() else {})
                replies=exchange_v3(*arguments,data['operator_key_file'],data['guest_boot_id'],progress=progress,on_reply=on_reply,**transport)
            except BridgeV3BootMismatch as error:
                raise HardwareBootChanged('Stale guest boot') from error
        elif progress is not None or on_reply is not None:replies=exchange(*arguments,progress=progress,on_reply=on_reply)
        else:replies=exchange(*arguments)
        for reply in replies:
            if 'boot_error' in reply:raise HardwareBootChanged('Stale guest boot')
        return replies

    def guest_batch(self,data,commands,timeout=8,progress=None,on_reply=None):
        guarded=[self.guarded(data,c) for c in commands]
        validate_commands(guarded)
        session=data.get('session')
        presence=any(c.startswith('bridge presence') for c in commands)
        if presence:
            return self._exchange(data,guarded,timeout,progress,on_reply)
        if not session or data.get('guest_capabilities',{}).get('recovery_only'):
            replies=self._exchange(data,guarded,timeout,progress,on_reply)
        else:
            with self.presence_operation(session,'Guest command') as lease:
                current=lease or self._presence_lease.get()
                if current is not None and current.session==session:
                    current.start(data,self.named_presence(data))
                replies=self._exchange(data,guarded,timeout,progress,on_reply)
                if lease is not None:
                    for reply in replies:
                        lease.observe(reply)
        machine=data.get('machine') or os.environ.get('MC_MACHINE')
        if not relay_client.enabled() and replies and isinstance(machine, str) and machine.strip():
            now=time.monotonic()
            if now >= self._last_bridge_activity.get(machine, now):
                self._last_bridge_activity[machine]=now+5
                post_bridge_activity(machine)
        return replies

    def guest(self,data,command,timeout=8):return self.guest_batch(data,[command],timeout)[0]

    def probe_v3(self, host, port, operator_key_file=None, timeout=8, **transport):
        host,port=self.endpoint(host,port)
        configured=operator_key_file or os.environ.get('BROOK_BRIDGE_V3_OPERATOR_KEY')
        if not configured:
            raise ValueError('Set BROOK_BRIDGE_V3_OPERATOR_KEY or give an operator key file')
        path=str(Path(configured).absolute())
        caps,=exchange_v3(host,port,['bridge hardware caps'],timeout,path,**transport)
        if caps.get('auth_version')!=3 or caps.get('auth_suite')!=1:
            raise RuntimeError('Guest does not advertise bridge v3 phase 1')
        return path,caps

    def attach(self,host,port=1234,auth_mode='v3',operator_key_file=None,name=None,machine=None,agent=None,**_):
        host,port=self.endpoint(host,port)
        machine = machine or os.environ.get("MC_MACHINE")
        if machine is not None and (not isinstance(machine, str) or not machine.strip() or len(machine) > 96):
            raise ValueError("Attachment needs a valid machine id")
        info = {"machine": machine.strip()} if machine is not None else {}
        if name is not None:
            agent = agent or os.environ.get("MC_AGENT") or "bridge"
            machine = machine or host
            if (not isinstance(name, str) or not name.strip() or len(name) > 100 or
                not isinstance(machine, str) or not machine.strip() or len(machine) > 96 or
                not isinstance(agent, str) or not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9_.:-]{0,95}", agent)):
                raise ValueError("Named attachment needs a descriptive name, machine and valid agent id")
            info = dict(agent=agent, machine=machine.strip(), session_name=name.strip())
        with report(info, "hw_attach", "Attach to Brook") as operation:
            result = self.attach_endpoint(host, port, auth_mode, operator_key_file, info)
            if operation is not None:
                operation.body.update(session=result["session"], guest_boot_id=result["guest_boot_id"])
            return result

    def attach_endpoint(self, host, port, auth_mode, operator_key_file, info):
        if auth_mode=='v3':
            transport = ({"machine": info.get("machine"), "session": info.get("session_name")}
                         if relay_client.enabled() else {})
            operator_key_file,caps=self.probe_v3(host,port,operator_key_file,**transport)
            boot=caps.get('boot_id')
        elif auth_mode=='legacy':
            epoch,caps=exchange(host,port,['bridge epoch init '+uuid.uuid4().hex,'bridge hardware caps'],8)
            boot=epoch.get('boot_id')
        else:
            raise ValueError('Expected explicit bridge mode v3 or legacy')
        validate_id(boot)
        if boot=='0'*32 or caps.get('hardware_api')!=1 or not caps.get('boot_guard') or caps.get('boot_id')!=boot:
            raise RuntimeError('Guest lacks matching hardware/boot-guard support; update the hardware image')
        if self.registry.is_symlink():raise ValueError('Hardware registry must not be a symlink')
        self.registry.mkdir(parents=True,exist_ok=True,mode=0o700)
        session=uuid.uuid4().hex;directory=self.registry/session;directory.mkdir(mode=0o700)
        data=dict(session=session,owner_uid=os.getuid(),transport='guest_tcp',host=host,port=port,state='running',
            generation=uuid.uuid4().hex,guest_boot_id=boot,created_unix=time.time(),guest_capabilities=caps,auth_mode=auth_mode,**info)
        if auth_mode=='v3':data['operator_key_file']=operator_key_file
        write_json(directory/'session.json',data)
        return {'session':session,'generation':data['generation'],'guest_boot_id':boot,'endpoint':f'{host}:{port}',
            'guest':caps,'auth_mode':auth_mode,**info,'note':'Pinned to this guest boot. Attach explicitly again after reboot; old operation IDs remain historical.'}

    @tracked("Detach from Brook")
    def detach(self,session,**_):
        """Explicitly end this attachment: clear the guest agent indicator and
        mark the descriptor detached. Idempotent; attach again to resume."""
        with self.session_lock(session,live=False) as data:
            result={'session':session,'guest_boot_id':data['guest_boot_id'],'previous_state':data.get('state')}
            data['state']='detached';write_json(self.registry/session/'session.json',data)
            try:
                if self.named_presence(data):
                    reply,=self._exchange(data,[f'bridge presence leave {session}'],3)
                    result['guest_presence']=reply.get('state','hidden') if reply.get('presence_named_api')==1 and not reply.get('presence_error') else 'unsupported'
                else:
                    reply=self.guest(data,'bridge presence detach',3)
                    result['guest_presence']=reply.get('state') if reply.get('presence_api')==1 else 'unsupported'
            except HardwareBootChanged:result['guest_presence']='boot_changed'
            except (OSError,ValueError) as error:result.update(guest_presence='unreachable',error=str(error))
        result['note']='Detached; later calls on this session are refused. Use hw_attach to start a new pinned session.'
        return result

    def sessions(self,**_):
        rows=[]
        for path in sorted(self.registry.glob('*/session.json')):
            try:
                data=self.load_session(path.parent.name,live=False)
                keys = ('session','host','port','state','guest_boot_id','generation','session_name','machine','agent')
                rows.append({k:data[k] for k in keys if k in data})
            except (OSError,ValueError,KeyError):continue
        return {'sessions':rows,'reachability':'Not probed; call hw_doctor for the selected session'}

    @tracked("Check bridge health")
    @agent_presence.operation('Bridge health')
    def doctor(self,session,**_):
        data=self.load_session(session)
        caps={'qmp':False,'host_desktop':False,'pause':False,'force_stop':False,'registers':False,
              'raw_memory':False,'frame_capture':False,'frame_helper_actions':[],'framez_head_capture':False,
              'panic_transport':False,'raw_input':False}
        result={'session':session,'transport':'guest_tcp','guest_boot_id':data['guest_boot_id'],'capabilities':caps,
                'reachable':None,'identity_matches':None,'probe_stage':'local_lock','completed_frames':0}
        def progress(stage,frames):
            result['probe_stage']=stage
            result['completed_frames']=frames
        def hardware_reply(index,reply):
            if 'boot_error' in reply:
                result['identity_matches']=False
                return
            if index!=1:return
            boot=reply.get('boot_id')
            try:validate_id(boot)
            except (ValueError,TypeError):return
            if boot=='0'*32 or type(reply.get('hardware_api')) is not int or reply['hardware_api']!=1 or reply.get('boot_guard') is not True:return
            result['identity_matches']=boot==data['guest_boot_id']
        try:
            with self.session_lock(session) as data:
                hardware,jobs,ui=self.guest_batch(data,['bridge hardware caps','bridge job caps','bridge ui caps'],5,progress=progress,on_reply=hardware_reply)
            if result['identity_matches'] is None:
                result.update(reachable=True,identity_matches=None,probe_stage='invalid_capabilities',
                              error='Hardware capability response did not establish a boot identity')
                return result
            if result['identity_matches'] is False:
                result.update(reachable=True,identity_matches=False,error='Guest boot identity changed')
                return result
            if not isinstance(jobs,dict) or not isinstance(ui,dict) or any('boot_id' in part and part['boot_id']!=data['guest_boot_id'] for part in (jobs,ui)):
                result.update(reachable=True,probe_stage='invalid_capabilities',
                              error='Invalid job or UI capability response')
                return result
            frame_actions = frame_helper_actions(hardware, data.get('machine'))
            caps.update(ram_application_snapshot=hardware.get('app_snapshot_api')==1,diagnostics=True,logs=hardware.get('logs_api')==1,stats=True,
                writable_desktop=hardware.get('writable_desktop_api')==1,
                completed_frame_copy=hardware.get('completed_frame_copy_api')==1,
                binary_transfer=hardware.get('bulk_helper_api')==1,
                frame_capture=bool(frame_actions),frame_helper_actions=list(frame_actions),
                framez_head_capture='framez' in frame_actions and data.get('auth_mode')=='v3' and
                    hardware.get('framez_head_api')==1 and hardware.get('recovery_only') is not True,
                binary_transfer_limits=({'file_bytes_max':1024**3,'guest_timeout_s':600,'storage':'current_boot_ram',
                    'capture_chunk_bytes_max':65536,'capture_lease_s':30,'capture_width_max':4096,'capture_height_max':2160}
                    if hardware.get('bulk_helper_api')==1 else None),
                hardware_power=hardware.get('power_api')==1,power=hardware.get('power',{}),
                command_jobs=jobs.get('job_api')==2,semantic_windows=ui.get('ui_api')==1,semantic_launch=ui.get('launch_api')==1,app_catalog=ui.get('apps_api')==1)
            if hardware.get('recovery_only') is True:
                caps.update(ram_application_snapshot=False,diagnostics=False,stats=False,writable_desktop=False,
                            hardware_power=False,completed_frame_copy=False,frame_capture=False,binary_transfer=False,
                            binary_transfer_limits=None,recovery_panic=hardware.get('recovery_panic_api')==1)
            result.update(reachable=True,identity_matches=True,guest=hardware,jobs=jobs,ui=ui,probe_stage='verified')
        except HardwareBootChanged as error:
            result.update(reachable=True,identity_matches=False,error=str(error),note='Attach explicitly again to target the new guest boot.')
        except (OSError,RuntimeError,ValueError) as error:
            stage=result['probe_stage']
            # A local lock timeout sends nothing. A completed TCP handshake is
            # evidence of endpoint reachability, not guest or RPC health.
            reachable=None if stage=='local_lock' else False if stage=='connecting' else True
            result.update(reachable=reachable,error=str(error),
                note='A connection or protocol failure does not distinguish reboot, panic, link loss or a guest hang.')
            if isinstance(error,OSError) and error.errno is not None:result['errno']=error.errno
        return result

    @tracked("Kernel debug command")
    @agent_presence.operation('Debug command')
    def command(self,session,command,**_):
        with self.session_lock(session) as data:return self.guest(data,command)

    def _session_lock_command(self, data, verb):
        if session_auth_mode(data) != 'v3':
            raise ValueError('Session lock needs an authenticated v3 session')
        result = self.guest(data, f'bridge hardware {verb}')
        if result.get('session_lock_api') != 1:
            raise RuntimeError(result.get('session_lock_error', 'Session lock unavailable on this boot'))
        return result

    @agent_presence.operation('Check lock')
    def lock_status(self, session, **_):
        with self.session_lock(session) as data:
            return self._session_lock_command(data, 'lock-status')

    @agent_presence.operation('Unlock session')
    def unlock(self, session, **_):
        with self.session_lock(session) as data:
            return self._session_lock_command(data, 'unlock')

    AGENT_EVENTS = ("message", "pause", "resume", "done", "skip", "ill_do_it", "give_back")

    def agent_status_id(self, session, **_):
        """Stable per-operator ID, recovered without a guest request or private-key output."""
        from bridge_v3 import read_operator_key
        data = self.load_session(session)
        if session_auth_mode(data) != 'v3':
            raise ValueError('Agent status requires an authenticated v3 session')
        public_key = bytes(read_operator_key(Path(data['operator_key_file'])).verify_key)
        return {"id": hashlib.sha256(b"Brook agent status v1\0" + public_key).hexdigest()[:32]}

    @agent_presence.operation('Wait for panel')
    def agent_status_wait(self, session, status_id=None, timeout_s=60, events=None, since=0, **_):
        """One boot-pinned guest long poll. No host retry or status polling."""
        if isinstance(timeout_s, bool) or not isinstance(timeout_s, (int, float)) or not math.isfinite(timeout_s) or not 0 <= timeout_s <= 60:
            raise ValueError('timeout_s must be a finite number from 0 through 60')
        if isinstance(since, bool) or not isinstance(since, int) or not 0 <= since <= 0xffffffff:
            raise ValueError('since must be a uint32 event cursor')
        events = list(self.AGENT_EVENTS) if events is None else events
        if not isinstance(events, list) or not events or any(not isinstance(e, str) or e not in self.AGENT_EVENTS for e in events):
            raise ValueError('events must be a nonempty list of panel event names')
        mask = sum(1 << i for i, name in enumerate(self.AGENT_EVENTS) if name in events)
        if status_id is None:
            status_id = self.agent_status_id(session)['id']
        validate_id(status_id)
        milliseconds = math.ceil(timeout_s * 1000)
        command = f'bridge hardware agent-status wait {status_id} {milliseconds} {mask} {since}'
        with self.session_lock(session) as data:
            if session_auth_mode(data) != 'v3':
                raise ValueError('Agent status requires an authenticated v3 session')
            result = self.guest(data, command, timeout=timeout_s + 8)
        if result.get('agent_status_api') != 1 or result.get('id') != status_id:
            raise RuntimeError(result.get('agent_status_error', 'Agent status wait unavailable on this boot'))
        if result.get('errno'):
            raise OSError(result['errno'], 'Agent status wait refused')
        if result.get('wait_result') not in ('event', 'timeout', 'inactive'):
            raise RuntimeError('Incomplete agent status wait response')
        return result

    # Synthetic input through the kernel's `inject` debug commands (a registered
    # debug input device, as QEMU input reaches the same compositor queue). Each
    # action is one boot-guarded command; stops at the first refusal.
    INPUT_TYPES={'move','click','key','keydown','keyup','type','combo','sleep','button','rel'}
    BUTTONS={'left':0,'right':1,'middle':2}
    @tracked("Send input")
    @agent_presence.operation('Send input')
    def input(self,session,actions,**_):
        if not isinstance(actions,list) or not 1<=len(actions)<=64:raise ValueError('actions: 1..64 entries')
        cmds=[]
        for a in actions:
            if not isinstance(a,dict) or a.get('type') not in self.INPUT_TYPES:
                raise ValueError('action type must be one of '+', '.join(sorted(self.INPUT_TYPES)))
            t=a['type']
            def num(k,lo,hi):
                v=a.get(k)
                if not isinstance(v,int) or isinstance(v,bool) or not lo<=v<=hi:raise ValueError(f'{t}.{k}: integer {lo}..{hi}')
                return v
            if t in('move','click'):cmds.append(f'inject {t} {num("x",0,16383)} {num("y",0,16383)}')
            # 0x80..0x89 are Brook's extended keys (arrows, Home/End/Insert/Delete/PgUp/PgDn),
            # 125/126 the Super keys (input.h).
            elif t in('key','keydown','keyup'):cmds.append(f'inject {t} {num("scancode",1,0xff)}')
            elif t=='button':
                b=a.get('button');act=a.get('action','click')
                if b not in self.BUTTONS or act not in('down','up','click'):
                    raise ValueError('button: button left|right|middle, action down|up|click')
                n=self.BUTTONS[b]
                cmds+=[f'inject button {n} down',f'inject button {n} up'] if act=='click' else [f'inject button {n} {act}']
            elif t=='rel':cmds.append(f'inject rel {num("dx",-4096,4096)} {num("dy",-4096,4096)}')
            elif t=='sleep':cmds.append(f'inject sleep {num("ms",1,5000)}')
            elif t=='type':
                text=a.get('text')
                if not isinstance(text,str) or not 1<=len(text)<=200 or any(not(32<=ord(c)<127) for c in text):
                    raise ValueError('type.text: 1..200 printable ASCII characters')
                cmds.append('inject type '+text)
            else:
                keys=a.get('keys')
                if not isinstance(keys,str) or not re.fullmatch(r'(ctrl|alt|shift|super)(\+(ctrl|alt|shift|super))*\+[a-z0-9]',keys):
                    raise ValueError('combo.keys: modifier(s)+key, e.g. ctrl+a')
                cmds.append('inject combo '+keys)
        results=[]
        with self.session_lock(session) as data:
            if data.get('guest_capabilities', {}).get('session_lock_api') == 1:
                lock = self._session_lock_command(data, 'lock-status')
                if lock.get('locked'):
                    return {'session':session,'completed':0,'requested':len(cmds),
                            'results':[], 'reason':'Desktop is locked'}
            for c in cmds:
                r=self.guest(data,c)
                reply=r.get('reply','') if isinstance(r,dict) else str(r)
                ok=(isinstance(reply,str) and reply.startswith('inject:') and
                    'desktop is locked' not in reply and 'agent is paused' not in reply)
                results.append({'command':c,'reply':reply,'ok':ok})
                if not ok:break
        return {'session':session,'completed':sum(1 for x in results if x['ok']),'requested':len(cmds),'results':results}

    @tracked("Transfer guest data")
    @agent_presence.operation('Transfer data')
    def transfer(self,session,request_id,action,key_file,output,source=None,artifact_id=None,port=1236,keep_raw=False,
                 window=None,window_area='frame',cursor=False,head=None,**_):
        # Payloads never pass through the MCP serializer. One job identity,
        # binary socket, verified artifact, metadata-only result.
        from hardware_bulk_workflow import BulkRun,FRAME_CURSOR,FRAME_WINDOW_BUFFER,FRAME_WINDOW_CROP
        from window_crop import AREAS,find_window,window_rect
        if not isinstance(cursor,bool):raise ValueError('cursor must be a boolean')
        if window_area not in AREAS:raise ValueError('window_area must be frame, client or buffer')
        if (window is not None or cursor or window_area!='frame') and action not in ('frame','framez'):
            raise ValueError('window, window_area and cursor apply to action frame only')
        if window is None and window_area!='frame':raise ValueError('window_area requires window')
        if cursor and window_area=='buffer':raise ValueError('cursor requires a screen capture')
        if head is not None and (action != 'framez' or window is not None or cursor or window_area != 'frame'):
            raise ValueError('head requires framez with no window or cursor options')
        options={'head':head} if head is not None else None
        row=None;rect=None
        if window is not None:
            self.ui.validate_reference(window)
            # Window geometry comes from one snapshot taken just before the
            # capture; the two reads are not atomic.
            row=find_window(self.ui.windows(session),window)
            if row.get('capture_excluded'):
                raise PermissionError('Window is excluded from capture')
            flags = FRAME_WINDOW_BUFFER if window_area == 'buffer' else FRAME_WINDOW_CROP
            if cursor:
                flags |= FRAME_CURSOR
            options = {'flags': flags, 'window_id': window['window_id'], 'incarnation': int(window['incarnation'])}
            if window_area != 'buffer':
                rect = window_rect(row,window_area)
        if cursor and options is None:options={'flags':FRAME_CURSOR}
        result=BulkRun(self,output).execute(session,key_file,action,source,artifact_id,port,request_id,keep_raw,
                                            frame_options=options,crop=rect,report_activity=False)
        reply={'session':session,'state':result['state'],'transaction_id':result['transaction_id'],
               'receipt_path':str(Path(output).absolute()/'receipt.json'),
               'artifact_path':result.get('artifact_path'),'binary_phase_s':result['binary_phase_s'],'transfer':result['transfer']}
        if action in ('frame','framez'):
            reply['frame']=result.get('frame')
            if window is not None:
                reply['window']={'reference':window,'area':window_area,'title':row.get('title'),
                                 'crop':result.get('crop'),'full_artifact_path':result.get('full_artifact_path'),
                                 'consistency':'window snapshot taken before the capture; not atomic with the frame'}
        return reply

    @tracked("Retrieve panic report")
    @agent_presence.operation('Get panic report')
    def panic_report(self,session,request_id,key_file=None,output=None,port=1236,**_):
        from hardware_panic_workflow import PanicRun
        if output is None:raise ValueError('A panic report output directory is required')
        result=PanicRun(self,output).execute(session,key_file,request_id,port)
        return {'session':session,'state':result['state'],'guest_boot_id':result['guest_boot_id'],
                'sequence':result['sequence'],'bytes':result['packet_bytes'],
                'crc32':result['packet_crc32'],'sha256':result['artifact_sha256'],
                'artifact_path':result['artifact_path'],'receipt_path':str(Path(output).absolute()/'receipt.json')}

    @tracked("Read recovery panic")
    @agent_presence.operation('Recovery panic')
    def recovery_panic(self,session,output,previous=False,**_):
        """Read the immutable boot-pinned recovery snapshot; never touch guest storage."""
        if type(previous) is not bool:raise ValueError('previous must be a boolean')
        command='bridge hardware recovery-panic-previous' if previous else 'bridge hardware recovery-panic'
        path=Path(output).absolute()
        with self.session_lock(session) as data:
            header=self.guest(data,f'{command} 0 0')
            if header.get('recovery_panic_api')!=1:
                raise RuntimeError(header.get('recovery_panic_error','Recovery panic snapshot unavailable'))
            sequence,size,crc=(header.get(k) for k in ('sequence','bytes','crc32'))
            if any(type(x) is not int for x in (sequence,size,crc)) or not 1<=sequence<2**64 or not 1<=size<=65536 or not 0<=crc<=0xffffffff:
                raise RuntimeError('Invalid recovery panic metadata')
            if header.get('offset')!=0 or header.get('hex')!='':raise RuntimeError('Invalid recovery panic header')
            packet=bytearray()
            for start in range(0,size,4096):
                requests=[(offset,min(512,size-offset)) for offset in range(start,min(start+4096,size),512)]
                replies=self.guest_batch(data,[f'{command} {offset} {length}' for offset,length in requests])
                if len(replies)!=len(requests):raise RuntimeError('Incomplete recovery panic response')
                for response,(offset,length) in zip(replies,requests):
                    if (response.get('recovery_panic_api')!=1 or response.get('sequence')!=sequence or
                        response.get('bytes')!=size or response.get('crc32')!=crc or response.get('offset')!=offset):
                        raise RuntimeError('Recovery panic metadata changed during transfer')
                    encoded=response.get('hex')
                    if not isinstance(encoded,str) or len(encoded)!=2*length or any(c not in '0123456789abcdef' for c in encoded):
                        raise RuntimeError('Invalid recovery panic chunk')
                    packet.extend(bytes.fromhex(encoded))
            if len(packet)!=size or zlib.crc32(packet)!=crc:raise RuntimeError('Recovery panic checksum mismatch')
            fd=os.open(path,os.O_WRONLY|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW,0o600)
            try:
                with os.fdopen(fd,'wb') as stream:stream.write(packet)
            except BaseException:
                path.unlink(missing_ok=True);raise
            return {'session':session,'guest_boot_id':data['guest_boot_id'],'sequence':sequence,'bytes':size,
                    'crc32':f'{crc:08x}','sha256':hashlib.sha256(packet).hexdigest(),'artifact_path':str(path)}

    @tracked("Power request")
    @agent_presence.operation('Power request')
    def power(self,session,request_id,operation,force=False,reason=None,trial=None,**_):
        validate_id(request_id)
        # active / cancel_active / force_active act on the guest's current request without its
        # ID (a stuck request whose ID was lost); request_id only labels this call and the reply
        # names the real one in active_request_id.
        verbs={'shutdown':'shutdown','restart':'restart','status':'power_status','cancel':'cancel','commit':'commit','force_apps':'force_apps',
               'retry':'retry','force_power_off':'force_power_off','force_restart':'force_restart',
               'active':'active','cancel_active':'cancel_active','force_active':'force_active'}
        reasons={'boot_update':'boot','software_update':'software'}
        if not isinstance(force,bool) or (force and (operation!='restart' or reason is not None)):
            raise ValueError('force is only valid on an unqualified restart')
        if reason is not None and (reason not in reasons or operation not in ('restart','pending')):
            raise ValueError('Use an update reason on restart or pending')
        if not isinstance(operation,str) or (operation not in verbs and operation!='pending'):
            raise ValueError('Expected shutdown, restart, status, cancel, commit, force_apps, retry, force_power_off, force_restart, active, cancel_active, force_active or pending')
        if operation=='pending' and reason is None:
            raise ValueError('pending needs an update reason')
        # What a restart does to a running trial build: keep (default: boot it
        # again, unconfirmed), confirm (accept it first; authenticated only) or
        # fallback (return to the last confirmed build).
        if trial is not None and (trial not in ('keep','confirm','fallback') or operation!='restart'):
            raise ValueError('trial is keep, confirm or fallback on a restart')
        with self.session_lock(session) as data:
            supported=data.get('guest_capabilities',{}).get('restart_prompt_api')==1
            verb=verbs.get(operation)
            if force:
                if not supported: raise ValueError('Guest does not advertise forced prompt bypass')
                verb='restart_force'
            elif reason is not None and supported:
                verb=operation+'_'+reasons[reason]
            elif operation=='pending':
                return {'session':session,'guest_boot_id':data['guest_boot_id'],'state':'unsupported'}
            suffix=f" trial={trial}" if trial is not None else ''
            result=self.guest(data,f"bridge hardware power {request_id} {verb} {data['guest_boot_id']}{suffix}")
        if 'power_error' in result:raise GuestJobError(result['power_error'])
        if result.get('power_api')!=1 or result.get('request_id')!=request_id or result.get('operation')!=verb:
            raise GuestJobError('Missing or mismatched power response; inspect this request ID before considering another mutation')
        return {'session':session,'guest_boot_id':data['guest_boot_id'],**result}

    @tracked("Sample system statistics")
    @agent_presence.operation('System stats')
    def stats(self,session,audio_details=False,wait_details=False,**_):
        commands=['bridge stats']+(['audio stats'] if audio_details else [])
        with self.session_lock(session) as data:
            replies = self.guest_batch(data, commands)
            wait_stats = None
            if wait_details:
                wait_stats = (self.guest(data, "wait-stats status") if replies[0].get("wait_stats_api") == 1
                              else {"supported": False})
        result = {"session": session, "guest_boot_id": data["guest_boot_id"], **replies[0]}
        if audio_details:
            result["audio"] = replies[1]
        if wait_details:
            result["wait_stats"] = wait_stats
        return result

    @tracked("Sample temperatures")
    @agent_presence.operation('Temperatures')
    def thermal(self,session,history=False,graph=False,power=False,**_):
        # Read-only CPU/GPU temperature, power and frequency from the kernel
        # thermal sampler; history = last 60 s of 250 ms samples, graph = last
        # 2 min of 1 s points, power = P-state/C-state scoping registers.
        if any(not isinstance(v,bool) for v in (history,graph,power)):raise ValueError('history, graph and power are booleans')
        if history and graph:raise ValueError('Request history or graph, not both')
        commands=['thermal history' if history else 'thermal graph' if graph else 'thermal status']+(['thermal power'] if power else [])
        with self.session_lock(session) as data:replies=self.guest_batch(data,commands)
        result={'session':session,'guest_boot_id':data['guest_boot_id'],**replies[0]}
        if power:result['power']=replies[1]
        return result

    @tracked("Read kernel log")
    @agent_presence.operation('Read kernel log')
    def logs(self,session,cursor=0,limit=64,**_):
        if any(isinstance(n,bool) or not isinstance(n,int) for n in (cursor,limit)) or not 0<=cursor<=0xffffffff or not 1<=limit<=64:raise ValueError('Use uint32 line cursor and limit 1..64')
        with self.session_lock(session) as data:reply=self.guest(data,f'bridge hardware logs {cursor} {limit}')
        if 'logs_error' in reply:raise RuntimeError(reply['logs_error'])
        return {'session':session,'guest_boot_id':data['guest_boot_id'],**reply}

    @tracked("Run guest program")
    @agent_presence.operation('Run guest app')
    def guest_run(self,session,request_id,argv,cwd='/data/home',env=None,uid=1000,wait_s=0,_cancel=None,task_limit=None,**_):
        return self.jobs.submit(session,request_id,argv,cwd,env,uid,wait_s,_cancel,task_limit)

    @tracked("Inspect guest job")
    @agent_presence.operation('Inspect job')
    def job(self,session,operation_id,stdout_offset=0,stderr_offset=0,output_limit=4096,wait_s=0,_cancel=None,**_):
        return self.jobs.status(session,operation_id,stdout_offset,stderr_offset,output_limit,wait_s,_cancel)

    @tracked("List guest windows")
    @agent_presence.operation('List windows')
    def windows(self,session,**_):return self.ui.windows(session)
    @tracked("List installed apps")
    @agent_presence.operation('List apps')
    def apps(self,session,**_):return self.ui.apps(session)
    @tracked("Launch guest app")
    @agent_presence.operation('Launch app')
    def launch(self,session,app,request_id,wait_for='window',wait_s=2,_cancel=None,**_):
        return self.ui.launch(session,app,request_id,wait_for,wait_s,_cancel)

    @tracked("Apply window action")
    @agent_presence.operation('Window action')
    def window(self,session,window,action,request_id,restore_target=None,wait_for='applied',wait_s=2,_cancel=None,**_):
        return self.ui.submit(session,window,action,request_id,restore_target,wait_for,wait_s,_cancel)

    @tracked("Inspect window action")
    @agent_presence.operation('Inspect UI')
    def ui_status(self,session,operation_id,wait_s=0,wait_for='applied',_cancel=None,**_):
        return self.ui.status(session,operation_id,wait_s,wait_for,_cancel)
