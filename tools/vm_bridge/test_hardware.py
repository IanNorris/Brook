import json
import errno
import os
from contextlib import contextmanager
from pathlib import Path
import socket
import tempfile
import threading
import unittest
import zlib
from unittest.mock import patch

from hardware import Hardware,HardwareBootChanged

class Endpoint:
    def __init__(self):
        self.listener=socket.socket();self.listener.bind(('127.0.0.1',0));self.listener.listen();self.listener.settimeout(.1)
        self.port=self.listener.getsockname()[1];self.epoch='0'*32;self.stop=False;self.effects=0;self.commands=[];self.power_requests={};self.power_effects=0;self.power_drop=False
        self.thread=threading.Thread(target=self.serve);self.thread.start()
    def serve(self):
        while not self.stop:
            try:c,_=self.listener.accept()
            except socket.timeout:continue
            except OSError:break
            with c:
                c.settimeout(1);f=c.makefile('rb')
                while True:
                    try:line=f.readline()
                    except (OSError,ValueError):break
                    if not line:break
                    token,command=line.decode().rstrip('\n').split(' ',1);token=token[1:]
                    self.commands.append(command)
                    if command.startswith('bridge guard '):
                        _,_,boot,command=command.split(' ',3)
                        if boot!=self.epoch:
                            result={'boot_error':'Guest boot changed'};command=None
                    if command is not None:
                        if command.startswith('bridge epoch init '):
                            if self.epoch=='0'*32:self.epoch=command.split()[-1]
                            result={'boot_id':self.epoch}
                        elif command=='bridge hardware caps':
                            if getattr(self,'drop_before_caps',False):break
                            if hasattr(self,'partial_caps'):
                                c.sendall(f'BRIDGE_BEGIN {token}\n{self.partial_caps}'.encode());break
                            result={'hardware_api':1,'boot_guard':True,'logs_api':1,'boot_id':self.epoch,'power_api':1,'power':{'graceful_quiescence':True,'reset':True,'power_off':False}}
                            if hasattr(self,'snapshot'):
                                result.update(app_snapshot_api=1,app_snapshot=self.snapshot)
                            if hasattr(self,'caps_override'):result=self.caps_override
                        elif command=='bridge job caps':
                            if getattr(self,'drop_before_jobs',False):break
                            result={'job_api':2}
                        elif command=='bridge ui caps':result={'ui_api':1,'apps_api':1,'boot_id':self.epoch}
                        elif command=='bridge stats':result={'process_count':7}
                        elif command.startswith('thermal '):result={'available':True,'mode':command.split(' ',1)[1],'latest':{'pkg_c':81}}
                        elif command.startswith(('bridge hardware recovery-panic ','bridge hardware recovery-panic-previous ')):
                            previous=command.startswith('bridge hardware recovery-panic-previous ')
                            offset,count=map(int,command.split()[-2:]);payload=getattr(self,'previous_panic_packet' if previous else 'panic_packet',b'')
                            if not payload:result={'recovery_panic_error':'No validated panic record'}
                            else:
                                result={'recovery_panic_api':1,'sequence':2 if previous else 3,'bytes':len(payload),'crc32':zlib.crc32(payload),
                                        'offset':offset,'hex':payload[offset:offset+count].hex()}
                                if getattr(self,'corrupt_panic',False) and count:result['hex']='00'*count
                        elif command.startswith('bridge hardware power '):
                            _,_,_,request,verb,boot,*extra=command.split()
                            self.power_trial=extra[0] if extra else None
                            if boot!=self.epoch:result={'boot_error':'Guest boot changed'}
                            else:
                                if verb in ('shutdown','restart') and request not in self.power_requests:
                                    self.power_requests[request]='ready';self.power_effects+=1
                                if self.power_drop and verb in ('shutdown','restart'):
                                    self.power_drop=False;break
                                result={'power_api':1,'request_id':request,'operation':verb,'state':self.power_requests.get(request,'missing'),'error':-95 if verb=='commit' else 0}
                                if verb in ('active','cancel_active','force_active'):
                                    active=next(iter(self.power_requests),None)
                                    result['active_request_id']=active;result['state']=self.power_requests.get(active,'none')
                        elif command.startswith('bridge hardware logs '):result={'logs_api':1,'lines':['hello "world"'],'next_cursor':2,'dropped_lines':1,'more':False}
                        elif command.startswith('bridge presence'):
                            verb=command[len('bridge presence'):].strip()
                            if verb.startswith('beat '):self.presence='connected'
                            elif verb=='detach':self.presence='hidden'
                            result={'presence_api':1,'state':getattr(self,'presence','hidden')}
                        elif command=='effect':self.effects+=1;break
                        else:result={'reply':command}
                    response=f'BRIDGE_BEGIN {token}\n{json.dumps(result)}\nBRIDGE_END {token}\n'.encode()
                    try:
                        for i in range(0,len(response),7):c.sendall(response[i:i+7])
                    except OSError:break
                f.close()
    def close(self):
        self.stop=True;self.listener.close();self.thread.join(3)

