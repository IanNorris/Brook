//! Process-owned arithmetic and state; services and their locks stay in the facade callers.
#![forbid(unsafe_code)]
pub mod interprocess_communication;
pub mod signals;
