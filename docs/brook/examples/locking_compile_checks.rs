// Compile checks for docs/brook/locking.md section 2 (rustc 1.94.1, edition 2024):
//   rustc --edition 2024 --crate-type lib locking_compile_checks.rs            -> compiles
//   ... --cfg feature_bad1 (sleep inside a spinlock section)  -> E0502
//   ... --cfg feature_bad2 (two live PerCpuLocal::get_mut)    -> E0499
//   ... --cfg feature_bad3 (data escapes the section)         -> lifetime error
// Only the signatures matter; the bodies are unimplemented!() and the file
// has no unsafe code. The real compile-fail tests land with runtime/ExecutionContext.rs.
#![allow(dead_code)]
use std::marker::PhantomData;
pub struct ProcessContext(PhantomData<*mut ()>);
pub struct AtomicContext(PhantomData<*mut ()>);
pub struct IrqsOff(PhantomData<*mut ()>);
pub struct SpinLock<T>(std::cell::UnsafeCell<T>);
impl<T> SpinLock<T> {
    pub fn with<R>(&self, _process: &mut ProcessContext,
                   _section: impl FnOnce(&mut T, &mut AtomicContext) -> R) -> R {
        unimplemented!()
    }
}
pub struct PerCpuLocal<T>(std::cell::UnsafeCell<T>);
impl<T> PerCpuLocal<T> {
    pub fn get_mut<'a>(&'a self, _irqs: &'a mut IrqsOff) -> &'a mut T { unimplemented!() }
}
pub fn sleep(_p: &ProcessContext) {}
pub fn ok(s: &SpinLock<u32>, p: &mut ProcessContext) { s.with(p, |v, _a| *v += 1); sleep(p); }
#[cfg(feature_bad1)]
pub fn bad_sleep_inside(s: &SpinLock<u32>, p: &mut ProcessContext) { s.with(p, |v, _a| { sleep(p); *v += 1 }); }
#[cfg(feature_bad2)]
pub fn bad_two_mut(l: &PerCpuLocal<u64>, i: &mut IrqsOff) { let a = l.get_mut(i); let b = l.get_mut(i); *a += *b; }
#[cfg(feature_bad3)]
pub fn bad_escape<'x>(s: &'x SpinLock<u32>, p: &mut ProcessContext) -> &'x mut u32 { s.with(p, |v, _a| v) }
