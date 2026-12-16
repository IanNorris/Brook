//! Diagnostics/PanicJournal: the panic journal's record format (panic_journal.h). The functions
//! that read and write sectors through an I/O object follow in task #124, once the design of task
//! #123 says how Rust and the C++ I/O meet.
#![forbid(unsafe_code)]

#[allow(non_snake_case)]
pub mod PanicJournalFormat;
