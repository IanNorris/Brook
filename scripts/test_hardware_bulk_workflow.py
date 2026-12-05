#!/usr/bin/env python3
"""Recovery semantics: a lost reply must never cause a second guest launch."""
import hashlib,io,json,struct,subprocess,sys,tempfile,unittest
from contextlib import nullcontext
from pathlib import Path
from unittest.mock import patch
ROOT=Path(__file__).resolve().parents[1];sys.path[:0]=[str(ROOT/'tools'),str(ROOT/'tools/vm_bridge')]
from hardware import Hardware
from hardware_bulk_workflow import BulkRun, describe_frame, frame_helper_actions
from hardware_bulk_protocol import upload
class Bridge:
    def __init__(self):self.launches=[];self.done=False;self.result={};self.matches=True;self.bulk=1;self.capture=1
    def load_session(self,session):return {'auth_mode':'legacy','guest_boot_id':'a'*32,'host':'127.0.0.1'}
    def doctor(self,session):return {'probe_stage':'verified','reachable':True,'identity_matches':self.matches,'guest':{'bulk_helper_api':self.bulk,'completed_frame_copy_api':self.capture}}
    def guest_run(self,session,request,argv,**kwargs):self.launches.append((request,argv))
    def job(self,session,request,**kwargs):
        assert request==self.launches[0][0]
        if self.done:return {'state':'completed','exit':{'code':0},'stdout':{'text':'HWBULK_COMPLETED '+json.dumps(self.result)+'\n'}}
        return {'state':'running','stdout':{'text':'HWBULK_LISTENING bulk_api=1\n'}}

class CaptureBridge(Bridge):
    def __init__(self, transfer_root):
        super().__init__()
        self.transfer_root = transfer_root
        self.staging = None
        self.cleanup = None
        self.replace_before_cleanup = False
        self.observed_complete = False
        self.stale_boot = False
        self.producer_polls = 0

    def guest_run(self, session, request, argv, **kwargs):
        super().guest_run(session, request, argv, **kwargs)
        if self.staging is None:
            assert argv[:2] == ['/nix/profile/bin/python3', '-c']
            assert argv[4] == '/data/.brook-transfer'
            assert kwargs['uid'] == 0
            result = subprocess.run([sys.executable, *argv[1:4], self.transfer_root, *argv[5:]],
                                    capture_output=True, text=True, check=False)
            self.staging = {
                'session': session, 'operation_id': request,
                'guest_boot_id': ('b' if self.stale_boot else 'a') * 32,
                'state': 'completed', 'exit': {'code': result.returncode},
                'stdout': {'text': result.stdout}, 'stderr': {'text': result.stderr}
            }
        elif argv[0] == '/nix/profile/bin/python3':
            assert self.done and kwargs['uid'] == 0
            assert argv[3] == '/data/.brook-transfer'
            if self.replace_before_cleanup:
                artifact = self.transfer_root / argv[4]
                artifact.rename(artifact.with_suffix('.original'))
                artifact.write_bytes(b'replacement')
            result = subprocess.run([sys.executable, *argv[1:3], self.transfer_root, *argv[4:]],
                                    capture_output=True, text=True, check=False)
            self.cleanup = {
                'session': session, 'operation_id': request, 'guest_boot_id': 'a' * 32,
                'state': 'completed', 'exit': {'code': result.returncode},
                'stderr': {'text': result.stderr}
            }
        else:
            assert self.observed_complete and self.staging['exit']['code'] == 0

    def job(self, session, request, **kwargs):
        if request == self.staging['operation_id']:
            self.producer_polls += 1
            if self.producer_polls == 1:
                # A leader can exit while a tagged descendant or an output
                # stream is still live. A visible exit field is insufficient.
                return {**self.staging, 'state': 'running'}
            self.observed_complete = True
            return self.staging
        if self.cleanup and request == self.cleanup['operation_id']:
            return self.cleanup
        if self.done:
            return {'state': 'completed', 'exit': {'code': 0},
                    'stdout': {'text': 'HWBULK_COMPLETED ' + json.dumps(self.result) + '\n'}}
        return {'state': 'running', 'stdout': {'text': 'HWBULK_LISTENING bulk_api=1\n'}}