class HardwareTests(unittest.TestCase):
    def setUp(self):
        self.bridge_activity = self.enterContext(patch('hardware.post_bridge_activity'))
        self.tmp=tempfile.TemporaryDirectory();self.endpoint=Endpoint();self.hardware=Hardware(self.tmp.name)
    def tearDown(self):self.endpoint.close();self.tmp.cleanup()
    def attach(self):return self.hardware.attach('127.0.0.1',self.endpoint.port,auth_mode='legacy')['session']
    def test_named_session_reports_operation_lifecycle_without_guest_data(self):
        with patch('mc_activity.post_activity') as post:
            attached = self.hardware.attach('127.0.0.1', self.endpoint.port, auth_mode='legacy',
                                            name='BG3 profile', machine='rtx', agent='codex')
            session = attached['session']
            self.assertEqual(self.hardware.sessions()['sessions'][0]['session_name'], 'BG3 profile')
            with patch.object(self.hardware, 'guest', return_value={"errno": 5}):
                self.assertEqual(self.hardware.command(session, 'prof start 1000 /private/path'), {'errno': 5})
            self.hardware.detach(session)
        calls = [call.args[0] for call in post.call_args_list]
        self.assertEqual([r['phase'] for r in calls], ['begin', 'end'] * 3)
        self.assertEqual([r['op'] for r in calls[1::2]], ['hw_attach', 'hw_command', 'hw_detach'])
        self.assertTrue(all(r['session_name'] == 'BG3 profile' and r['machine'] == 'rtx' for r in calls))
        self.assertTrue(all(r['session'] == session for r in calls[1:]))
        self.assertEqual(calls[3]['summary'], 'Start kernel profile')
        self.assertFalse(calls[3]['ok'])
        self.assertGreaterEqual(calls[3]['ms'], 0)
        self.assertNotIn('/private/path', json.dumps(calls))

    def test_confirmed_commands_and_jobs_stamp_identified_machine_without_agent_status(self):
        hardware = Hardware(self.tmp.name, presence=False)
        session = hardware.attach('127.0.0.1', self.endpoint.port, auth_mode='legacy',
                                  machine='dell')['session']
        data = hardware.load_session(session)
        self.assertNotIn('agent', data)
        with patch.dict(os.environ, {'MC_MACHINE': 'rtx'}):
            with patch.object(hardware, '_exchange', side_effect=HardwareBootChanged('old boot')):
                with self.assertRaises(HardwareBootChanged):
                    hardware.guest(data, 'audio stats')
            self.bridge_activity.assert_not_called()
            hardware.guest(data, 'bridge presence beat 10')
            self.bridge_activity.assert_not_called()
            with patch.object(hardware, '_exchange', return_value=[{}]), \
                 patch('hardware.time.monotonic', side_effect=[10, 11, 16]):
                hardware.guest(data, 'audio stats')
                hardware.guest(data, 'audio stats')
                hardware.guest(data, 'bridge job commit ' + 'a' * 32)
        self.assertEqual([call.args for call in self.bridge_activity.call_args_list], [('dell',), ('dell',)])

    def test_old_attachment_can_use_explicit_machine_environment(self):
        session = self.attach()
        data = self.hardware.load_session(session)
        with patch.dict(os.environ, {'MC_MACHINE': 'dell'}):
            Hardware(self.tmp.name, presence=False).guest(data, 'audio stats')
        self.bridge_activity.assert_called_once_with('dell')

    def test_missing_session_auth_mode_requires_reattach_before_network(self):
        session = self.attach()
        path = Path(self.tmp.name) / session / 'session.json'
        data = json.loads(path.read_text())
        del data['auth_mode']
        path.write_text(json.dumps(data))
        with patch('hardware.exchange', side_effect=AssertionError('unexpected connection')), patch(
                'hardware.exchange_v3', side_effect=AssertionError('unexpected connection')):
            with self.assertRaisesRegex(ValueError, 'reattach explicitly'):
                self.hardware.load_session(session)
            with self.assertRaisesRegex(ValueError, 'reattach explicitly'):
                self.hardware.guest_batch(data, ['bridge hardware caps'])

    def test_recovery_panic_verified_and_exclusive(self):
        session=self.attach();self.endpoint.panic_packet=bytes(range(256))*5
        path=Path(self.tmp.name)/'packet.bin';result=self.hardware.recovery_panic(session,path)
        self.assertEqual(path.read_bytes(),self.endpoint.panic_packet);self.assertEqual(result['sequence'],3)
        self.endpoint.previous_panic_packet=b'previous crash'
        previous=Path(self.tmp.name)/'previous.bin';old=self.hardware.recovery_panic(session,previous,previous=True)
        self.assertEqual(old['sequence'],2);self.assertEqual(previous.read_bytes(),self.endpoint.previous_panic_packet)
        with self.assertRaises(FileExistsError):self.hardware.recovery_panic(session,path)
        self.endpoint.corrupt_panic=True;bad=Path(self.tmp.name)/'bad.bin'
        with self.assertRaisesRegex(RuntimeError,'checksum'):self.hardware.recovery_panic(session,bad)
        self.assertFalse(bad.exists())
        self.endpoint.epoch='e'*32
        with self.assertRaises(HardwareBootChanged):self.hardware.recovery_panic(session,Path(self.tmp.name)/'stale.bin')
    def test_hardware_does_not_need_vm_or_qmp(self):
        with patch('common.process_identity',side_effect=AssertionError('No VM process')):
            session=self.attach();doctor=self.hardware.doctor(session)
            self.assertTrue(doctor['reachable']);self.assertTrue(doctor['identity_matches'])
            self.assertFalse(doctor['capabilities']['qmp']);self.assertFalse(doctor['capabilities']['panic_transport'])
            self.assertTrue(doctor['capabilities']['command_jobs']);self.assertTrue(doctor['capabilities']['semantic_windows'])
            self.assertEqual(self.hardware.stats(session)['process_count'],7)
            logs=self.hardware.logs(session);self.assertEqual(logs['next_cursor'],2);self.assertEqual(logs['dropped_lines'],1)
    def test_thermal_is_read_only_and_selects_mode(self):
        session=self.attach()
        r=self.hardware.thermal(session);self.assertEqual(r['mode'],'status');self.assertEqual(r['latest']['pkg_c'],81);self.assertNotIn('power',r)
        self.assertEqual(self.hardware.thermal(session,history=True)['mode'],'history')
        self.assertEqual(self.hardware.thermal(session,graph=True)['mode'],'graph')
        r=self.hardware.thermal(session,power=True);self.assertEqual(r['power']['mode'],'power')
        with self.assertRaises(ValueError):self.hardware.thermal(session,history=True,graph=True)
        with self.assertRaises(ValueError):self.hardware.thermal(session,history=1)
        self.assertFalse(any(c.endswith('thermal reset') for c in self.endpoint.commands))
    def test_snapshot_support_does_not_imply_snapshot_readiness(self):
        session=self.attach()
        self.assertFalse(self.hardware.doctor(session)['capabilities']['ram_application_snapshot'])
        self.endpoint.snapshot={'configured':False,'ready':False,'source_closed':False,'bytes':0,'error':0,'source':''}
        doctor=self.hardware.doctor(session)
        self.assertTrue(doctor['capabilities']['ram_application_snapshot'])
        self.assertFalse(doctor['guest']['app_snapshot']['ready'])
        self.endpoint.snapshot={'configured':True,'ready':True,'source_closed':True,'bytes':262602752,'error':0,'source':'/media/usb/APPS.BRK'}
        doctor=self.hardware.doctor(session)
        self.assertEqual(doctor['guest']['app_snapshot'],self.endpoint.snapshot)

    def test_doctor_distinguishes_local_lock_and_connect_failure(self):
        session=self.attach();count=len(self.endpoint.commands)
        @contextmanager
        def locked(_session):
            raise TimeoutError('local lock busy')
            yield
        with patch.object(self.hardware,'session_lock',locked):
            result=self.hardware.doctor(session)
        self.assertIsNone(result['reachable']);self.assertIsNone(result['identity_matches'])
        self.assertEqual(result['probe_stage'],'local_lock');self.assertEqual(len(self.endpoint.commands),count)
        with patch('guest_transport.socket.create_connection',side_effect=OSError(errno.EHOSTUNREACH,'unreachable')):
            result=self.hardware.doctor(session)
        self.assertFalse(result['reachable']);self.assertIsNone(result['identity_matches'])
        self.assertEqual(result['probe_stage'],'connecting');self.assertEqual(result['errno'],errno.EHOSTUNREACH)

    def test_input_maps_actions_to_inject_and_stops_at_refusal(self):
        sent=[]
        @contextmanager
        def locked(_session):yield {'session':'s'}
        def guest(_data,command,**_):
            sent.append(command)
            return {'reply':'unknown command' if command.startswith('inject key') else 'inject: ok'}
        with patch.object(self.hardware,'session_lock',locked),patch.object(self.hardware,'guest',guest):
            r=self.hardware.input('s',[{'type':'move','x':10,'y':20},{'type':'type','text':'Hi'},{'type':'combo','keys':'ctrl+a'},
                                       {'type':'key','scancode':28},{'type':'sleep','ms':5}])
        self.assertEqual(sent,['inject move 10 20','inject type Hi','inject combo ctrl+a','inject key 28'])
        self.assertEqual((r['completed'],r['requested']),(3,5));self.assertFalse(r['results'][-1]['ok'])
        sent.clear()
        with patch.object(self.hardware,'session_lock',locked),patch.object(self.hardware,'guest',guest):
            r=self.hardware.input('s',[{'type':'button','button':'right','action':'click'},{'type':'button','button':'middle','action':'down'},
                                       {'type':'rel','dx':-25,'dy':40},{'type':'button','button':'middle','action':'up'},
                                       {'type':'keydown','scancode':0x80}])
        self.assertEqual(sent,['inject button 1 down','inject button 1 up','inject button 2 down','inject rel -25 40',
                               'inject button 2 up','inject keydown 128'])
        for bad in ([{'type':'button','button':'side'}],[{'type':'button','button':'left','action':'hold'}],
                    [{'type':'rel','dx':5000,'dy':0}],[{'type':'rel','dx':1}],[{'type':'key','scancode':256}]):
            with self.assertRaises(ValueError):self.hardware.input('s',bad)
        for bad in ([],[{'type':'warp'}],[{'type':'move','x':-1,'y':0}],[{'type':'type','text':'a\nb'}],
                    [{'type':'combo','keys':'a+ctrl'}],[{'type':'click','x':True,'y':1}],[{'type':'sleep','ms':10000}]):
            with self.assertRaises(ValueError):self.hardware.input('s',bad)

    def test_doctor_rejects_unverified_capabilities(self):
        session=self.attach()
        for caps in ({'reply':'unsupported'}, {'hardware_api':1,'boot_guard':False,'boot_id':self.endpoint.epoch},
                     *({'hardware_api':1,'boot_guard':True,'boot_id':boot} for boot in ('','junk','0'*32,'A'*32)),
                     {'hardware_api':True,'boot_guard':True,'boot_id':self.endpoint.epoch}):
            with self.subTest(caps=caps):
                self.endpoint.caps_override=caps
                result=self.hardware.doctor(session)
                self.assertTrue(result['reachable']);self.assertIsNone(result['identity_matches'])
                self.assertEqual(result['probe_stage'],'invalid_capabilities')
        self.endpoint.caps_override={'hardware_api':1,'boot_guard':True,'boot_id':'b'*32}
        result=self.hardware.doctor(session)
        self.assertTrue(result['reachable']);self.assertFalse(result['identity_matches'])

    def test_doctor_keeps_identity_evidence_when_later_frame_is_lost(self):
        session=self.attach();self.endpoint.drop_before_jobs=True
        result=self.hardware.doctor(session)
        self.assertTrue(result['reachable']);self.assertTrue(result['identity_matches'])
        self.assertEqual(result['completed_frames'],1);self.assertEqual(result['probe_stage'],'frame_complete')
        self.endpoint.caps_override={'hardware_api':1,'boot_guard':True,'boot_id':'b'*32}
        result=self.hardware.doctor(session)
        self.assertTrue(result['reachable']);self.assertFalse(result['identity_matches'])
        self.endpoint.drop_before_jobs=False;self.endpoint.drop_before_caps=True
        result=self.hardware.doctor(session)
        self.assertTrue(result['reachable']);self.assertIsNone(result['identity_matches'])
        self.assertEqual(result['completed_frames'],0)

    def test_doctor_reports_incomplete_frame(self):
        session=self.attach();self.endpoint.partial_caps='{"hardware_api":1'
        result=self.hardware.doctor(session)
        self.assertTrue(result['reachable']);self.assertIsNone(result['identity_matches'])
        self.assertEqual(result['probe_stage'],'frame_started');self.assertEqual(result['completed_frames'],0)

    def test_reboot_blocks_commands_and_preserves_old_session(self):
        session=self.attach();old=self.hardware.load_session(session)['guest_boot_id'];self.endpoint.epoch='b'*32
        with self.assertRaises(HardwareBootChanged):self.hardware.stats(session)
        doctor=self.hardware.doctor(session);self.assertTrue(doctor['reachable']);self.assertFalse(doctor['identity_matches'])
        self.assertEqual(self.hardware.load_session(session)['guest_boot_id'],old)
        fresh=self.attach();self.assertNotEqual(fresh,session);self.assertEqual(self.hardware.stats(fresh)['process_count'],7)
    def test_unknown_delivery_is_not_replayed(self):
        session=self.attach()
        with self.assertRaises(TimeoutError):self.hardware.command(session,'effect')
        self.assertEqual(self.endpoint.effects,1)
    def test_persisted_session_can_reconnect_without_scan(self):
        session=self.attach();count=len(self.endpoint.commands)
        other=Hardware(self.tmp.name);rows=other.sessions()['sessions'];self.assertEqual(len(self.endpoint.commands),count)
        self.assertEqual(rows[0]['session'],session);self.assertEqual(other.stats(session)['process_count'],7)
    def test_input_validation_happens_before_connection(self):
        for host,port in [('localhost',1234),('0.0.0.0',1234),('224.0.0.1',1234),('127.0.0.1',0),('127.0.0.1',True)]:
            with self.subTest(host=host,port=port),self.assertRaises(ValueError):self.hardware.attach(host,port)
        session=self.attach();count=len(self.endpoint.commands)
        for command in ['x\ny','x\0y','x'*175]:
            with self.assertRaises(ValueError):self.hardware.command(session,command)
        for cursor,limit in [(True,64),(-1,64),(0,65)]:
            with self.assertRaises(ValueError):self.hardware.logs(session,cursor,limit)
        self.assertEqual(len(self.endpoint.commands),count)
    def test_frame_window_options_validated_before_connection(self):
        session=self.attach();count=len(self.endpoint.commands)
        ref={'window_id':1,'incarnation':'5','session_generation':'g','guest_boot_id':'a'*32}
        for kwargs in [{'action':'put','cursor':True},{'action':'frame','window_area':'buffer'},
                       {'action':'frame','window_area':'buffer','window':ref,'cursor':True},
                       {'action':'frame','window_area':'nope','window':ref},{'action':'frame','cursor':1},
                       {'action':'frame','window':{'window_id':1}}]:
            with self.subTest(kwargs=kwargs),self.assertRaises(ValueError):
                self.hardware.transfer(session,'c'*32,key_file='k',output=self.tmp.name+'/o',**kwargs)
        self.assertEqual(len(self.endpoint.commands),count)
    def test_window_rectangles_from_snapshot(self):
        from window_crop import find_window,window_rect
        row={'window_id':2,'incarnation':'9','x':100,'y':50,'width':800,'height':600,'outer_width':804,'outer_height':640,
             'visible':True,'minimized':False}
        listing={'generation':'g','guest_boot_id':'a'*32,'windows':[row]}
        ref={'window_id':2,'incarnation':'9','session_generation':'g','guest_boot_id':'a'*32}
        self.assertIs(find_window(listing,ref),row)
        self.assertEqual(window_rect(row,'frame'),(100,50,804,640))
        self.assertEqual(window_rect(row,'client'),(102,88,800,600))
        for bad in [{**ref,'incarnation':'8'},{**ref,'guest_boot_id':'b'*32},{**ref,'session_generation':'h'}]:
            with self.subTest(bad=bad),self.assertRaises(ValueError):find_window(listing,bad)
        with self.assertRaises(ValueError):window_rect({**row,'minimized':True},'frame')
    def test_existing_job_boot_envelope_is_not_expanded(self):
        session=self.attach();data=self.hardware.load_session(session);command='bridge job put '+'a'*32+' 0 '+'00'*64+' '+data['guest_boot_id']
        self.assertEqual(self.hardware.guarded(data,command),command)
        self.assertEqual(self.hardware.guarded(data,'bridge stats'),'bridge guard '+data['guest_boot_id']+' bridge stats')
    def test_hardware_power_status_and_manual_commit(self):
        session=self.attach();request='1'*32
        caps=self.hardware.doctor(session)['capabilities'];self.assertTrue(caps['hardware_power']);self.assertFalse(caps['power']['power_off'])
        self.assertEqual(self.hardware.power(session,request,'shutdown')['state'],'ready')
        self.assertEqual(self.hardware.power(session,request,'status')['state'],'ready')
        self.assertEqual(self.hardware.power(session,request,'commit')['error'],-95)
        self.assertEqual(self.endpoint.power_effects,1)
    def test_force_apps_reuses_the_shutdown_request_identity(self):
        session=self.attach();request='1'*32
        self.hardware.power(session,request,'restart')
        result=self.hardware.power(session,request,'force_apps')
        self.assertEqual((result['request_id'],result['operation']),(request,'force_apps'))
        self.assertEqual(self.endpoint.power_effects,1)
    def test_active_verbs_reach_a_request_whose_id_was_lost(self):
        session=self.attach();lost='3'*32;probe='4'*32
        self.hardware.power(session,lost,'restart')
        for op in ('active','cancel_active','force_active'):
            result=self.hardware.power(session,probe,op)
            self.assertEqual((result['request_id'],result['operation'],result['active_request_id']),(probe,op,lost))
        self.assertEqual(self.endpoint.power_effects,1)
        with self.assertRaises(ValueError):self.hardware.power(session,probe,'cancel_active',force=True)
        # The trial choice rides on a restart only.
        self.hardware.power(session,'ab'*16,'restart',trial='confirm')
        self.assertEqual(self.endpoint.power_trial,'trial=confirm')
        self.hardware.power(session,'cd'*16,'restart')
        self.assertIsNone(self.endpoint.power_trial)
        with self.assertRaises(ValueError):self.hardware.power(session,probe,'shutdown',trial='keep')
        with self.assertRaises(ValueError):self.hardware.power(session,probe,'restart',trial='later')
    def test_hardware_power_unknown_delivery_is_recovered_without_replay(self):
        session=self.attach();request='2'*32;self.endpoint.power_drop=True
        with self.assertRaises(TimeoutError):self.hardware.power(session,request,'shutdown')
        self.assertEqual(self.endpoint.power_effects,1)
        self.assertEqual(self.hardware.power(session,request,'status')['state'],'ready')
        self.assertEqual(self.endpoint.power_effects,1)
        self.endpoint.epoch='b'*32
        with self.assertRaises(HardwareBootChanged):self.hardware.power(session,request,'commit')
        self.assertEqual(self.endpoint.power_effects,1)
    def test_hardware_power_validation_and_response_identity(self):
        session=self.attach();count=len(self.endpoint.commands)
        for request,operation in [('short','shutdown'),('1'*32,'invalid'),('1'*32,None)]:
            with self.assertRaises(ValueError):self.hardware.power(session,request,operation)
        self.assertEqual(len(self.endpoint.commands),count)
        from jobs import GuestJobError
        with patch.object(self.hardware,'guest',return_value={'reply':'unsupported'}),self.assertRaises(GuestJobError):
            self.hardware.power(session,'1'*32,'shutdown')

    def test_detach_clears_guest_presence_and_refuses_later_calls(self):
        session=self.attach();self.hardware.command(session,'bridge presence beat 10')
        self.assertEqual(self.endpoint.presence,'connected')
        result=self.hardware.detach(session)
        self.assertEqual(result['guest_presence'],'hidden');self.assertEqual(result['previous_state'],'running')
        self.assertEqual(self.endpoint.presence,'hidden')
        self.assertIn(f'bridge guard {self.endpoint.epoch} bridge presence detach',self.endpoint.commands)
        with self.assertRaisesRegex(RuntimeError,'detached'):self.hardware.stats(session)
        self.assertEqual(self.hardware.detach(session)['previous_state'],'detached')
        self.endpoint.epoch='e'*32
        self.assertEqual(self.hardware.detach(session)['guest_presence'],'boot_changed')
    def test_session_symlinks_rejected(self):
        session=self.attach();file=Path(self.tmp.name)/session/'session.json';backup=file.with_suffix('.saved');file.rename(backup);file.symlink_to(backup)
        with self.assertRaises(ValueError):self.hardware.load_session(session)

if __name__=='__main__':unittest.main()
