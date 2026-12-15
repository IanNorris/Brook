#!/usr/bin/env python3
"""Run directly or with unittest discover. All fixtures stay in a temporary tree."""
from pathlib import Path
import shutil
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "scripts"))
sys.dont_write_bytecode = True
from check_rust_policy import check_tree

SAFE = "#![forbid(unsafe_code)]\n"
MODULE = "rust/kernel/src/storage/Volume.rs"
EXPORTS = "rust/kernel/src/exports/VolumeExports.rs"
HEADER = "src/kernel/src/rust_facade/Volume.h"
FACADE = f"// FACADE: {HEADER}#ReadVolume"
VALUE = '''#![deny(unsafe_code)]
// SAFETY: the name is globally unique and the ABI is scalar.
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub extern "C" fn brook_rust_storage_volume_size() -> u32 { 0 }
'''
POINTER = f'''#![deny(unsafe_code)]
/// # Safety
/// Input remains readable until return.
// SAFETY: the caller holds the volume alive.
{FACADE}
#[unsafe(no_mangle)]
#[allow(unsafe_code)]
pub unsafe extern "C" fn brook_rust_storage_volume_read(input: ForeignBytes) {{
    // SAFETY: input is borrowed for this call.
    {FACADE}
    let bytes = unsafe {{ ForeignBoundary::readable_bytes(&input) }};
}}
'''


class PolicyTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        words = "rust/policy/abbreviations.txt"
        (self.root / words).parent.mkdir(parents=True)
        shutil.copy(ROOT / words, self.root / words)
        self.put(HEADER, "inline void ReadVolume() {}\n")
        self.put(MODULE, SAFE)

    def put(self, name, source):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(source)

    def reject(self, path, source, line, problem):
        self.put(path, source)
        errors = check_tree(self.root)
        self.assertTrue(any(e.startswith(f"{path}:{line}: ") and problem in e
                            for e in errors), errors)

    def test_ordinary_code(self):
        self.put(MODULE, SAFE + '''
/* nested /* unsafe {} */ ignored */
const ReserveBytes: usize = 0x1_000;
type Action = unsafe extern "C" fn(pointer: *const u8);
fn valid() {
    let text = br##" unsafe { std::bar(99) } "##;
    let quote = '"';
    let size = 2usize;
    // literal: sentinel in protocol
    let marker = 17;
    queue.push(item);
    let bits = 0xffu8; // literal: sentinel in protocol
}
#[cfg(test)]
mod tests { use std::vec::Vec; fn test_volume() { let size = 37; } }
#[test]
fn example() { std::println!("{}", 17); }
''')
        self.assertEqual(check_tree(self.root), [])

    def test_violations(self):
        for source, reason in (
            ("unsafe /* gap */ {}", "unsafe outside"),
            ("pub unsafe fn send() {}", "unsafe outside"),
            ("unsafe impl Sync for Volume {}", "unsafe outside"),
            ("#[allow(unsafe_code)] mod nested {}", "exception"),
            ("#[cfg_attr(test,allow(unsafe_code))] fn example() {}", "exception"),
            ("#[unsafe(link_section = \"x\")] static Region: i32 = 0;", "unsafe attribute"),
            ("const bad_name: u8 = 1;", "TitleCase"),
            ("static mut bad: u8 = 0;", "TitleCase"),
            ("let size = 0b100u8;", "named const"),
            ("let size = 43; // literal:", "named const"),
            ("let size = 17; // literal:  ", "named const"),
            ("#[cfg(not(test))] use std::fs;", "std requires"),
            ("#[cfg(any(test, unix))] use std::fs;", "std requires"),
            ('#[cfg(feature = "tu104")] mod display;', "machine-specific"),
            ('cfg!(dell)', "machine-specific"),
            ("let data = Box::new(1);", "fallible"),
            ("Vec::push(&mut bytes, value);", "fallible"),
            ("fn brook_rust_storage_size() {}", "reserved"),
            ("fn parse_buf() {}", "instead of"),
        ):
            with self.subTest(source=source):
                self.reject(MODULE, SAFE + source, 2, reason)

    def test_names_and_lints(self):
        self.reject(MODULE, "fn safe() {}", 1, "forbid")
        self.reject(EXPORTS, SAFE, 1, "deny")
        self.reject("rust/kernel/src/VirtualMem.rs", SAFE, 1, "instead of Mem")
        self.reject("rust/shared/src/bad_name.rs", SAFE, 1, "TitleCase")
        self.reject("rust/kernel/Cargo.toml", "[features]\nfast-rtx = []", 2, "feature")
        self.reject("src/rust_interface/generated/brook_rust.h",
                    "// float\nlong double value;", 2, "floating point")

    def test_workspace(self):
        self.reject("rust/kernel/Cargo.toml", '[package]\nname = "example"', 1, "inherit")
        self.reject("rust/Cargo.toml", "[workspace]", 1, "deny unsafe_op_in_unsafe_fn")

    def test_central(self):
        site = "// SAFETY: input is validated.\nunsafe { read() }"
        for folder in ("kernel/src/runtime", "kernel/src/memory/RawMemoryAccess",
                       "loader/src/runtime"):
            self.put(f"rust/{folder}/Read.rs", site)
        self.assertEqual(check_tree(self.root), [])
        self.reject("rust/kernel/src/runtime/Read.rs", "unsafe { read() }", 1, "SAFETY")
        self.reject("rust/shared/src/runtime/Read.rs", SAFE + site, 3, "unsafe outside")
        self.reject("rust/kernel/src/lib.rs", "unsafe { read() }", 1, "unsafe outside")

    def test_exports(self):
        for export in (VALUE, POINTER, POINTER.replace("readable_bytes", "exclusive_state::<Volume>"),
                       POINTER.replace("ForeignBoundary::readable_bytes(&input)",
                                       "(ForeignBoundary::readable_bytes(&input), "
                                       "VolumeCallback::from_foreign(function, context, &frame),)")):
            self.put(EXPORTS, export)
            self.assertEqual(check_tree(self.root), [])
        for original, replacement, line, message in (
            ("# Safety", "Safety", 6, "# Safety"),
            ("pub unsafe", "pub", 6, "pointer-bearing"),
            ("brook_rust_", "wrong_", 7, "exception"),
            ('"C"', '"Rust"', 6, 'extern "C"'),
            ("readable_bytes(&input)", "readable_bytes(other())", 11, "only ForeignBoundary"),
            ("&input)", "&input); other()", 11, "only ForeignBoundary"),
            ("unsafe {", "{", 6, "one conversion"),
            ("let bytes", "unsafe {} let bytes", 6, "one conversion"),
        ):
            with self.subTest(replacement=replacement):
                self.reject(EXPORTS, POINTER.replace(original, replacement), line, message)
        self.reject(EXPORTS, POINTER.replace(FACADE, "", 1), 6, "FACADE")
        self.reject(EXPORTS, POINTER.replace(HEADER, "src/kernel/rust_facade/Gone.h"), 6, "FACADE")
        self.reject(EXPORTS, VALUE.replace("{ 0 }", "{ unsafe { 0 } }"), 5, "unsafe outside")


if __name__ == "__main__":
    unittest.main()
