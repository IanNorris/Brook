# Rust port goldens

A golden is a byte-exact record of what a C++ function did for a fixed corpus of inputs. The Rust port must reproduce it, so goldens are captured from C++ before any port starts.

- Capture program: `src/tests/goldens/capture/<Module>.cpp`. Its `// golden-source:` lines name the C++ files under test.
- Helpers: `src/tests/goldens/common/GoldenWriter.h` (fixed-seed splitmix64, edge-case lists, record writer). The file layout is documented at the top of that header.
- Stored golden: `src/tests/goldens/rust/<Module>.bin`.
- `scripts/rust_golden.py capture <Module>` writes the golden. `verify <Module>` re-runs the capture and compares record by record, printing the first differing record in hex.
- The golden header holds the sha256 of the C++ sources as provenance only. Verification ignores it, so a behaviour-preserving split does not invalidate goldens.
- `add_golden_test(NAME ... MODULE ...)` in `src/tests/host/CMakeLists.txt` registers the ctest (label `golden`).
- Run inside `nix-shell`, which supplies the host compiler (`HOST_CXX`).
- Capture programs must draw each random value in its own statement. Two RNG calls in one argument list are evaluated in compiler-dependent order, so clang and GCC would capture different corpora.
