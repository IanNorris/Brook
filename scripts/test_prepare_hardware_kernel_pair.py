#!/usr/bin/env python3
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

from build_dell_image import build_provenance
import prepare_hardware_kernel_pair as pair
from test_hardware_recovery_fsck import elf
from stage_clearwater_shell import CLEARWATER_START, stage


class BuildProvenance(unittest.TestCase):
    def test_reproducible_metadata(self):
        commit = 'ab' * 20
        marker, fields = build_provenance(commit, True, '1709164800')
        expected = f'BROOK_BUILD_V1\n{commit}\n2024-02-29T00:00:00Z\nsource-date-epoch\ndirty\n'.encode()
        self.assertEqual(marker, expected)
        self.assertEqual(build_provenance(commit, True, '1709164800'), (marker, fields))
        self.assertEqual(fields, {'assembly_commit': commit, 'assembled_utc': '2024-02-29T00:00:00Z',
                                  'time_source': 'source-date-epoch', 'dirty': True})

    def test_explicit_epoch_and_commit_are_validated(self):
        for value in ('', '-1', 'NaN', '253402300800'):
            with self.subTest(value=value), self.assertRaises(ValueError):
                build_provenance('ab' * 20, False, value)
        with self.assertRaises(ValueError):
            build_provenance('ab', False, None)
        with patch.dict('os.environ', {'SOURCE_DATE_EPOCH': '315532800'}):
            marker, fields = build_provenance('ab' * 32, False, None)
        self.assertIn(b'\nclock\nclean\n', marker)
        self.assertEqual(fields['time_source'], 'clock')


@unittest.skipUnless(all(shutil.which(x) for x in ('mkfs.fat', 'mmd', 'mcopy', 'mtype', 'mdir', 'mattrib')),
                     'requires FAT tools')
