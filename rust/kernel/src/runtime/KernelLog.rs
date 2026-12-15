//! Kernel log output from Rust: `klog!` formats into a stack line buffer and
//! writes it through the C++ kernel log. No allocation.

use core::fmt;

use super::BoundedText::BoundedText;

/// Bytes formatted on the stack before they are written out; longer messages
/// are written in several pieces, never truncated.
pub const KernelLogLineBytes: usize = 256;

/// A `fmt::Write` sink that buffers up to `KernelLogLineBytes` and hands each
/// full buffer to `emit`.
pub struct KernelLogWriter<Emit: FnMut(&[u8])> {
    line: BoundedText<KernelLogLineBytes>,
    emit: Emit,
}

impl<Emit: FnMut(&[u8])> KernelLogWriter<Emit> {
    pub fn new(emit: Emit) -> Self {
        Self {
            line: BoundedText::new(),
            emit,
        }
    }

    /// Writes out whatever is buffered.
    pub fn flush(&mut self) {
        if !self.line.as_bytes().is_empty() {
            (self.emit)(self.line.as_bytes());
            self.line.clear();
        }
    }
}

impl<Emit: FnMut(&[u8])> fmt::Write for KernelLogWriter<Emit> {
    fn write_str(&mut self, text: &str) -> fmt::Result {
        let mut rest = text.as_bytes();
        while !rest.is_empty() {
            if self.line.remaining_bytes() == 0 {
                self.flush();
            }
            // Take only what fits, so nothing is counted as dropped; the rest
            // goes into the next line after the flush.
            let fitting = rest.len().min(self.line.remaining_bytes());
            self.line.push_bytes(&rest[..fitting]);
            rest = &rest[fitting..];
        }
        Ok(())
    }
}

/// Formats `arguments` and writes them to `emit`, flushing at the end.
pub fn write_formatted_to(arguments: fmt::Arguments<'_>, emit: impl FnMut(&[u8])) {
    let mut writer = KernelLogWriter::new(emit);
    // Only a Display impl can report an error here; the text written before
    // it is still worth logging, so the error is not propagated.
    let _ = fmt::write(&mut writer, arguments);
    writer.flush();
}

/// The `klog!` back end: writes to the kernel log on the target (and nowhere
/// on the host yet). Not for interrupt context.
pub fn write_formatted(arguments: fmt::Arguments<'_>) {
    write_formatted_to(arguments, emit_to_kernel_log);
}

#[cfg(target_os = "none")]
fn emit_to_kernel_log(text: &[u8]) {
    super::KernelImports::log_bytes(text);
}

/// Host builds have no kernel log yet: brook_runtime_log is linked into host
/// tests by the host FFI library task, and std is test-only here. Tests check
/// the formatting through `write_formatted_to`.
#[cfg(not(target_os = "none"))]
fn emit_to_kernel_log(_text: &[u8]) {}

/// Writes formatted text to the kernel log, like `print!` (add `\n` yourself).
/// Formats on the stack, never allocates. Not for interrupt context.
#[macro_export]
macro_rules! klog {
    ($($argument:tt)*) => {
        $crate::runtime::KernelLog::write_formatted(::core::format_args!($($argument)*))
    };
}

#[cfg(test)]
mod tests {
    use super::{KernelLogLineBytes, write_formatted, write_formatted_to};

    fn collect(arguments: core::fmt::Arguments<'_>) -> Vec<Vec<u8>> {
        let mut pieces = Vec::new();
        write_formatted_to(arguments, |piece: &[u8]| pieces.push(piece.to_vec()));
        pieces
    }

    #[test]
    fn short_message_is_one_write() {
        assert_eq!(
            collect(format_args!("rust: {} {:#x}\n", "probe", 255)),
            vec![b"rust: probe 0xff\n".to_vec()]
        );
    }

    #[test]
    fn long_message_is_split_without_loss() {
        let long = "x".repeat(KernelLogLineBytes * 2 + 5);
        let pieces = collect(format_args!("{long}"));
        assert_eq!(
            pieces.iter().map(Vec::len).collect::<Vec<_>>(),
            vec![KernelLogLineBytes, KernelLogLineBytes, 5]
        );
        assert_eq!(pieces.concat(), long.as_bytes());
    }

    #[test]
    fn empty_message_writes_nothing() {
        assert!(collect(format_args!("")).is_empty());
    }

    #[test]
    fn macro_reaches_the_host_sink() {
        crate::klog!("klog host test {}\n", 1);
        write_formatted(format_args!(""));
    }
}
