#!/usr/bin/env python3
"""Known-bad controls for scripts/check_kernel_segments.py.

Each case assembles a tiny object and links it with ld.lld under a linker
script shaped like the kernel's, then expects the exit status and the message
of one failure class (or a pass). Run inside the dev shell (clang, ld.lld).
"""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

Checker = Path(__file__).resolve().parents[3] / "scripts" / "check_kernel_segments.py"
PassExit, FailExit = 0, 1

BaseSource = """
.section .text,"ax"
.globl _start
_start: ret
.section .rodata,"a"
.quad 1
.section .got,"a"
.quad 0
.section .data,"aw"
.quad 2
.section .bss,"aw",@nobits
.zero 8
"""

# The text segment's flags default to read+execute; a case may override them.
ScriptTemplate = """
ENTRY(_start)
PHDRS {{
    text PT_LOAD FLAGS({text_flags});
    rodata PT_LOAD FLAGS(4);
    data PT_LOAD FLAGS(6);
    {extra_phdrs}
}}
SECTIONS {{
    . = 0x100000;
    .text : {{ *(.text*) }} :text
    . = ALIGN(4096);
    {read_only_start}
    .rodata : {{ *(.rodata*) }} :rodata
    {got_inside}
    {read_only_end}
    . = ALIGN(4096);
    .data : {{ *(.data*) }} :data
    {got_outside}
    .bss : {{ *(.bss*) }} :data
    {extra_sections}
    /DISCARD/ : {{ *(.comment) *(.note*) }}
}}
"""


class KernelSegmentsControl(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.clang = shutil.which("clang")
        cls.linker = shutil.which("ld.lld")
        if not (cls.clang and cls.linker):
            raise AssertionError("clang and ld.lld are required: run inside the dev shell")
        cls.scratch = Path(tempfile.mkdtemp(prefix="brook-kernel-segments-"))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.scratch, ignore_errors=True)

    def link(self, name, extra_source="", **script_options):
        options = dict(text_flags=5, extra_phdrs="",
                       read_only_start="__kernel_ro_start = .;", read_only_end="__kernel_ro_end = .;",
                       got_inside=".got : { *(.got) *(.got.plt) } :rodata", got_outside="",
                       extra_sections="")
        options.update(script_options)
        script = self.scratch / f"{name}.ld"
        script.write_text(ScriptTemplate.format(**options))
        assembly = self.scratch / f"{name}.s"
        assembly.write_text(BaseSource + extra_source)
        obj = self.scratch / f"{name}.o"
        subprocess.run([self.clang, "--target=x86_64-unknown-none", "-c", str(assembly), "-o", str(obj)], check=True)
        elf = self.scratch / f"{name}.elf"
        subprocess.run([self.linker, "-T", str(script), "-o", str(elf), str(obj), "-z", "norelro"], check=True)
        return elf

    def check(self, elf):
        result = subprocess.run([sys.executable, "-B", str(Checker), str(elf)], capture_output=True, text=True)
        return result.returncode, result.stderr

    def test_clean_kernel_passes(self):
        status, message = self.check(self.link("clean"))
        self.assertEqual((status, message), (PassExit, ""))

    def test_writable_executable_segment_fails(self):
        status, message = self.check(self.link("wx", text_flags=7))
        self.assertEqual(status, FailExit)
        self.assertIn("is writable and executable", message)

    def test_dynamic_linking_structures_fail(self):
        elf = self.link("dynamic", extra_source='.section .dynamic,"aw"\n.quad 0\n',
                        extra_phdrs="dynamic PT_DYNAMIC;",
                        extra_sections=".dynamic : { *(.dynamic) } :data :dynamic")
        status, message = self.check(elf)
        self.assertEqual(status, FailExit)
        self.assertIn("dynamic linking", message)
        self.assertIn(".dynamic: dynamic linking section", message)

    def test_orphan_allocated_section_fails(self):
        elf = self.link("orphan", extra_source='.section .mystery,"a"\n.quad 3\n',
                        extra_sections=".mystery : { *(.mystery) } :rodata")
        status, message = self.check(elf)
        self.assertEqual(status, FailExit)
        self.assertIn(".mystery: allocated orphan section", message)

    def test_allocated_unwind_tables_fail(self):
        elf = self.link("unwind", extra_source='.section .eh_frame,"a"\n.quad 4\n',
                        extra_sections=".eh_frame : { *(.eh_frame) } :rodata")
        status, message = self.check(elf)
        self.assertEqual(status, FailExit)
        self.assertIn(".eh_frame:", message)
        self.assertIn("unwind tables", message)

    def test_got_in_writable_segment_outside_read_only_range_fails(self):
        elf = self.link("got-writable", got_inside="",
                        got_outside=".got : { *(.got) *(.got.plt) } :data")
        status, message = self.check(elf)
        self.assertEqual(status, FailExit)
        self.assertIn("is outside [__kernel_ro_start, __kernel_ro_end)", message)
        self.assertIn("is not in a read-only PT_LOAD", message)

    def test_missing_read_only_bounds_fail(self):
        elf = self.link("no-bounds", read_only_start="", read_only_end="")
        status, message = self.check(elf)
        self.assertEqual(status, FailExit)
        self.assertIn("missing __kernel_ro_start/__kernel_ro_end", message)

    def test_usage_error_exits_two(self):
        result = subprocess.run([sys.executable, "-B", str(Checker)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 2)


if __name__ == "__main__":
    unittest.main()
