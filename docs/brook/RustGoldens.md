# Rust port goldens

A golden is a byte-exact record of what a C++ function did for a fixed corpus of inputs. The Rust port must reproduce it, so goldens are captured from C++ before any port starts.

- Capture program: `src/tests/goldens/capture/<Module>.cpp`. Its `// golden-source:` lines name the C++ files under test.
- Helpers: `src/tests/goldens/common/GoldenWriter.h` (fixed-seed splitmix64, edge-case lists, record writer). The file layout is documented at the top of that header.
- Stored golden: `src/tests/goldens/rust/<Module>.bin`.
- `scripts/rust_golden.py capture <Module>` writes the golden. `verify <Module>` re-runs the capture and compares record by record, printing the first differing record in hex.
- The golden header holds the sha256 of the C++ sources as provenance only. Verification ignores it, so a behaviour-preserving split does not invalidate goldens.
- `src/tests/goldens/rust/GoldenDigests.sha256` records the sha256 of every stored golden (`sha256sum` format). `capture` updates it, so a changed golden shows up in the same commit; the `golden_digests` ctest (`rust_golden.py digests`) fails when a file and its line disagree. Parity replay checks the digest too, because once the C++ is deleted nothing else would notice a flipped input byte that leaves the record self-consistent.
- `add_golden_test(NAME ... MODULE ...)` in `src/tests/host/CMakeLists.txt` registers the ctest (label `golden`).
- Run inside `nix-shell`, which supplies the host compiler (`HOST_CXX`).
- Capture programs must draw each random value in its own statement. Two RNG calls in one argument list are evaluated in compiler-dependent order, so clang and GCC would capture different corpora.

## Parity tests

While a module has both a C++ and a Rust implementation, a parity test runs both on the same inputs and compares the outputs byte for byte. After the C++ is deleted, the same test replays the frozen golden against Rust instead.

- Layout: `src/tests/rust_parity/<Module>/main.cpp`. The harness is `src/tests/rust_parity/common/Parity.h`.
- Encode each case with `golden::Record` (GoldenWriter.h), using one encoder function shared by the capture program and the parity test (see `selftest/ParitySelfTestCorpus.h`). Then a compare case and a golden record are the same bytes, and replay compares whole records.
- `CHECK_PARITY(run, inputs, cppOutput, rustOutput)` compares two records. On the run's first difference it prints the case number, the source line, the inputs, and both outputs in hex from a few bytes before the first differing byte. The run fails if any case differs, and it reports how many did.
- Case count: edge cases always run, followed by `BROOK_PARITY_CASES` random cases (default 20000). A value that is not a decimal count from 1 to 100000000 is refused, so a typo cannot silently run zero cases or run for hours. The ordinary CTest gate runs `parity_stress_depth`, which discovers the configured live comparison pairs, checks that their stress registrations request a higher count, and observes each pair at depths 5 and 7. Each comparison count must increase. `parity-scaling` labels identify these pairs; golden replay/capture and harness controls retain their independent roles. The full stress gate still executes the configured million-case runs.
- `main` returns `brook::parity::Main(argc, argv, {name, Compare, Replay})`. With no arguments it compares C++ against Rust. `--golden <file> --sha256 <digest>` (add_parity_test passes the digest from the manifest; replay is refused without one) checks the digest, decodes each golden record's inputs with `RecordReader`, runs Rust, and requires the re-encoded record to equal the golden one. A truncated or damaged golden, or one with extra bytes at the end, fails with a message rather than replaying a short file.
- Declared deviations: when a port deliberately differs from the C++ (#49: out-parameters untouched after a failed call, text past the C-string bound refused), the parity test documents each at its top and applies them in one function to the C++ outcome in compare mode, and passes a second function to `Main(argc, argv, suite, deviations)` that returns the golden record with the same deviations applied; replay then compares Rust against that. The function must first decode and re-encode the golden record and fail unless the bytes are identical, so a decoder mistake cannot hide behind a deviation. Worked example: `src/tests/rust_parity/inject_parse/main.cpp`.
- `add_parity_test(NAME ... SOURCES ... [RUST_LIBRARY ...] [GOLDEN <module>])` in `src/tests/host/CMakeLists.txt` registers `<name>` (labels `rust;parity`), `<name>_stress` (1000000 cases, label `stress`) and, with `GOLDEN`, `<name>_golden`. `RUST_LIBRARY` defaults to `brook_rust_host`.

### After the cutover

When the C++ bodies are deleted (a facade in `src/kernel/src/rust_facade/` forwards to Rust), the golden is frozen:

- The capture program and its `add_golden_test` go: without the C++ the capture cannot be built, and the stored golden must never be recaptured. Its digest line stays in `GoldenDigests.sha256`. `rust_golden.py verify <module>` then reports "frozen at cutover", and `capture` refuses.
- The parity test keeps only `Replay`, which calls the original C++ API (now the facade). Its `Suite` has no compare function, and `add_parity_test(... GOLDEN <module> GOLDEN_ONLY)` registers only `<name>_golden`.
- Replay presets every out-parameter to a sentinel. A golden that records zeros after a failure cannot show that a failed call wrote an out-parameter, so Replay checks the sentinels itself and appends a marker byte to the record when one changed; the record then differs from the golden. Only then does replay check the facade's out-parameter handling (shown in #33 with a facade that wrote `out` before checking `succeeded`: 335 of 8314 records differ).
- Worked example: `src/tests/rust_parity/ext2_extended_time/main.cpp` (task #33).

### Self-test

`src/tests/rust_parity/selftest/` proves the harness before any real port depends on it. Its pair is the C++ `ScaleAndShift` and a Rust twin in a test-only crate with its own workspace, built by `brook_rust_staticlib(... WORKSPACE ...)`. The crate also exports a deliberately wrong twin that rejects shift 63. Tests:

| Test | Shows |
|------|-------|
| `parity_selftest`, `_stress` | the matching pair agrees on 20720 cases (1000720 under stress) |
| `golden_parity_selftest` | the C++ still reproduces `goldens/rust/parity_selftest.bin` |
| `parity_selftest_golden` | Rust reproduces that C++-captured golden |
| `parity_selftest_case_count` | `BROOK_PARITY_CASES=5` gives 725 cases |
| `parity_control_wrong_twin` | the wrong twin fails, naming case 5 and output byte 12 with both outputs in hex |
| `parity_control_wrong_twin_golden` | the wrong twin fails golden replay at the first record with shift 63 |
| `parity_control_golden_truncate`, `_badmagic`, `_trailing` | damaged goldens are refused with a framing message |
| `parity_control_golden_flipbyte` | a golden with one input byte flipped (framing intact) is refused with a sha256 mismatch |
| `parity_control_golden_without_digest` | `--golden` without `--sha256` is refused |
| `test_parity_sha256` | Sha256.h against the FIPS vectors, including the padding boundaries |
| `golden_digests` | every golden matches GoldenDigests.sha256 |
| `parity_control_case_count` | `BROOK_PARITY_CASES=20k` is refused |

Each control runs through `src/tests/rust_parity/common/expect_failure.py`. A control passes only when the command exits non-zero, does not crash, and prints the expected message.
