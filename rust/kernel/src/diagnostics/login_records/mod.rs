//! Diagnostics/LoginRecords: the fixed-size last-log records written while the kernel runs and
//! read back after a hang (lastlog_format.h).
#![forbid(unsafe_code)]

#[allow(non_snake_case)]
pub mod LastLogFormat;
