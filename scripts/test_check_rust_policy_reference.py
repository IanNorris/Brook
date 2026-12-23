#!/usr/bin/env python3
"""Proves check_rust_policy.check_reference_isolation fires on a shipped include of a test-only reference."""
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_rust_policy  # noqa: E402


def write(root, rel, text):
    path = root / rel
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def run(files):
    with tempfile.TemporaryDirectory(prefix="policy-reference-") as temp:
        root = Path(temp)
        for rel, text in files.items():
            write(root, rel, text)
        errors = []
        check_rust_policy.check_reference_isolation(root, errors)
        return errors


def main():
    reference = '#include "../../tests/rust_parity/reference/brkvol_ext2_format.h"\n'
    # Each guarded tree must reject a reference include, in both quote styles.
    for rel in ("src/kernel/src/cryptvol.cpp", "src/drivers/x.cpp", "src/bootloader/b.cpp", "src/shared/s.h", "tools/t.cpp"):
        errors = run({rel: "#include <stdint.h>\n" + reference})
        assert len(errors) == 1 and errors[0].startswith(rel + ":2:"), (rel, errors)
    errors = run({"src/kernel/src/y.h": "#include <reference/brkvol_ext2_format.h>\n"})
    assert len(errors) == 1, errors
    # Tests may include the reference, and other includes are not flagged.
    assert run({"src/tests/host/t.cpp": reference}) == []
    assert run({"src/kernel/src/z.cpp": '#include "reference_counter.h"\n#include "rust_facade/X.h"\n'}) == []
    # The real tree is clean.
    real = []
    check_rust_policy.check_reference_isolation(check_rust_policy.ROOT, real)
    assert real == [], real
    print("test_check_rust_policy_reference: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
