import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest import mock

import verify_guarded_desktop_candidate as verifier
from bridge_keyless_image import rebuild_keyless_image, require_keyless_disk, require_keyless_image
from stage_clearwater_shell import CLEARWATER_START


@unittest.skipUnless(all(shutil.which(x) for x in ('mformat','mmd','mcopy','mtype','mdir','fsck.fat')),'requires FAT tools')
class VerifyGuardedDesktop(unittest.TestCase):
    def setUp(self):
        self.tmp=tempfile.TemporaryDirectory();self.addCleanup(self.tmp.cleanup);self.root=Path(self.tmp.name)
        self.build=self.root/'build';(self.build/'drivers').mkdir(parents=True)
        self.kernel=b'kernel';(self.build/'BROOK.elf').write_bytes(self.kernel)
        self.cache=''.join(f'{k}:BOOL={v}\n' for k,v in verifier.EXPECTED.items())+'BROOK_SMP_BOOT_TEST_STAGE:STRING=0\n'
        (self.build/'CMakeCache.txt').write_text(self.cache)
        flags={k for k,v in verifier.EXPECTED.items() if v=='ON'}|verifier.DERIVED
        self.commands=[{'file':'/src/'+name,'command':'clang++ -DBROOK_SMP_BOOT_TEST_STAGE=0 '+' '.join('-D'+x+'=1' for x in sorted(flags))} for name in
                       ('kernel.cpp','ahci_readonly.cpp','ahci_system_volume.cpp','guard_checker_runner.cpp','shutdown.cpp','intel_bdw_ioctl.cpp')]
        (self.build/'compile_commands.json').write_text(json.dumps(self.commands))
        self.module=b'module';(self.build/'drivers/xhci.mod').write_bytes(self.module)
        self.candidate=self.root/'candidate';self.candidate.mkdir();(self.candidate/'kernel.elf').write_bytes(self.kernel)
        self.image=self.candidate/'INITRD.IMG'
        with self.image.open('wb') as f:f.truncate(8*1024*1024)
        subprocess.run(['mformat','-i',str(self.image),'::'],check=True)
        for name in ('ETC','BOOT','DRIVERS'):subprocess.run(['mmd','-i',str(self.image),'::/'+name],check=True)
        self.fat=b'fat-checker';self.ext=b'ext2-checker'
        values={'ETC/ahci-write-target':b'target\n',
                'ETC/ahci-boot-volume':b'BRKESP1\n'+b'01'*16+b'\n'+b'02'*16+b'\n2048,1000\n',
                'ETC/ahci-data-volume':b'BRKDATA1\n'+b'01'*16+b'\n'+b'03'*16+b'\n4000,2000\n'+b'04'*16+b'\n',
                'BOOT/FATFSCK.ELF':self.fat,'BOOT/E2FSCK.ELF':self.ext,
                'BOOT/INIT.RC':b'set wm\n','DRIVERS/xhci.mod':self.module}
        for name,data in values.items():self.copy(name,data)
        self.source=self.root/'source.img';self.ref=self.root/'reference.img'
        shutil.copyfile(self.image,self.source);shutil.copyfile(self.image,self.ref)
    def copy(self,name,data):
        subprocess.run(['mcopy','-o','-i',str(self.image),'-','::/'+name],input=data,check=True)
    def check(self, allow_gpu_submission_timing=False, allow_vulkan_desktop=False, allow_vulkan_partial=False, allow_gpu_blocked_recovery_test=False, expected_gpu_provider=None, allow_gpu_source_trace=False, allow_vulkan_async_partial=False, allow_dell_bcs_present=False, allow_irq_signal_probe=False, allow_hidden_kernel_console=False, **kwargs):
        with mock.patch.object(verifier,'CHECKER_SHA',hashlib.sha256(self.fat).hexdigest()), \
             mock.patch.object(verifier,'E2FSCK_SHA',hashlib.sha256(self.ext).hexdigest()), \
             mock.patch.object(verifier,'module_version',return_value=65):
            return verifier.verify(self.candidate,self.source,self.ref,self.build,verifier.sha(self.kernel),
                                   verifier.sha(self.source.read_bytes()),verifier.sha(self.ref.read_bytes()),65,
                                   allow_gpu_submission_timing=allow_gpu_submission_timing,allow_vulkan_desktop=allow_vulkan_desktop,
                                   expected_vulkan_supervisor=verifier.sha(b'\x7fELF-sup'),expected_vulkan_renderer=verifier.sha(b'\x7fELF-render'),
                                   allow_vulkan_partial=allow_vulkan_partial,allow_gpu_blocked_recovery_test=allow_gpu_blocked_recovery_test,
                                   expected_gpu_provider=expected_gpu_provider,allow_gpu_source_trace=allow_gpu_source_trace,
                                   allow_vulkan_async_partial=allow_vulkan_async_partial,allow_dell_bcs_present=allow_dell_bcs_present,
                                   allow_irq_signal_probe=allow_irq_signal_probe,allow_hidden_kernel_console=allow_hidden_kernel_console, **kwargs)
    def test_irq_signal_probe_requires_exact_opt_in(self):
        with self.assertRaisesRegex(ValueError, 'Missing or invalid opt-in irq-signal-probe'):
            self.check(allow_irq_signal_probe=True)
        self.copy('ETC/irq-signal-probe', b'bad\n')
        with self.assertRaisesRegex(ValueError, 'Missing or invalid opt-in irq-signal-probe'):
            self.check(allow_irq_signal_probe=True)
        self.copy('ETC/irq-signal-probe', b'1\n')
        with self.assertRaisesRegex(ValueError, 'Unexpected opt-in irq-signal-probe'):
            self.check()
        self.assertEqual(self.check(allow_irq_signal_probe=True)['module_abi'], 65)
    def test_hidden_kernel_console_requires_exact_opt_in(self):
        self.copy('BOOT/INIT.RC',b'set wm\nkconsole\n')
        shutil.copyfile(self.image,self.source);shutil.copyfile(self.image,self.ref)
        self.copy('BOOT/INIT.RC',b'set wm\n')
        with self.assertRaisesRegex(ValueError,'startup script mismatch'):self.check()
        with self.assertRaisesRegex(ValueError,'shortcut mismatch'):self.check(allow_hidden_kernel_console=True)
        subprocess.run(['mmd','-i',str(self.image),'::/BOOT/SHORTCUTS'],check=True)
        self.copy(verifier.KERNEL_CONSOLE_SHORTCUT_PATH,b'# title: other\n')
        with self.assertRaisesRegex(ValueError,'shortcut mismatch'):self.check(allow_hidden_kernel_console=True)
        self.copy(verifier.KERNEL_CONSOLE_SHORTCUT_PATH,verifier.KERNEL_CONSOLE_SHORTCUT)
        self.assertTrue(self.check(allow_hidden_kernel_console=True)['kernel_console_hidden'])
        self.copy('BOOT/INIT.RC',b'set wm\nkconsole\n')
        with self.assertRaisesRegex(ValueError,'shortcut mismatch'):self.check()
    def test_valid_pair(self):
        self.assertEqual(self.check()['modules']['xhci.mod'],verifier.sha(self.module))
    def test_dell_ps2_modules_are_required_and_verified(self):
        with self.assertRaisesRegex(ValueError, 'module inventory changed'):
            self.check(expect_dell_ps2=True)
        for name in verifier.DELL_PS2_MODULES:
            data = name.encode()
            (self.build / 'drivers' / name).write_bytes(data)
            self.copy('DRIVERS/' + name, data)
        with self.assertRaisesRegex(ValueError, 'module inventory changed'):
            self.check()
        result = self.check(expect_dell_ps2=True)
        for name in verifier.DELL_PS2_MODULES:
            self.assertEqual(result['modules'][name], verifier.sha(name.encode()))
        self.copy('DRIVERS/ps2_mouse.mod', b'wrong mouse module')
        with self.assertRaisesRegex(ValueError, 'module mismatch ps2_mouse.mod'):
            self.check(expect_dell_ps2=True)

    def test_rejects_key_and_local_provisioning_paths(self):
        for path in ('ETC/Hardware-Update-Key', 'BOOT/BRIDGE0.BIN', 'ETC/bridge1.bin'):
            with self.subTest(path=path):
                shutil.copyfile(self.source, self.image)
                self.copy(path, b'Synthetic bridge fixture credential')
                with self.assertRaisesRegex(ValueError, 'contains a bridge credential path'):
                    self.check()
        shutil.copyfile(self.source, self.image)
        self.copy('ETC/bridge-key-provision', b'1\n')
        with self.assertRaisesRegex(ValueError, 'requests local credential provisioning'):
            self.check()

    def test_rebuilding_omits_live_and_deleted_credentials(self):
        live = b'Brook synthetic live key fixture with unique bytes'
        deleted = b'Brook synthetic deleted key fixture with unique bytes'
        self.copy('ETC/hardware-update-key', live)
        self.copy('BOOT/BRIDGE0.BIN', deleted)
        subprocess.run(['mdel', '-i', str(self.image), '::/BOOT/BRIDGE0.BIN'], check=True)
        self.assertIn(deleted, self.image.read_bytes())
        keyless = self.root / 'keyless.img'
        rebuild_keyless_image(self.image, keyless)
        self.assertNotIn(live, keyless.read_bytes())
        self.assertNotIn(deleted, keyless.read_bytes())
        shutil.copyfile(keyless, self.image)
        self.assertEqual(self.check()['module_abi'], 65)

    def test_keyless_esp_validates_each_embedded_initrd(self):
        self.copy('ETC/machine-id', b'a' * 32 + b'\n')
        nested = self.root / 'nested.img'
        shutil.copyfile(self.image, nested)
        with self.image.open('wb') as stream:
            stream.truncate(32 * 1024 * 1024)
        subprocess.run(['mformat', '-i', self.image, '::'], check=True)
        self.copy('FIRST.IMG', nested.read_bytes())
        self.copy('SECOND.IMG', nested.read_bytes())
        verified = [('FIRST.IMG', nested), ('SECOND.IMG', nested)]
        require_keyless_image(self.image, embedded_images=verified)
        with self.assertRaisesRegex(ValueError, 'standalone bridge key material'):
            require_keyless_image(self.image)
        with self.assertRaisesRegex(ValueError, 'Unexpected embedded boot image path'):
            require_keyless_image(self.image, embedded_images=[verified[0], verified[0]])

        self.copy('SECOND.IMG', b'wrong image')
        with self.assertRaisesRegex(ValueError, 'differs from its checked source'):
            require_keyless_image(self.image, embedded_images=verified)
        self.copy('SECOND.IMG', nested.read_bytes())
        self.copy('JUNK', b'b' * 32 + b'\n')
        subprocess.run(['mdel', '-i', self.image, '::/JUNK'], check=True)
        with self.assertRaisesRegex(ValueError, 'standalone bridge key material'):
            require_keyless_image(self.image, embedded_images=verified)

    def test_keyless_disk_rejects_structured_records_and_exact_credentials(self):
        disk = self.root / 'disk.img'
        key = b'c' * 32
        disk.write_bytes(b'ordinary desktop fixture' + key)
        require_keyless_disk(disk)
        with self.assertRaisesRegex(ValueError, 'matching a bridge credential'):
            require_keyless_disk(disk, forbidden_keys=(key,))
        record = bytearray(512)
        record[:8] = b'BRKKEY01'
        record[8] = 1
        record[48:80] = key
        with disk.open('ab') as stream:
            stream.write(record)
        with self.assertRaisesRegex(ValueError, 'protected bridge record'):
            require_keyless_disk(disk)

    def test_update_helper_requires_exact_binary(self):
        helpers = {'HWUPDATE.ELF': b'\x7fELF-usb', 'HWUPSYS.ELF': b'\x7fELF-system'}
        expected = {name: verifier.sha(data) for name, data in helpers.items()}
        with self.assertRaisesRegex(ValueError, 'Update helper mismatch HWUPDATE.ELF'):
            self.check(expected_update_helpers=expected.items())
        for name, data in helpers.items():
            self.copy('BOOT/' + name, data)
        self.assertEqual(self.check(expected_update_helpers=expected.items())['update_helpers_sha256'], expected)
        self.copy('BOOT/HWUPSYS.ELF', helpers['HWUPDATE.ELF'])
        with self.assertRaisesRegex(ValueError, 'Update helper mismatch HWUPSYS.ELF'):
            self.check(expected_update_helpers=expected.items())

    def test_rejects_changed_guard_and_script(self):
        self.copy('ETC/ahci-data-volume',b'bad\n')
        with self.assertRaisesRegex(ValueError,'guard input mismatch'):self.check()
        shutil.copyfile(self.source,self.image);self.copy('BOOT/INIT.RC',b'changed\n')
        with self.assertRaisesRegex(ValueError,'startup script mismatch'):self.check()
    def test_vulkan_start_requires_exact_opt_in(self):
        self.copy('BOOT/INIT.RC',verifier.add_vulkan_desktop_start(b'set wm\n'))
        self.copy('BOOT/VKSUP.ELF',b'\x7fELF-sup');self.copy('BOOT/VKRENDER.ELF',b'\x7fELF-render')
        with self.assertRaisesRegex(ValueError,'startup script mismatch'):self.check()
        self.assertTrue(self.check(allow_vulkan_desktop=True)['vulkan_desktop_enabled'])
        self.copy('BOOT/VKRENDER.ELF',b'\x7fELF-wrong')
        with self.assertRaisesRegex(ValueError,'Vulkan executable mismatch'):self.check(allow_vulkan_desktop=True)
        self.copy('BOOT/VKRENDER.ELF',b'\x7fELF-render')
        self.copy('BOOT/INIT.RC',verifier.add_vulkan_desktop_start(b'set wm\n')+b'run unexpected\n')
        with self.assertRaisesRegex(ValueError,'startup script mismatch'):self.check(allow_vulkan_desktop=True)
    def test_clearwater_requires_exact_startup_and_executables(self):
        supervisor = b'\x7fELF-cw-supervisor'
        shell = b'\x7fELF-cw-shell'
        hashes = dict(expected_clearwater_supervisor=verifier.sha(supervisor),
                      expected_clearwater_shell=verifier.sha(shell))
        self.copy('BOOT/CWSUP.ELF', supervisor)
        self.copy('BOOT/CWSHELL.ELF', shell)
        with self.assertRaisesRegex(ValueError, 'Unexpected Clearwater executable'):
            self.check()
        with self.assertRaisesRegex(ValueError, 'startup script mismatch'):
            self.check(**hashes)
        self.copy('BOOT/INIT.RC', b'set wm\n' + CLEARWATER_START + b'\n')
        with self.assertRaisesRegex(ValueError, 'Terminal shortcut mismatch'):
            self.check(**hashes)
        subprocess.run(['mmd', '-i', str(self.image), '::/BOOT/SHORTCUTS'], check=True)
        self.copy(verifier.TERMINAL_SHORTCUT_PATH, verifier.TERMINAL_SHORTCUT)
        self.assertEqual(self.check(**hashes)['clearwater_executables_sha256']['CWSHELL.ELF'],
                         hashes['expected_clearwater_shell'])
        self.copy('BOOT/CWSHELL.ELF', shell + b'changed')
        with self.assertRaisesRegex(ValueError, 'Clearwater executable mismatch CWSHELL.ELF'):
            self.check(**hashes)

    def test_partial_requires_separate_exact_opt_in(self):
        self.copy('BOOT/INIT.RC',verifier.add_vulkan_desktop_start(b'set wm\n',True))
        self.copy('BOOT/VKSUP.ELF',b'\x7fELF-sup');self.copy('BOOT/VKRENDER.ELF',b'\x7fELF-render')
        with self.assertRaisesRegex(ValueError,'startup script mismatch'):self.check(allow_vulkan_desktop=True)
        with self.assertRaisesRegex(ValueError,'requires Vulkan'):self.check(allow_vulkan_partial=True)
        self.assertTrue(self.check(allow_vulkan_desktop=True,allow_vulkan_partial=True)['vulkan_partial_enabled'])
    def test_async_blitter_requires_exact_opt_ins(self):
        self.copy('BOOT/INIT.RC',verifier.add_vulkan_desktop_start(b'set wm\n',async_partial=True))
        self.copy('BOOT/VKSUP.ELF',b'\x7fELF-sup');self.copy('BOOT/VKRENDER.ELF',b'\x7fELF-render')
        self.copy('ETC/dell-gpu-bcs-present',b'1\n')
        with self.assertRaisesRegex(ValueError,'Unexpected opt-in'):
            self.check(allow_vulkan_desktop=True,allow_vulkan_async_partial=True)
        with self.assertRaisesRegex(ValueError,'startup script mismatch'):
            self.check(allow_vulkan_desktop=True,allow_vulkan_partial=True,allow_dell_bcs_present=True)
        self.assertTrue(self.check(allow_vulkan_desktop=True,allow_vulkan_async_partial=True,
                                   allow_dell_bcs_present=True)['vulkan_async_partial_enabled'])
    def test_rejects_incorrect_module(self):
        self.copy('DRIVERS/xhci.mod',b'other')
        with self.assertRaisesRegex(ValueError,'module mismatch'):self.check()
    def test_gpu_source_requires_provider_pin_and_exact_start(self):
        base=b'set wm\nrun --service --once --uid 1000 /boot/INTLWL.ELF\n'
        self.copy('BOOT/INIT.RC',base);shutil.copyfile(self.image,self.source);shutil.copyfile(self.image,self.ref)
        self.copy('BOOT/INIT.RC',verifier.add_vulkan_desktop_start(base,True,True))
        self.copy('BOOT/VKSUP.ELF',b'\x7fELF-sup');self.copy('BOOT/VKRENDER.ELF',b'\x7fELF-render')
        self.copy('BOOT/INTLWL.ELF',b'\x7fELF-provider')
        with self.assertRaisesRegex(ValueError,'startup script mismatch'):
            self.check(allow_vulkan_desktop=True,allow_vulkan_partial=True)
        pin=verifier.sha(b'\x7fELF-provider')
        result=self.check(allow_vulkan_desktop=True,allow_vulkan_partial=True,expected_gpu_provider=pin)
        self.assertEqual(result['vulkan_executables_sha256']['INTLWL.ELF'],pin)
        self.copy('BOOT/INIT.RC',verifier.add_vulkan_desktop_start(base,True,True,True))
        with self.assertRaisesRegex(ValueError,'startup script mismatch'):
            self.check(allow_vulkan_desktop=True,allow_vulkan_partial=True,expected_gpu_provider=pin)
        self.check(allow_vulkan_desktop=True,allow_vulkan_partial=True,expected_gpu_provider=pin,allow_gpu_source_trace=True)
        self.copy('BOOT/INIT.RC',verifier.add_vulkan_desktop_start(base,True,True))
        self.copy('BOOT/INTLWL.ELF',b'\x7fELF-other')
        with self.assertRaisesRegex(ValueError,'Vulkan executable mismatch'):
            self.check(allow_vulkan_desktop=True,allow_vulkan_partial=True,expected_gpu_provider=pin)
    def test_timing_requires_explicit_opt_in(self):
        (self.build/'CMakeCache.txt').write_text(self.cache.replace('BROOK_GPU_SUBMISSION_TIMING:BOOL=OFF','BROOK_GPU_SUBMISSION_TIMING:BOOL=ON'))
        for command in self.commands:command['command']+=' -DBROOK_GPU_SUBMISSION_TIMING=1'
        (self.build/'compile_commands.json').write_text(json.dumps(self.commands))
        with self.assertRaisesRegex(ValueError,'unsafe build option'):self.check()
        self.assertEqual(self.check(allow_gpu_submission_timing=True)['module_abi'],65)
    def test_blocked_recovery_hook_requires_explicit_opt_in(self):
        (self.build/'CMakeCache.txt').write_text(self.cache.replace('BROOK_GPU_BLOCKED_RECOVERY_TEST:BOOL=OFF','BROOK_GPU_BLOCKED_RECOVERY_TEST:BOOL=ON'))
        for command in self.commands:command['command']+=' -DBROOK_GPU_BLOCKED_RECOVERY_TEST=1'
        (self.build/'compile_commands.json').write_text(json.dumps(self.commands))
        with self.assertRaisesRegex(ValueError,'unsafe build option'):self.check()
        self.assertEqual(self.check(allow_gpu_blocked_recovery_test=True)['module_abi'],65)
        self.commands[-1]['command']=self.commands[-1]['command'].replace(' -DBROOK_GPU_BLOCKED_RECOVERY_TEST=1','')
        (self.build/'compile_commands.json').write_text(json.dumps(self.commands))
        with self.assertRaisesRegex(ValueError,'unsafe compile flags'):self.check(allow_gpu_blocked_recovery_test=True)
    def test_rejects_test_hook_and_shutdown_undef(self):
        (self.build/'CMakeCache.txt').write_text(self.cache.replace('BROOK_SSD_GUARDED_DESKTOP_RESET_TEST:BOOL=OFF','BROOK_SSD_GUARDED_DESKTOP_RESET_TEST:BOOL=ON'))
        with self.assertRaisesRegex(ValueError,'unsafe build option'):self.check()
        (self.build/'CMakeCache.txt').write_text(self.cache)
        self.commands[-1]['command']+=' -UBROOK_SSD_GUARDED_DESKTOP_RESET'
        (self.build/'compile_commands.json').write_text(json.dumps(self.commands))
        with self.assertRaisesRegex(ValueError,'unsafe compile flags'):self.check()

if __name__=='__main__':unittest.main()
