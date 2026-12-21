//! The operator's TRIM request text: `dry-run` or `run`, then optionally a minimum and a maximum in
//! decimal MiB, one newline at the end. An empty file is a dry run with the defaults. Rust twin of
//! SsdTrimParseRequest in src/kernel/src/ssd_trim_plan.h (task #48).
//! Concept: docs/os-concepts/ata-trim.md.
#![forbid(unsafe_code)]

/// The largest MiB value a request may name (524288 MiB, 512 GiB).
pub const MaximumRequestMiB: u32 = 524_288;
/// A request without a minimum scans from one MiB.
pub const DefaultMinimumMiB: u32 = 1;
/// A maximum of zero means the whole admitted partition.
pub const WholePartitionMiB: u32 = 0;
const RunVerb: &[u8] = b"run";
const DryRunVerb: &[u8] = b"dry-run";
const RunInitial: u8 = b'r';
const RequestTerminator: u8 = b'\n';
const FieldSeparator: u8 = b' ';
const DecimalDigitBase: u32 = 10;

/// The parsed request. Layout matches the C++ `SsdTrimRequest` field for field.
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SsdTrimRequest {
    pub run: bool,
    pub minimum_mib: u32,
    pub maximum_mib: u32,
}

impl Default for SsdTrimRequest {
    fn default() -> Self {
        Self {
            run: false,
            minimum_mib: DefaultMinimumMiB,
            maximum_mib: WholePartitionMiB,
        }
    }
}

/// Reads one decimal field that starts with a separator. None when the separator or digits are
/// missing or the value passes `MaximumRequestMiB`.
fn read_field(body: &[u8], at: &mut usize) -> Option<u32> {
    if *at >= body.len() || body[*at] != FieldSeparator {
        return None;
    }
    *at += 1;
    if *at >= body.len() {
        return None;
    }
    let start = *at;
    let mut value: u32 = 0;
    while *at < body.len() && body[*at].is_ascii_digit() {
        value = value * DecimalDigitBase + u32::from(body[*at] - b'0');
        *at += 1;
        if value > MaximumRequestMiB {
            return None;
        }
    }
    (*at > start).then_some(value)
}

/// Parses the request text. None for any text the operator could not have meant.
pub fn parse_request(text: &[u8]) -> Option<SsdTrimRequest> {
    if text.is_empty() {
        return Some(SsdTrimRequest::default());
    }
    let (&terminator, body) = text.split_last()?;
    if terminator != RequestTerminator {
        return None;
    }
    let run = body.first() == Some(&RunInitial);
    let verb = if run { RunVerb } else { DryRunVerb };
    for (index, &expected) in verb.iter().enumerate() {
        if body.get(index) != Some(&expected) {
            return None;
        }
    }
    let mut at = verb.len();
    let mut request = SsdTrimRequest {
        run,
        ..SsdTrimRequest::default()
    };
    if at < body.len() {
        request.minimum_mib = read_field(body, &mut at)?;
    }
    if at < body.len() {
        request.maximum_mib = read_field(body, &mut at)?;
    }
    if at != body.len()
        || request.minimum_mib == 0
        || (request.maximum_mib != WholePartitionMiB && request.maximum_mib < request.minimum_mib)
    {
        return None;
    }
    Some(request)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn empty_text_is_the_default_dry_run() {
        assert_eq!(parse_request(b""), Some(SsdTrimRequest::default()));
    }

    #[test]
    fn verbs_and_fields_parse() {
        assert_eq!(parse_request(b"run\n").map(|r| r.run), Some(true));
        assert_eq!(parse_request(b"dry-run\n").map(|r| r.run), Some(false));
        assert_eq!(
            parse_request(b"run 5 10\n").map(|r| (r.minimum_mib, r.maximum_mib)),
            Some((5, 10))
        );
        assert_eq!(
            parse_request(b"dry-run 1\n").map(|r| r.maximum_mib),
            Some(0)
        );
        assert_eq!(
            parse_request(b"run 524288\n").map(|r| r.minimum_mib),
            Some(524_288)
        );
    }

    #[test]
    fn malformed_text_is_refused() {
        for text in [
            &b"run 524289\n"[..],
            b"run 0\n",
            b"run 5 3\n",
            b"run 1 2 3\n",
            b"run\n\n",
            b"run",
            b"\n",
            b"runx\n",
            b"run  1\n",
            b"run 1a\n",
            b"run 2 1\n",
        ] {
            assert_eq!(parse_request(text), None, "{text:?}");
        }
    }
}
