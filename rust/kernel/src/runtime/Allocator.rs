//! The kernel's Rust global allocator over the C++ heap (kmalloc, krealloc,
//! kfree): the one allocator boundary module. Never allocate in an ISR, NMI or
//! #DF context (see docs/brook/unsafe-policy.md section 3).

/// Every kmalloc block is aligned to this many bytes (heap.h).
pub const KernelHeapAlignment: usize = 64;

/// Whether the C++ heap can satisfy `alignment`. It has no aligned entry
/// point, so a larger alignment is refused: a clean allocation failure is
/// better than silently mis-aligned memory.
pub const fn heap_supports_alignment(alignment: usize) -> bool {
    alignment <= KernelHeapAlignment
}

#[cfg(target_os = "none")]
mod target {
    use core::alloc::{GlobalAlloc, Layout};
    use core::ptr::null_mut;

    use super::heap_supports_alignment;

    // SAFETY: this declaration matches heap.h: `extern "C" void* kmalloc(uint64_t
    // size)`; usize and u64 are both 64 bits on x86_64. It is declared `safe`
    // because it takes no pointer and accepts every size (0 and oversized
    // requests return null), so no call can be unsound. It returns null or a
    // 64-byte-aligned block of at least `size` bytes that the caller owns.
    // FACADE: src/kernel/src/memory/heap.h#kmalloc
    unsafe extern "C" {
        safe fn kmalloc(size: u64) -> *mut u8;
    }

    // SAFETY: this declaration matches heap.h: `extern "C" void kfree(void*
    // ptr)`. It accepts null or a pointer returned by kmalloc or krealloc and
    // not yet freed; the only caller is `dealloc` below.
    // FACADE: src/kernel/src/memory/heap.h#kfree
    unsafe extern "C" {
        fn kfree(block: *mut u8);
    }

    // SAFETY: this declaration matches heap.h: `extern "C" void* krealloc(void*
    // ptr, uint64_t newSize)`. On success the old block is freed or reused and
    // the first min(old, new) bytes are kept; on failure it returns null and
    // the old block is untouched. newSize 0 frees and returns null, so callers
    // must never pass 0; the only caller is `realloc` below.
    // FACADE: src/kernel/src/memory/heap.h#krealloc
    unsafe extern "C" {
        fn krealloc(block: *mut u8, new_size: u64) -> *mut u8;
    }

    /// The global allocator: Rust's `Box`, `Vec` and `String` use the kernel
    /// heap. Kernel code still allocates only through fallible helpers.
    pub struct KernelHeap;

    // SAFETY: this GlobalAlloc implementation is sound because:
    // - alloc returns null or a fresh kmalloc block of at least layout.size()
    //   bytes; kmalloc blocks are 64-byte aligned (heap.h) and larger alignments
    //   are refused with null, so the block always meets layout.align();
    // - dealloc receives only blocks this allocator returned (GlobalAlloc
    //   contract) and frees them with kfree;
    // - realloc refuses the same alignments, and GlobalAlloc guarantees a
    //   non-zero new_size, so krealloc never frees the block while returning
    //   null; on null the old block is untouched, as GlobalAlloc requires;
    // - none of them unwinds (panic = abort) or keeps state of its own;
    //   alloc_zeroed uses the default (alloc, then zero the bytes).
    unsafe impl GlobalAlloc for KernelHeap {
        // SAFETY: GlobalAlloc::alloc is an unsafe trait method; this body
        // relies on no caller precondition (any layout is accepted, and an
        // unsupported alignment returns null) and has no unsafe operation.
        unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
            if !heap_supports_alignment(layout.align()) {
                return null_mut();
            }
            kmalloc(layout.size() as u64)
        }

        // SAFETY: GlobalAlloc::dealloc is an unsafe trait method; its
        // contract (block from this allocator, not used again) is what the
        // body's unsafe block relies on.
        unsafe fn dealloc(&self, block: *mut u8, _layout: Layout) {
            // SAFETY: GlobalAlloc's contract says `block` came from this
            // allocator, so from kmalloc or krealloc, and is not used again,
            // which is exactly what kfree accepts.
            unsafe { kfree(block) }
        }

        // SAFETY: GlobalAlloc::realloc is an unsafe trait method; its
        // contract (block from this allocator with this layout, non-zero
        // new_size) is what the body's unsafe block relies on.
        unsafe fn realloc(&self, block: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
            if !heap_supports_alignment(layout.align()) {
                return null_mut();
            }
            // SAFETY: GlobalAlloc's contract says `block` came from this
            // allocator (a live kmalloc or krealloc block) and that `new_size`
            // is non-zero, so krealloc either returns the resized block or null
            // with `block` untouched; the caller stops using `block` when a
            // non-null pointer comes back.
            unsafe { krealloc(block, new_size as u64) }
        }
    }

    #[global_allocator]
    static KernelAllocator: KernelHeap = KernelHeap;
}

#[cfg(test)]
mod tests {
    use super::{KernelHeapAlignment, heap_supports_alignment};

    #[test]
    fn heap_alignment_limit() {
        assert!(heap_supports_alignment(1));
        assert!(heap_supports_alignment(KernelHeapAlignment));
        assert!(!heap_supports_alignment(KernelHeapAlignment * 2));
    }
}