class PreparePair(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.image = self.root / 'source.img'
        with self.image.open('wb') as f:
            f.truncate(8 * 1024 * 1024)
        subprocess.run(['mkfs.fat', str(self.image)], check=True, stdout=subprocess.DEVNULL)
        for name in ('DRIVERS', 'ETC', 'BOOT'):
            subprocess.run(['mmd', '-i', str(self.image), '::/' + name], check=True)
        self.build = self.root / 'build'
        (self.build / 'drivers').mkdir(parents=True)
        (self.build / 'BROOK.elf').write_bytes(b'kernel')
        for name in ('xhci.mod', 'sched_eevdf.mod'):
            (self.build / 'drivers' / name).write_bytes(('new-' + name).encode())
            old = self.root / name
            old.write_bytes(('old-' + name).encode())
            subprocess.run(['mcopy', '-i', str(self.image), str(old), '::/DRIVERS/' + name], check=True)
        self.policy = self.root / 'policy'
        self.policy.write_bytes(b'preserve boot policy\n')
        subprocess.run(['mcopy', '-i', str(self.image), str(self.policy), '::/ETC/policy'], check=True)
        subprocess.run(['mcopy','-i',str(self.image),'-','::/BOOT/INIT.RC'],input=b'set wm\n',check=True)

    def prepare(self, out, payload='test-pair', version=64):
        with patch.object(pair, 'module_version', return_value=version):
            return pair.prepare(self.image, self.build, 64, payload, out, pair.digest(b'kernel'))

    def test_replaces_all_modules_and_preserves_policy(self):
        out = self.root / 'out'
        result = self.prepare(out)
        self.assertEqual(len(result['modules']), 2)
        self.assertEqual(subprocess.check_output(['mtype', '-i', str(out / 'INITRD.IMG'), '::/ETC/policy']),
                         self.policy.read_bytes())
        self.assertEqual(json.loads((out / 'manifest.json').read_text()), result)
        self.assertEqual(subprocess.check_output(['mtype', '-i', str(self.image), '::/DRIVERS/xhci.mod']),
                         b'old-xhci.mod')

    def test_dell_ps2_modules_are_required_and_read_back(self):
        out = self.root / 'ps2'
        with patch.object(pair, 'module_version', return_value=64):
            with self.assertRaises(FileNotFoundError):
                pair.prepare(self.image, self.build, 64, 'test', out, pair.digest(b'kernel'),
                             include_dell_ps2=True)
            self.assertFalse(out.exists())
            for name in pair.DELL_PS2_MODULES:
                (self.build / 'drivers' / name).write_bytes(name.encode())
            result = pair.prepare(self.image, self.build, 64, 'test', out, pair.digest(b'kernel'),
                                  include_dell_ps2=True)
        for name in pair.DELL_PS2_MODULES:
            self.assertEqual(result['modules'][name], pair.digest(name.encode()))
            self.assertEqual(subprocess.check_output(['mtype', '-i', str(out / 'INITRD.IMG'),
                                                      '::/DRIVERS/' + name]), name.encode())

    def test_irq_signal_probe_is_explicit_and_recorded(self):
        with patch.object(pair, 'module_version', return_value=64):
            result = pair.prepare(self.image, self.build, 64, 'test', self.root / 'irq',
                                  pair.digest(b'kernel'), enable_irq_signal_probe=True)
        self.assertIn('irq-signal-probe', result['enabled_boot_options'])
        self.assertEqual(subprocess.check_output(['mtype', '-i', str(self.root / 'irq/INITRD.IMG'),
                                                  '::/ETC/irq-signal-probe']), b'1\n')
        result = self.prepare(self.root / 'normal')
        self.assertNotIn('irq-signal-probe', result['enabled_boot_options'])
        self.assertNotEqual(subprocess.run(['mtype', '-i', str(self.root / 'normal/INITRD.IMG'),
                                           '::/ETC/irq-signal-probe'], capture_output=True).returncode, 0)

    def test_wrong_abi_and_missing_module_do_not_publish(self):
        out = self.root / 'out'
        with self.assertRaises(ValueError):
            self.prepare(out, version=63)
        self.assertFalse(out.exists())
        (self.build / 'drivers/xhci.mod').unlink()
        with self.assertRaises(FileNotFoundError):
            self.prepare(out)
        self.assertFalse(out.exists())

    def test_hidden_module_is_also_replaced(self):
        subprocess.run(['mattrib', '-i', str(self.image), '+h', '::/DRIVERS/xhci.mod'], check=True)
        result = self.prepare(self.root / 'out')
        self.assertEqual(len(result['modules']), 2)

    def test_existing_output_and_invalid_payload_are_rejected(self):
        out = self.root / 'out'
        with self.assertRaises(ValueError):
            self.prepare(out, payload='../escape')
        out.mkdir()
        with self.assertRaises(FileExistsError):
            self.prepare(out)
        self.assertEqual(list(out.iterdir()), [])

    def test_unexpected_kernel_is_rejected(self):
        out = self.root / 'out'
        with self.assertRaises(ValueError):
            pair.prepare(self.image, self.build, 64, 'test', out, '0' * 64)
        self.assertFalse(out.exists())

    def test_optional_panic_exporter_is_copied_and_recorded(self):
        exporter=self.root/'exporter';exporter.write_bytes(elf())
        out=self.root/'out'
        with patch.object(pair, 'module_version', return_value=64):
            result=pair.prepare(self.image,self.build,64,'test',out,pair.digest(b'kernel'),exporter)
        self.assertEqual(result['panic_journal_exporter']['sha256'],pair.digest(exporter.read_bytes()))
        self.assertEqual(subprocess.check_output(['mtype','-i',str(out/'INITRD.IMG'),'::/BOOT/PANICLOG.ELF']),exporter.read_bytes())
        exporter.write_bytes(b'invalid')
        with patch.object(pair, 'module_version', return_value=64):
            with self.assertRaises(ValueError):
                pair.prepare(self.image,self.build,64,'test',self.root/'bad',pair.digest(b'kernel'),exporter)
        self.assertFalse((self.root/'bad').exists())

    def test_clearwater_stages_without_vulkan(self):
        supervisor = self.root / 'CWSUP.ELF'
        supervisor.write_bytes(elf())
        shell = self.root / 'CWSHELL.ELF'
        shell.write_bytes(elf() + b'shell')
        out = self.root / 'clearwater'
        qemu = self.root / 'qemu.img'
        original = pair.digest(self.image.read_bytes())
        with patch.object(pair, 'module_version', return_value=64):
            result = pair.prepare(self.image, self.build, 64, 'test', out, pair.digest(b'kernel'),
                                  clearwater_supervisor=supervisor, clearwater_shell=shell)
        stage(self.image, qemu, supervisor, shell)
        self.assertEqual(result['enabled_boot_options'], ['clearwater-shell'])
        self.assertEqual(result['clearwater_executables_sha256']['CWSHELL.ELF'], pair.digest(shell.read_bytes()))
        for image in (out / 'INITRD.IMG', qemu):
            for name, expected in (('INIT.RC', b'set wm\n' + CLEARWATER_START + b'\n'),
                                   (supervisor.name, supervisor.read_bytes()), (shell.name, shell.read_bytes())):
                self.assertEqual(subprocess.check_output(['mtype', '-i', str(image), f'::/BOOT/{name}']), expected)
        self.assertEqual(pair.digest(self.image.read_bytes()), original)
        with self.assertRaisesRegex(ValueError, 'already launches Clearwater'):
            stage(qemu, self.root / 'duplicate.img', supervisor, shell)
        self.assertFalse((self.root / 'duplicate.img').exists())
        shell.write_bytes(elf(program_type=3))
        with self.assertRaisesRegex(ValueError, 'static x86-64'):
            stage(self.image, self.root / 'dynamic.img', supervisor, shell)
        self.assertFalse((self.root / 'dynamic.img').exists())

    def test_hidden_kernel_console_removes_startup_and_adds_shortcut(self):
        source=b'set wm\nset vfb none\nkconsole\nrun /boot/HWSTATUS.ELF\n'
        subprocess.run(['mcopy','-o','-i',str(self.image),'-','::/BOOT/INIT.RC'],input=source,check=True)
        supervisor=self.root/'supervisor';supervisor.write_bytes(b'\x7fELF-supervisor')
        renderer=self.root/'renderer';renderer.write_bytes(b'\x7fELF-renderer')
        with patch.object(pair,'module_version',return_value=64):
            result=pair.prepare(self.image,self.build,64,'test',self.root/'hidden',pair.digest(b'kernel'),
                                enable_vulkan_desktop=True,vulkan_supervisor=supervisor,vulkan_renderer=renderer,
                                hide_kernel_console_window=True)
        image=self.root/'hidden/INITRD.IMG'
        script=subprocess.check_output(['mtype','-i',str(image),'::/BOOT/INIT.RC'])
        self.assertNotIn(b'kconsole',script.splitlines())
        self.assertEqual(script,pair.add_vulkan_desktop_start(b'set wm\nset vfb none\nrun /boot/HWSTATUS.ELF\n'))
        self.assertEqual(script,pair.desktop_startup(source,True,True))
        shortcut=subprocess.check_output(['mtype','-i',str(image),'::/'+pair.KERNEL_CONSOLE_SHORTCUT_PATH])
        self.assertEqual(shortcut,pair.KERNEL_CONSOLE_SHORTCUT)
        self.assertIn(b'# title: Kernel Console',shortcut);self.assertIn(b'\nkconsole\n',shortcut)
        self.assertIn('hidden-kernel-console',result['enabled_boot_options'])
        with self.assertRaises(ValueError):pair.hide_kernel_console(b'set wm\n')
        with self.assertRaises(ValueError):pair.hide_kernel_console(b'kconsole\nkconsole\n')

    def test_vulkan_desktop_requires_opt_in_and_is_exact(self):
        supervisor=self.root/'supervisor';supervisor.write_bytes(b'\x7fELF-supervisor')
        renderer=self.root/'renderer';renderer.write_bytes(b'\x7fELF-renderer')
        with patch.object(pair,'module_version',return_value=64):
            result=pair.prepare(self.image,self.build,64,'test',self.root/'vulkan',pair.digest(b'kernel'),
                                enable_vulkan_desktop=True,vulkan_supervisor=supervisor,vulkan_renderer=renderer)
        script=subprocess.check_output(['mtype','-i',str(self.root/'vulkan/INITRD.IMG'),'::/BOOT/INIT.RC'])
        self.assertEqual(script,pair.add_vulkan_desktop_start(b'set wm\n'))
        self.assertIn('vulkan-desktop',result['enabled_boot_options'])
        self.assertEqual(result['vulkan_executables_sha256']['VKRENDER.ELF'],pair.digest(renderer.read_bytes()))
        self.assertEqual(subprocess.check_output(['mtype','-i',str(self.root/'vulkan/INITRD.IMG'),'::/BOOT/VKSUP.ELF']),supervisor.read_bytes())
        with self.assertRaises(ValueError):pair.add_vulkan_desktop_start(script)
        partial=pair.add_vulkan_desktop_start(b'set wm\n',True)
        self.assertIn(pair.VULKAN_PARTIAL_START,partial)
        with self.assertRaises(ValueError):pair.add_vulkan_desktop_start(partial)
        with self.assertRaises(ValueError):pair.add_vulkan_desktop_start(script,True)
        with self.assertRaisesRegex(ValueError,'exactly one'):
            pair.add_vulkan_desktop_start(b'set wm\n',True,True)
        source=b'set wm\n'+pair.GPU_PROVIDER+b'\n'
        gpu=pair.add_vulkan_desktop_start(source,True,True)
        self.assertIn(pair.GPU_PROVIDER+b' --gpu-source '+pair.GPU_SOCKET+b'\n',gpu)
        self.assertIn(b'/boot/VKSUP.ELF --partial --gpu-source '+pair.GPU_SOCKET+b' /boot/VKRENDER.ELF\n',gpu)
        with self.assertRaises(ValueError):pair.add_vulkan_desktop_start(gpu,True,True)
        with self.assertRaises(ValueError):pair.add_vulkan_desktop_start(source+pair.GPU_PROVIDER+b'\n',True,True)
        traced=pair.add_vulkan_desktop_start(source,True,True,True)
        self.assertIn(b'--trace-gpu-source /boot/VKRENDER.ELF',traced)
        with self.assertRaisesRegex(ValueError,'requires GPU source'):
            pair.add_vulkan_desktop_start(source,True,False,True)
        subprocess.run(['mcopy','-o','-i',str(self.image),'-','::/BOOT/INIT.RC'],input=source,check=True)
        provider=self.root/'provider';provider.write_bytes(b'\x7fELF-provider')
        with patch.object(pair,'module_version',return_value=64):
            result=pair.prepare(self.image,self.build,64,'test',self.root/'source-pair',pair.digest(b'kernel'),
                enable_vulkan_desktop=True,vulkan_supervisor=supervisor,vulkan_renderer=renderer,
                enable_vulkan_partial=True,gpu_source_provider=provider)
        image=self.root/'source-pair/INITRD.IMG'
        self.assertEqual(subprocess.check_output(['mtype','-i',str(image),'::/BOOT/INIT.RC']),gpu)
        self.assertEqual(subprocess.check_output(['mtype','-i',str(image),'::/BOOT/INTLWL.ELF']),provider.read_bytes())
        self.assertEqual(result['vulkan_executables_sha256']['INTLWL.ELF'],pair.digest(provider.read_bytes()))
        self.assertIn('gpu-source',result['enabled_boot_options'])
        with patch.object(pair,'module_version',return_value=64):
            with self.assertRaisesRegex(ValueError,'requires Vulkan'):
                pair.prepare(self.image,self.build,64,'test',self.root/'source-missing',pair.digest(b'kernel'),gpu_source_provider=provider)
        subprocess.run(['mcopy','-o','-i',str(self.image),'-','::/BOOT/INIT.RC'],input=b'set wm\n',check=True)
        for old in pair.VULKAN_OLD_STARTS:
            with self.assertRaises(ValueError):pair.add_vulkan_desktop_start(b'set wm\n'+old+b'\n')
        with patch.object(pair,'module_version',return_value=64):
            partialResult=pair.prepare(self.image,self.build,64,'test',self.root/'partial',pair.digest(b'kernel'),
                enable_vulkan_desktop=True,vulkan_supervisor=supervisor,vulkan_renderer=renderer,enable_vulkan_partial=True)
        self.assertIn('vulkan-partial',partialResult['enabled_boot_options'])
        self.assertEqual(subprocess.check_output(['mtype','-i',str(self.root/'partial/INITRD.IMG'),'::/BOOT/INIT.RC']),partial)
        with self.assertRaisesRegex(ValueError,'requires Vulkan'):
            pair.prepare(self.image,self.build,64,'test',self.root/'partial-missing',pair.digest(b'kernel'),enable_vulkan_partial=True)
        with self.assertRaises(ValueError):pair.prepare(self.image,self.build,64,'test',self.root/'missing',pair.digest(b'kernel'),enable_vulkan_desktop=True)

    def test_optional_fat_checker_requires_pin_and_is_read_back(self):
        checker=self.root/'fat-checker';checker.write_bytes(elf())
        with patch.object(pair,'module_version',return_value=64), patch.object(pair,'FAT_CHECKER_SHA256',pair.digest(checker.read_bytes())):
            result=pair.prepare(self.image,self.build,64,'test',self.root/'with-fat',pair.digest(b'kernel'),fat_checker=checker)
        self.assertEqual(result['fat_checker']['sha256'],pair.digest(checker.read_bytes()))
        self.assertEqual(subprocess.check_output(['mtype','-i',str(self.root/'with-fat/INITRD.IMG'),'::/BOOT/FATFSCK.ELF']),checker.read_bytes())
        with patch.object(pair,'module_version',return_value=64):
            with self.assertRaisesRegex(ValueError,'does not match'):
                pair.prepare(self.image,self.build,64,'test',self.root/'wrong-fat',pair.digest(b'kernel'),fat_checker=checker)
        self.assertFalse((self.root/'wrong-fat').exists())

    @unittest.skipUnless(shutil.which('cc'), 'requires a C compiler')
    def test_real_elf_module_metadata(self):
        source = self.root / 'module.c'
        obj = self.root / 'module.o'
        source.write_text('__attribute__((section(".modinfo"))) const unsigned int info[] = {0x4b524f42, 64};\n')
        subprocess.run(['cc', '-c', str(source), '-o', str(obj)], check=True)
        self.assertEqual(pair.module_version(obj.read_bytes()), 64)
        source.write_text('__attribute__((section(".modinfo"))) const unsigned int info[] = {0, 64};\n')
        subprocess.run(['cc', '-c', str(source), '-o', str(obj)], check=True)
        with self.assertRaises(ValueError):
            pair.module_version(obj.read_bytes())


if __name__ == '__main__':
    unittest.main()