class Tests(unittest.TestCase):
    def setUp(self):
        self.tmp=tempfile.TemporaryDirectory();self.addCleanup(self.tmp.cleanup);self.root=Path(self.tmp.name)
        self.source=self.root/'source';self.source.write_bytes(b'abc');self.key=self.root/'key';self.key.write_text('b'*32);self.bridge=Bridge()
    def upload(self,host,port,key,boot,tx,source):
        self.bridge.result={'state':'completed','transaction_id':tx,'action':'put','bytes':3,'sha256':hashlib.sha256(b'abc').hexdigest(),'guest_path':'/data/.brook-transfer/'+tx+'.bin'}
        self.bridge.done=True;return self.bridge.result
    def run_put(self,out='result'):
        return BulkRun(self.bridge,self.root/out).execute('session',self.key,'put',self.source,request_id='c'*32)
    def test_success_receipts_are_small_metadata(self):
        with patch('hardware_bulk_workflow.upload',self.upload):r=self.run_put()
        self.assertEqual(r['state'],'completed');self.assertEqual(len(self.bridge.launches),1)
        self.assertLess(len(json.dumps(r)),4096)
        self.assertNotIn('base64',json.dumps(r))
    def test_lost_final_reply_observes_same_job_never_redispatches(self):
        def lost(*args):self.upload(*args);raise ConnectionError('lost final reply')
        with patch('hardware_bulk_workflow.upload',lost),self.assertRaises(ConnectionError):self.run_put()
        r=json.loads((self.root/'result/receipt.json').read_text())
        self.assertEqual(r['state'],'needs_inspection');self.assertEqual(r['job_observation']['state'],'completed')
        self.assertEqual(len(self.bridge.launches),1)
        with self.assertRaises(FileExistsError):self.run_put()
        self.assertEqual(len(self.bridge.launches),1)
    def test_guest_receipt_mismatch_rejected(self):
        def mismatch(*args):r=dict(self.upload(*args));self.bridge.result['sha256']='0'*64;return r
        with patch('hardware_bulk_workflow.upload',mismatch),self.assertRaisesRegex(RuntimeError,'receipt mismatch'):self.run_put()
        self.assertEqual(len(self.bridge.launches),1)
    def test_stale_boot_prevents_launch(self):
        self.bridge.matches=False
        with self.assertRaises(RuntimeError):self.run_put()
        self.assertEqual(self.bridge.launches,[])
    def test_absent_helper_prevents_launch(self):
        self.bridge.bulk=0
        with self.assertRaises(RuntimeError):self.run_put()
        self.assertEqual(self.bridge.launches,[])
    def test_invalid_pacing_prevents_guest_launch(self):
        for rate in (0, -1, True, 1 << 31):
            with self.subTest(rate=rate), self.assertRaises(ValueError):
                BulkRun(self.bridge,self.root/'result').execute('session',self.key,'put',self.source,pace_bytes_per_second=rate)
        with self.assertRaises(ValueError):
            BulkRun(self.bridge,self.root/'result').execute('session',self.key,'frame',pace_bytes_per_second=16000000)
        self.assertEqual(self.bridge.launches,[])
    @patch('hardware_bulk_protocol.sys.platform','linux')
    @patch('hardware_bulk_protocol.platform.machine',return_value='x86_64')
    def test_pacing_reaches_upload(self,_machine):
        def paced(*args,**kwargs):
            self.assertEqual(kwargs,{'pace_bytes_per_second':16000000})
            return self.upload(*args)
        with patch('hardware_bulk_workflow.upload',paced):
            result=BulkRun(self.bridge,self.root/'result').execute('session',self.key,'put',self.source,pace_bytes_per_second=16000000)
        self.assertEqual(result['state'],'completed')
    @patch('hardware_bulk_protocol.sys.platform','linux')
    @patch('hardware_bulk_protocol.platform.machine',return_value='x86_64')
    @patch('hardware_bulk_protocol.relay_client.require_direct_permission')
    def test_upload_pacing_socket_option_and_failure(self,_permission,_machine):
        class Connection:
            def __init__(self,fail=False):self.options=[];self.writes=[];self.fail=fail
            def __enter__(self):return self
            def __exit__(self,*args):pass
            def settimeout(self,value):pass
            def setsockopt(self,level,option,value):
                self.options.append((level,option,value))
                if self.fail:raise OSError('injected unsupported pacing')
            def sendall(self,data):self.writes.append(data)
        import socket
        for rate in (None,16000000):
            connection=Connection()
            with patch('hardware_bulk_protocol.socket.create_connection',return_value=connection), \
                 patch('hardware_bulk_protocol.authenticate') as auth, \
                 patch('hardware_bulk_protocol.line',return_value={'state':'staged','published':False}):
                upload('127.0.0.1',1236,'a'*32,'b'*32,'c'*32,self.source,False,pace_bytes_per_second=rate)
            auth.assert_called_once()
            self.assertEqual(connection.options, [] if rate is None else [(socket.SOL_SOCKET,getattr(socket,'SO_MAX_PACING_RATE',47),rate)])
        connection=Connection(fail=True)
        with patch('hardware_bulk_protocol.socket.create_connection',return_value=connection), \
             patch('hardware_bulk_protocol.authenticate') as auth, self.assertRaises(OSError):
            upload('127.0.0.1',1236,'a'*32,'b'*32,'c'*32,self.source,False,pace_bytes_per_second=16000000)
        auth.assert_not_called();self.assertEqual(connection.writes,[])
    def test_absent_capture_prevents_launch(self):
        self.bridge.capture=0
        with self.assertRaises(RuntimeError):BulkRun(self.bridge,self.root/'result').execute('session',self.key,'frame')
        self.assertEqual(self.bridge.launches,[])
    def test_disk_published_sync_failure_preserves_guest_receipt(self):
        identity={'sectors':1,'logical_sector_bytes':512,'physical_sector_bytes':512,'port':0,'model':'test','serial':'test'}
        def fail(host,port,key,boot,tx,path,expected,max_bytes,event):
            event('guest_receipt',{'state':'completed','transaction_id':tx,'sha256':'1'*64})
            event('published',{'artifact_path':str(path)})
            event('published_durability_uncertain',{'artifact_path':str(path)})
            raise OSError('directory sync failed')
        with patch('hardware_bulk_workflow.disk_download',fail),self.assertRaises(OSError):
            BulkRun(self.bridge,self.root/'result').execute('session',self.key,'disk',disk_identity=identity,max_bytes=512)
        receipt=json.loads((self.root/'result/receipt.json').read_text())
        self.assertEqual(receipt['state'],'published_needs_inspection')
        self.assertEqual(receipt['disk_guest_receipt']['sha256'],'1'*64)
        self.assertEqual(receipt['last_stage'],'disk_published_durability_uncertain')
        self.assertEqual(len(self.bridge.launches),1)
    def test_oversize_source_prevents_launch(self):
        with self.source.open('wb') as f:f.truncate(1024**3+1)
        with self.assertRaises(ValueError):self.run_put()
        self.assertEqual(self.bridge.launches,[])
    def frame_download(self,host,port,key,boot,tx,path,action):
        raw=bytes([0,0,255,255,255,0,0,255]);Path(path).write_bytes(raw)
        self.bridge.result={'state':'completed','transaction_id':tx,'action':action,'bytes':len(raw),'sha256':hashlib.sha256(raw).hexdigest(),'guest_path':None}
        self.bridge.done=True
        return {**self.bridge.result,'artifact_path':str(path),'payload':{'width':2,'height':1,'format':1}}
    def test_frame_defaults_to_verified_png_without_raw_disk_copy(self):
        with patch('hardware_bulk_workflow.download',self.frame_download):
            r=BulkRun(self.bridge,self.root/'frame').execute('session',self.key,'frame')
        self.assertEqual(r['state'],'completed');self.assertTrue(Path(r['artifact_path']).is_file())
        self.assertFalse((self.root/'frame/artifact.bin').exists());self.assertIsNone(r['transfer']['raw_artifact_path'])
        self.assertEqual(hashlib.sha256(Path(r['artifact_path']).read_bytes()).hexdigest(),r['artifact_sha256'])
    def test_rtx_desktop_receiver_uses_framez_under_the_same_boot_and_job_id(self):
        expected_boot, request = "a" * 32, "b" * 32
        for machine, bulk, actions in (("rtx", 1, None), ("rtx", 1, ["framez"]), ("test-rtx", 0, ["framez"])):
            with self.subTest(machine=machine, bulk=bulk, actions=actions):
                self.bridge.launches.clear()
                self.bridge.done = False
                guest = {"completed_frame_copy_api": 1, "bulk_helper_api": bulk}
                if actions is not None:
                    guest["frame_helper_actions"] = actions
                doctor = {"probe_stage": "verified", "reachable": True, "identity_matches": True, "guest": guest}
                data = {**self.bridge.load_session("session"), "machine": machine}
                with tempfile.TemporaryDirectory(dir=self.root) as temp, \
                        patch.object(self.bridge, "doctor", return_value=doctor), \
                        patch.object(self.bridge, "load_session", return_value=data), \
                        patch("hardware_bulk_workflow.download", side_effect=self.frame_download) as download:
                    result = BulkRun(self.bridge, Path(temp) / "new").execute(
                        "session", self.key, "frame", request_id=request)
                    self.assertEqual((result["requested_action"], result["action"]), ("frame", "framez"))
                    self.assertEqual(self.bridge.launches, [(request, ["/boot/HWBULKZ.ELF", expected_boot,
                                                                      request, "framez"])])
                    self.assertEqual(download.call_args.args[3:5], (expected_boot, request))
                    self.assertEqual(download.call_args.args[-1], "framez")

    def test_advertised_missing_frame_receiver_refuses_before_job(self):
        doctor = {"probe_stage": "verified", "reachable": True, "identity_matches": True,
                  "guest": {"completed_frame_copy_api": 1, "bulk_helper_api": 1, "frame_helper_actions": []}}
        with patch.object(self.bridge, "doctor", return_value=doctor):
            for action in ("frame", "framez"):
                with self.assertRaisesRegex(RuntimeError, "no installed receiver"):
                    BulkRun(self.bridge, self.root / "result").execute("session", self.key, action)
        self.assertEqual(self.bridge.launches, [])

    def test_doctor_separates_verified_copy_and_installed_receiver(self):
        client = Hardware(self.root / "registry", presence=False)
        boot = "a" * 32
        data = {"guest_boot_id": boot, "machine": "rtx"}
        advertised = {"boot_id": boot, "boot_guard": True, "hardware_api": 1,
                      "completed_frame_copy_api": 1, "bulk_helper_api": 1, "raw_frame_transfer": True}

        def batch(session, commands, timeout, progress, on_reply):
            on_reply(1, advertised)
            return advertised, {"job_api": 2}, {}

        with patch.object(client, "load_session", return_value=data), \
                patch.object(client, "session_lock", side_effect=lambda _: nullcontext(data)), \
                patch.object(client, "activity", side_effect=lambda *_: nullcontext()), \
                patch.object(client, "guest_batch", side_effect=batch):
            result = client.doctor("rtx")
            self.assertTrue(result["identity_matches"])
            self.assertTrue(result["capabilities"]["completed_frame_copy"])
            self.assertFalse(result["capabilities"]["frame_capture"])
            advertised["frame_helper_actions"] = ["framez"]
            advertised["bulk_helper_api"] = 0
            result = client.doctor("rtx")
            self.assertTrue(result["capabilities"]["frame_capture"])
            self.assertFalse(result["capabilities"]["binary_transfer"])
            self.assertEqual(result["capabilities"]["frame_helper_actions"], ["framez"])
            advertised["boot_id"] = "b" * 32
            result = client.doctor("rtx")
            self.assertFalse(result["identity_matches"])
            self.assertFalse(result["capabilities"]["frame_capture"])

    def test_retained_frame_reports_no_live_scanout(self):
        frame = describe_frame({"info_version": 4, "source_kind": 8, "plane": 0, "plane_surface": 0})
        self.assertEqual(frame["source"], "nv-retained")
        self.assertEqual(frame["scanout"], "no-live-scanout")
        self.assertIsNone(frame["scanout_surface"])

    def test_old_put_only_rtx_flag_does_not_prove_a_capture_path(self):
        bits = {"completed_frame_copy_api": 1, "bulk_helper_api": 1, "raw_frame_transfer": True}
        self.assertEqual(frame_helper_actions(bits, "rtx"), ())
        self.assertEqual(frame_helper_actions(bits, "dell"), ("frame",))
        self.assertEqual(frame_helper_actions({**bits, "frame_helper_actions": "framez"}, "dell"), ())
        self.assertEqual(frame_helper_actions({**bits, "frame_helper_actions": ["framez"]}, "rtx"), ("framez",))

    def test_frame_raw_is_explicit_opt_in(self):
        with patch('hardware_bulk_workflow.download',self.frame_download):
            r=BulkRun(self.bridge,self.root/'frame').execute('session',self.key,'frame',keep_raw=True)
        self.assertTrue(Path(r['transfer']['raw_artifact_path']).is_file())
    def provenance_download(self,host,port,key,boot,tx,path,action):
        reply=self.frame_download(host,port,key,boot,tx,path,action)
        reply['payload'].update(info_version=4,source_kind=5,plane=3,plane_surface=0x1c40000,info_flags=1,copy_us=9000)
        return reply
    def test_frame_options_reach_helper_argv_and_provenance_is_named(self):
        with patch('hardware_bulk_workflow.download',self.provenance_download):
            r=BulkRun(self.bridge,self.root/'frame').execute('session',self.key,'frame',request_id='c'*32,
                frame_options={'flags':1})
        self.assertEqual(self.bridge.launches[0][1][-1],'o:1:0:0')
        frame=r['frame'];self.assertEqual((frame['source'],frame['scanout']),('gpu-present','zero-copy'))
        self.assertTrue(frame['cursor_composited']);self.assertEqual(frame['scanout_surface'],'0x1c40000')
    def test_window_buffer_does_not_claim_scanout(self):
        def window_buffer(*args):
            reply=self.frame_download(*args)
            reply['payload'].update(info_version=4,source_kind=7,plane=0,copy_us=12)
            return reply
        with patch('hardware_bulk_workflow.download',window_buffer):
            r=BulkRun(self.bridge,self.root/'window').execute('session',self.key,'frame',
                frame_options={'flags':2,'window_id':4,'incarnation':77})
        self.assertEqual(self.bridge.launches[0][1][-1],'o:2:4:77')
        frame=r['frame']
        self.assertEqual((frame['source'],frame['scanout']),('window-buffer','not-applicable'))
        self.assertIsNone(frame['scanout_surface'])
        self.assertEqual(frame['copy_us'],12)
    def test_old_helper_payload_reports_no_provenance(self):
        with patch('hardware_bulk_workflow.download',self.frame_download):
            r=BulkRun(self.bridge,self.root/'frame').execute('session',self.key,'frame')
        self.assertIsNone(r['frame']['source']);self.assertEqual(len(self.bridge.launches[0][1]),4)
    def test_invalid_frame_options_prevent_launch(self):
        for options in ({'flags':2},{'flags':1,'window_id':3,'incarnation':1},{'flags':8},{'flags':3,'window_id':4,'incarnation':77},
                        {'flags':2,'window_id':300,'incarnation':1}):
            with self.subTest(options=options),self.assertRaises(ValueError):
                BulkRun(self.bridge,self.root/'frame').execute('session',self.key,'frame',frame_options=options)
        with self.assertRaises(ValueError):
            BulkRun(self.bridge,self.root/'put').execute('session',self.key,'put',self.source,frame_options={'flags':1})
        self.assertEqual(self.bridge.launches,[])
    def test_explicit_framez_head_receipt(self):
        advertised = {'frame_helper_actions': ['framez'], 'framez_head_api': 1}
        self.bridge.load_session = lambda _: {'auth_mode': 'v3', 'guest_boot_id': 'a'*32, 'host': 'fake'}
        self.bridge.doctor = lambda _: {
            'probe_stage': 'verified', 'reachable': True, 'identity_matches': True,
            'guest': {'completed_frame_copy_api': 1, **advertised}
        }

        class Wire(io.BytesIO):
            def recv(self, length):
                return self.read(length)

            def settimeout(self, _seconds):
                pass

        raw = bytes((0x11, 0x22, 0x33, 0xff))
        digest = hashlib.sha256(raw).hexdigest()
        payload = {'state': 'payload', 'bytes': len(raw), 'sha256': digest,
                   'width': 1, 'height': 1, 'format': 1, 'info_version': 4,
                   'request_flags': 8, 'info_flags': 16, 'source_kind': 8, 'head': 1}
        done = {'state': 'completed', 'transaction_id': 'c'*32, 'action': 'framez',
                'bytes': len(raw), 'sha256': digest}

        def connect(*_args):
            self.bridge.result = done
            self.bridge.done = True
            return Wire(json.dumps(payload).encode()+b'\n'+struct.pack('<IIB', 4, 4, 0)+raw+
                        json.dumps(done).encode()+b'\n')

        with patch('hardware_bulk_workflow.receiver_key', return_value=object()), \
             patch('hardware_bulk_protocol.connect_receiver', connect), \
             patch('hardware_bulk_protocol.authenticate', lambda connection, *_: connection):
            success = BulkRun(self.bridge, self.root/'head1').execute('session', self.key, 'framez',
                request_id='c'*32, frame_options={'head': 1})
            self.assertEqual(self.bridge.launches[0][1][-1], 'o:8:1:0')
            self.assertEqual(success['requested_head'], 1)
            self.assertEqual(success['frame']['head'], 1)
            self.assertTrue(Path(success['artifact_path']).is_file())

            for name, delta in [
                ('wrong', {'head': 0}), ('implicit', {'request_flags': 0}),
                ('missing', {'head': None}), ('boolean', {'head': True}),
                ('legacy', {'info_version': 3}), ('unproven', {'info_flags': 0}),
                ('fallback', {'source_kind': 1}),
            ]:
                with self.subTest(name=name):
                    self.bridge.launches.clear()
                    self.bridge.done = False
                    original = dict(payload)
                    payload.update(delta)
                    with self.assertRaisesRegex(ValueError, 'did not prove pixels'):
                        BulkRun(self.bridge, self.root/name).execute('session', self.key, 'framez',
                            request_id='c'*32, frame_options={'head': 1})
                    self.assertFalse((self.root/name/'artifact.bin').exists())
                    self.assertFalse((self.root/name/'screenshot.png').exists())
                    payload.update(original)

    def test_head_validation_and_legacy_refuse_before_job(self):
        for action, options, crop in [
            ('frame', {'head': 1}, None), ('framez', {'head': 1}, (0, 0, 1, 1)),
            ('framez', {'head': 1, 'flags': 1}, None), ('framez', {'head': 2}, None),
            ('framez', {'head': True}, None), ('framez', {'head': None}, None),
        ]:
            with self.subTest(options=options), self.assertRaises(ValueError):
                BulkRun(self.bridge, self.root/'head').execute('session', self.key, action,
                    frame_options=options, crop=crop)
        with self.assertRaisesRegex(RuntimeError, 'authenticated v3 session'):
            BulkRun(self.bridge, self.root/'head').execute('session', self.key, 'framez',
                frame_options={'head': 0})
        self.bridge.load_session = lambda _: {'auth_mode': 'v3', 'guest_boot_id': 'a'*32, 'host': 'fake'}
        with patch('hardware_bulk_workflow.receiver_key', return_value=object()), \
             self.assertRaisesRegex(RuntimeError, 'no matched explicit-head'):
            BulkRun(self.bridge, self.root/'head').execute('session', self.key, 'framez',
                frame_options={'head': 0})
        self.assertEqual(self.bridge.launches, [])

    def test_window_crop_is_clipped_and_full_frame_kept(self):
        with patch('hardware_bulk_workflow.download',self.frame_download):
            r=BulkRun(self.bridge,self.root/'frame').execute('session',self.key,'frame',crop=(1,-5,10,10))
        self.assertEqual(r['crop'],{'x':1,'y':0,'width':1,'height':1})
        self.assertTrue(r['artifact_path'].endswith('window.png'));self.assertTrue(Path(r['full_artifact_path']).is_file())
        png=Path(r['artifact_path']).read_bytes();self.assertEqual(png[16:24],(1).to_bytes(4,'big')+(1).to_bytes(4,'big'))
        self.bridge=Bridge()
        with patch('hardware_bulk_workflow.download',self.frame_download),self.assertRaisesRegex(ValueError,'off screen'):
            BulkRun(self.bridge,self.root/'frame2').execute('session',self.key,'frame',crop=(5,5,3,3))

class GuestFileTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.capture = self.root / 'capture with spaces.tar'
        self.capture.write_bytes(b'capture')
        self.transfer_root = self.root / 'first-use-transfer'
        self.key = self.root / 'key'
        self.key.write_text('b' * 32)
        self.bridge = CaptureBridge(self.transfer_root)
        self.output = self.root / 'receipt'
        self.bulk = BulkRun(self.bridge, self.output, sleep=lambda _: None)

    def download(self, host, port, key, boot, tx, path, action):
        source = self.bridge.launches[1][1][-1] + '.bin'
        try:
            contents = (self.transfer_root / source).read_bytes()
        except FileNotFoundError as error:
            raise AssertionError("Receiver started before the capture was staged") from error
        path.write_bytes(contents)
        self.bridge.result = {
            'state': 'completed', 'transaction_id': tx, 'action': action,
            'bytes': len(contents), 'sha256': hashlib.sha256(contents).hexdigest(),
            'guest_path': f'/data/.brook-transfer/{source}'
        }
        self.bridge.done = True
        return {**self.bridge.result, 'artifact_path': str(path)}

    def transfer(self):
        with patch('hardware_bulk_workflow.download', self.download):
            return self.bulk.execute('session', self.key, 'get', guest_file=str(self.capture))

    def test_first_get_creates_directory_waits_for_completion_and_records_producer(self):
        self.assertFalse(self.transfer_root.exists())
        result = self.transfer()
        self.assertEqual(result['state'], 'completed')
        self.assertEqual(self.bridge.producer_polls, 2)
        self.assertEqual(result['producer_job']['operation_id'], result['producer_job_id'])
        self.assertNotEqual(result['producer_job_id'], result['transaction_id'])
        self.assertEqual(Path(result['artifact_path']).read_bytes(), b'capture')
        self.assertEqual(self.capture.read_bytes(), b'capture')
        self.assertEqual(result['guest_cleanup']['state'], 'completed')
        self.assertEqual(list(self.transfer_root.iterdir()), [])

    def test_transfer_failure_keeps_named_staging_copy(self):
        with patch('hardware_bulk_workflow.download', side_effect=ConnectionError('lost reply')):
            with self.assertRaises(ConnectionError):
                self.bulk.execute('session', self.key, 'get', guest_file=str(self.capture))
        receipt = json.loads((self.output / 'receipt.json').read_text())
        staged = self.transfer_root / Path(receipt['guest_artifact_path']).name
        self.assertEqual(staged.read_bytes(), b'capture')
        self.assertIsNone(self.bridge.cleanup)

    def test_cleanup_refuses_replacement_and_preserves_completed_download(self):
        self.bridge.replace_before_cleanup = True
        result = self.transfer()
        self.assertEqual(result['state'], 'completed')
        self.assertEqual(result['guest_cleanup']['state'], 'needs_inspection')
        self.assertEqual(result['guest_cleanup']['job_id'], self.bridge.cleanup['operation_id'])
        self.assertIn('Staged capture was replaced', result['guest_cleanup']['error'])
        staged = self.transfer_root / Path(result['guest_artifact_path']).name
        self.assertEqual(staged.read_bytes(), b'replacement')
        self.assertEqual(Path(result['artifact_path']).read_bytes(), b'capture')

    def test_failed_producer_stops_before_receiver_and_reports_stderr(self):
        self.capture.unlink()
        with self.assertRaisesRegex(RuntimeError, '(?s)Capture staging job failed.*FileNotFoundError'):
            self.transfer()
        self.assertEqual(len(self.bridge.launches), 1)
        receipt = json.loads((self.output / 'receipt.json').read_text())
        self.assertEqual(receipt['last_stage'], 'producer_launch_dispatched')
        self.assertEqual(receipt['job_observation']['operation_id'], receipt['producer_job_id'])
        self.assertIn('producer_job_id', receipt['recovery'])
        self.assertEqual(receipt['producer_job']['exit']['code'], 1)

    def test_existing_transfer_directory_symlink_is_rejected(self):
        self.transfer_root.symlink_to(self.root, target_is_directory=True)
        with self.assertRaisesRegex(RuntimeError, 'Capture staging job failed'):
            self.transfer()
        self.assertEqual(len(self.bridge.launches), 1)
        self.assertEqual(list(self.root.glob('*.bin')), [])

    def test_producer_from_other_boot_does_not_start_receiver(self):
        self.bridge.stale_boot = True
        with self.assertRaisesRegex(RuntimeError, 'different boot or operation'):
            self.transfer()
        self.assertEqual(len(self.bridge.launches), 1)


if __name__=='__main__':unittest.main()
