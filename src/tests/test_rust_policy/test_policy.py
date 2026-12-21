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
import rust_policy_test_crates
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

    def test_patterns_and_trait_items(self):
        self.put(MODULE, SAFE + """
fn example(result: Result<u8, ()>) {
    if let Err(error) = result {}
    let Err(problem) = result else { return };
    let Err { problem } = value;
    let core::result::Result::Err(problem) = result else { return };
}
impl core::str::FromStr for Packet {
    type Err = ();
    fn from_str(input: &str) -> Result<Self, Self::Err> { Err(()) }
}
impl core::fmt::Write for KernelLog {
    fn write_str(&mut self, input: &str) -> core::fmt::Result { Ok(()) }
}
impl AsRef<Packet> for Packet {
    fn as_ref(&self) -> &Packet { self }
}
impl Queue {
    fn len(&self) -> usize { 0 }
    fn is_empty(&self) -> bool { true }
}
""")
        self.put("rust/kernel/src/runtime/Allocator.rs", """
// SAFETY: the allocator uses kernel storage.
unsafe impl GlobalAlloc for Allocator {
    // SAFETY: the layout was checked by the caller.
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 { core::ptr::null_mut() }
    // SAFETY: the caller guarantees ownership.
    unsafe fn dealloc(&self, pointer: *mut u8, layout: Layout) {}
    // SAFETY: the caller checked the new layout.
    unsafe fn realloc(&self, pointer: *mut u8, layout: Layout, size: usize) -> *mut u8 { pointer }
}
""")
        self.assertEqual(check_tree(self.root), [])
        self.reject(MODULE, SAFE + "if let Some(buf) = input {}", 2, "instead of buf")

        self.reject(MODULE, SAFE + "let len = value;", 2, "instead of len")
        self.reject(MODULE, SAFE + "fn send_buf() {}", 2, "instead of buf")

    def test_boolean_direction(self):
        self.put(EXPORTS, VALUE.replace("-> u32 { 0 }", "-> bool { false }"))
        self.assertEqual(check_tree(self.root), [])
        self.reject(EXPORTS, VALUE.replace("size()", "size(\n create: bool)"), 6, "inbound bool")
        self.reject(EXPORTS, POINTER.replace("input: ForeignBytes", "input: ForeignBytes, flag: bool"),
                    8, "inbound bool")

    def test_directory_names(self):
        self.reject("rust/kernel/src/sched/mod.rs", SAFE, 1, "instead of sched")
        self.reject("rust/kernel/src/vmem/Table.rs", SAFE, 1, "instead of vmem")
        self.reject("rust/shared/src/storage/transfer_buf/Block.rs", SAFE, 1, "instead of buf")

    def test_member_names(self):
        for text, word in (
            ("struct Packet { buf: u8, pointer: u8 }", "buf"),
            ("struct Packet { pub(crate) ptr: u8 }", "ptr"),
            ("fn send(ctx: u8, length: u8) {}", "ctx"),
            ("fn send(context: u8, mut len: u8) {}", "len"),
            ("enum Kind { Msg, Header }", "Msg"),
            ("enum Kind { Message(u8), Hdr }", "Hdr"),
            ("let send = |ctx, value| value;", "ctx"),
            ("let read = move |value, ptr: u8| value;", "ptr"),
        ):
            with self.subTest(text=text):
                self.reject(MODULE, SAFE + text, 2, "instead of " + word)

    def test_workspace_lint_override(self):
        for attr in ("#[allow(clippy::unwrap_used, clippy::panic)]",
                     "#![allow(warnings)]", "#[expect(clippy::all)]",
                     "#[cfg_attr(test, allow(unsafe_op_in_unsafe_fn))]",
                     "#[warn(clippy::dbg_macro)]"):
            with self.subTest(attr=attr):
                self.reject(MODULE, SAFE + attr, 2, "workspace lint")

    def test_layout_literals(self):
        self.put(MODULE, SAFE + """
#[repr(C, align(64))]
struct Block { marker: u8 }
#[repr(u8)]
enum Status { Fresh = 0, Stale = 3, Invalid = 0xff }
fn index(pair: (u8, u8, u8, u8)) -> u8 { pair.3 }
""")
        self.assertEqual(check_tree(self.root), [])
        for text in ("let range = 0..5;", "type Row = Table<4>;", "static Value: u8 = 3;",
                     "enum Payload { Data([u8; 4]) }"):
            self.reject(MODULE, SAFE + text, 2, "named const")

    def test_exports(self):
        for export in (VALUE, POINTER, POINTER.replace("readable_bytes", "exclusive_state::<Volume>"),
                       POINTER.replace("readable_bytes(&input)", "output_bytes(&mut input)"),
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

    def test_loader_exports_use_kernel_rules(self):
        loader_export = "rust/loader/src/exports/VolumeExports.rs"
        for path in (EXPORTS, loader_export):
            with self.subTest(path=path):
                self.put(path, VALUE)
                self.assertEqual(check_tree(self.root), [])
                self.put(path, POINTER)
                self.assertEqual(check_tree(self.root), [])
                self.reject(path, VALUE.replace("// SAFETY: the name is globally unique and the ABI is scalar.\n", ""),
                            2, "SAFETY")
                self.reject(path, POINTER.replace(FACADE, "", 1), 6, "FACADE")
                self.reject(path, POINTER.replace("// SAFETY: input is borrowed for this call.", "// input borrowed"),
                            11, "conversion needs SAFETY")
                self.reject(path, VALUE.replace("#![deny", "#![forbid"), 1, "deny")
                self.reject(path, VALUE.replace("size()", "size(flag: bool)"), 5, "inbound bool")
                (self.root / path).unlink()

    def test_exports_with_facade_helpers(self):
        # Further FACADE lines name facade helpers the facade relies on (#103: the C-string
        # measurement), so their text is fingerprinted; item and block must list the same ones.
        helper = "src/kernel/src/rust_facade/Text.h"
        helper_facade = f"// FACADE: {helper}#LendText"
        self.put(helper, "inline void LendText() {}\n")
        both = POINTER.replace(FACADE, f"{FACADE}\n{helper_facade}")
        self.put(EXPORTS, both)
        self.assertEqual(check_tree(self.root), [])
        item_only = POINTER.replace(f"{FACADE}\n#", f"{FACADE}\n{helper_facade}\n#")
        self.reject(EXPORTS, item_only, 12, "matching FACADE")
        self.reject(EXPORTS, both.replace(helper, "src/kernel/src/rust_facade/Gone.h"), 7, "FACADE")

    def test_test_only_crates(self):
        manifest = 'src/tests/example/twin/Cargo.toml'
        library = 'src/tests/example/twin/src/lib.rs'
        package = '[package]\nname = "twin"\n[lib]\ncrate-type = ["staticlib"]\n[workspace]\n'
        good = ('#[unsafe(no_mangle)]\npub extern "C" fn brook_rust_parity_twin_add(a: u32, b: u32) -> u32 { a + b }\n')
        self.put(manifest, package)
        self.put(library, good)
        self.assertEqual(check_tree(self.root), [])
        # Source rules: the line is where the rule fires.
        for source, reason in (
            ("unsafe fn read() {}", "unsafe except"),
            ('#[unsafe(no_mangle)]\npub extern "C" fn brook_rust_parity_twin_read(p: *const u8) {}', "plain values"),
            ('#[unsafe(no_mangle)]\npub extern "C" fn brook_rust_parity_twin_ref(p: &u32) {}', "plain values"),
            ('#[unsafe(no_mangle)]\npub extern "C" fn brook_rust_parity_twin_call(f: fn(u32)) {}', "plain values"),
            ('#[unsafe(no_mangle)]\npub extern "C" fn twin_unprefixed() {}', "test prefix"),
            ('#[unsafe(no_mangle)]\npub extern "C" fn brook_rust_storage_volume_size() {}', "test prefix"),
            ('#[no_mangle]\npub extern "C" fn brook_rust_parity_twin_old() {}', "symbol attributes"),
            ('#[unsafe(export_name = "x")]\npub extern "C" fn brook_rust_parity_twin_named() {}', "symbol attributes"),
            ('extern "C" { fn malloc(size: usize); }', "foreign symbols"),
            ('core::arch::global_asm!("nop");', "assembly"),
            ('include!("helper.rs");', "include!"),
            ('const CODE: &str = include_str!("helper.rs");', "include_str!"),
            ('const CODE: &str = include_str!(concat!("a", ".rs"));', "include_str!"),
            ('#[path = "../../other.rs"]\nmod other;', "#[path]"),
            ('#[cfg_attr(unix, path = "../../other.rs")]\nmod other;', "#[path]"),
            ('#![path = "../../other.rs"]', "#[path]"),
            ('#[cfg_attr(unix, cfg_attr(test, path = "a.rs"))]\nmod other;', "#[path]"),
        ):
            with self.subTest(source=source):
                self.put(library, good + source + "\n")
                errors = check_tree(self.root)
                self.assertTrue(any(e.startswith(f"{library}:") and reason in e for e in errors), errors)
        # A data file read as text is not code, so include_str! of it stays allowed.
        self.put(library, good + 'const DATA: &str = include_str!("table.txt");\n')
        self.assertEqual(check_tree(self.root), [])
        self.put(library, good)
        # Manifest and placement rules.
        self.put(manifest, package.replace("[workspace]\n", ""))
        self.assertTrue(any("own [workspace]" in e for e in check_tree(self.root)))
        self.put(manifest, package + '[dependencies]\nbrook_kernel = { path = "../../../../rust/kernel" }\n')
        self.assertTrue(any("must not depend on rust/kernel" in e for e in check_tree(self.root)))
        self.put(manifest, package)
        self.put("tools/twin/Cargo.toml", package)
        self.put("tools/twin/src/lib.rs", good)
        self.assertTrue(any(e.startswith("tools/twin/Cargo.toml:1:") and "must live under" in e
                            for e in check_tree(self.root)))
        (self.root / "tools/twin/Cargo.toml").unlink()
        self.put("rust/kernel/Cargo.toml", '[package]\nname = "k"\n[lints]\nworkspace = true\n'
                 '[dependencies]\ntwin = { path = "../../src/tests/example/twin" }\n')
        self.assertTrue(any("outside rust/" in e for e in check_tree(self.root)))

    def test_test_crate_review_findings(self):
        package = '[package]\nname = "twin"\n[lib]\ncrate-type = ["staticlib"]\n[workspace]\n'
        good = ('#[unsafe(no_mangle)]\npub extern "C" fn brook_rust_parity_twin_add(a: u32, b: u32) -> u32 { a + b }\n')
        self.put("src/tests/example/twin/Cargo.toml", package)
        self.put("src/tests/example/twin/src/lib.rs", good)
        # A missing rustfmt fails the formatting check instead of skipping it.
        original = rust_policy_test_crates.rustfmt_path
        rust_policy_test_crates.rustfmt_path = lambda: None
        self.addCleanup(setattr, rust_policy_test_crates, "rustfmt_path", original)
        self.assertTrue(any("rustfmt not found" in e for e in rust_policy_test_crates.check_formatting(self.root)))
        # A path dependency is part of the crate: its unsafe is checked, a registry dependency is refused.
        self.put("src/tests/example/twin/Cargo.toml", package + '[dependencies]\nhelper = { path = "../helper" }\n')
        self.put("src/tests/example/helper/Cargo.toml", '[package]\nname = "helper"\n')
        self.put("src/tests/example/helper/src/lib.rs", "pub unsafe fn read() {}\n")
        errors = check_tree(self.root)
        self.assertTrue(any(e.startswith("src/tests/example/helper/src/lib.rs:1:") and "unsafe" in e for e in errors), errors)
        self.put("src/tests/example/twin/Cargo.toml", package + '[dependencies]\nserde = "1"\n')
        self.assertTrue(any("must be a path dependency" in e for e in check_tree(self.root)))
        self.put("src/tests/example/twin/Cargo.toml", package)
        # Directories named like build output are still crates below src/tests.
        for hidden in ("vendor", "third_party", "build", "target"):
            with self.subTest(hidden=hidden):
                self.put(f"src/tests/example/{hidden}/Cargo.toml", package)
                self.put(f"src/tests/example/{hidden}/src/lib.rs", "pub unsafe fn read() {}\n")
                errors = check_tree(self.root)
                self.assertTrue(any(e.startswith(f"src/tests/example/{hidden}/src/lib.rs:1:") for e in errors), errors)
                shutil.rmtree(self.root / "src/tests/example" / hidden)
        # The kernel's own test-hook namespace is not available to a twin.
        self.put("src/tests/example/twin/src/lib.rs",
                 '#[unsafe(no_mangle)]\npub extern "C" fn brook_rust_test_runtime_panic() {}\n')
        self.assertTrue(any("test prefix" in e for e in check_tree(self.root)))

    def test_foreign_imports(self):
        block = 'unsafe extern "C" {\n    fn %s(value: u32);\n}\n'
        header = "src/rust_interface/generated/brook_rust.h"
        cpp = "src/kernel/src/shim.cpp"
        # An import with no declaration anywhere is refused.
        self.reject(MODULE, SAFE + block % "brook_undeclared", 3, "no C declaration")
        # Excluded by cbindgen: the exclusion must be backed by a C or C++ declaration under src/.
        self.put("rust/kernel/cbindgen.toml", '[export]\nexclude = ["brook_excluded"]\n')
        self.put(MODULE, SAFE + block % "brook_excluded")
        self.assertTrue(any(e.startswith("rust/kernel/cbindgen.toml:1:") and "brook_excluded" in e
                            for e in check_tree(self.root)))
        self.put("src/kernel/src/shim.h", "[[noreturn]] void brook_excluded(uint32_t value);\n")
        self.assertFalse(any("brook_excluded" in e for e in check_tree(self.root)))
        # A call site is not a declaration.
        (self.root / "src/kernel/src/shim.h").unlink()
        self.put("src/kernel/src/caller.cpp", "void Run() {\n    brook_excluded(1);\n    return brook_excluded(2);\n}\n")
        self.assertTrue(any("brook_excluded" in e and "no C or C++" in e for e in check_tree(self.root)))
        (self.root / "src/kernel/src/caller.cpp").unlink()
        # Emitted into the generated header only: the C++ definition must be compiled against it.
        self.put("rust/kernel/cbindgen.toml", "[export]\nexclude = []\n")
        self.put(header, "#include <stdint.h>\nvoid brook_declared(uint32_t value);\n")
        self.put(MODULE, SAFE + block % "brook_declared")
        self.assertTrue(any("definition is not compiled against brook_rust.h" in e
                            for e in check_tree(self.root)))
        # A definition in a .cpp that does not include the header is still refused.
        self.put(cpp, "void brook_declared(uint32_t value) {}\n")
        self.assertTrue(any("definition is not compiled against brook_rust.h" in e
                            for e in check_tree(self.root)))
        # A .cpp that includes the header and defines the function passes.
        self.put(cpp, '#include "brook_rust.h"\nvoid brook_declared(uint32_t value)\n{\n}\n')
        self.assertFalse(any("brook_declared" in e for e in check_tree(self.root)))
        # Removing the .cpp leaves only the generated declaration, which is refused again.
        (self.root / cpp).unlink()
        self.assertTrue(any("definition is not compiled against brook_rust.h" in e
                            for e in check_tree(self.root)))
        # An export (extern "C" fn with a body) is not an import block.
        self.put(MODULE, SAFE + 'pub extern "C" fn brook_local() -> u32 { 0 }\n')
        self.assertFalse(any("brook_local" in e for e in check_tree(self.root)))

if __name__ == "__main__":
    unittest.main()
