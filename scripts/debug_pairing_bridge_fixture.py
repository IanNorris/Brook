#!/usr/bin/env python3
"""Public deterministic persistent bridge device-proof vectors."""
import argparse
import json

from debug_pairing_wire_fixture import derive_public_fixture_key, sha, sign_fixture


def fixture(openssl):
    device_seed = bytes(range(32))
    operator_seed = bytes(range(32, 64))
    device = derive_public_fixture_key(device_seed, openssl)
    operator = derive_public_fixture_key(operator_seed, openssl)
    boot = bytes(range(16, 32))
    next_boot = bytes(range(17, 33))
    task = bytes(range(32, 48))
    # Proof inputs include deterministic wire fields only; not X25519 vectors.
    client = (b"BRKAUTH3" + bytes([3, 2, 1, 1]) + (1234).to_bytes(4, "little")
              + boot + task + sha(operator) + bytes(range(48, 112)))

    def proof_server(current):
        prefix = (b"BRKSRV3\0" + (2).to_bytes(8, "little") + current
                  + bytes(range(112, 176)) + device)
        assert len(prefix) == 128
        return prefix + sign_fixture(device_seed, b"Brook bridge v3 device v1" + client + prefix, openssl)

    server = proof_server(boot)
    changed = proof_server(next_boot)
    cloned_proof = changed[:128] + server[128:]
    downgraded = server[:8] + (1).to_bytes(8, "little") + server[16:]
    tampered = server[:-1] + bytes([server[-1] ^ 1])
    operator_proof = sign_fixture(operator_seed, b"Brook bridge v3 operator proof" + client + server, openssl)
    return {key: value.hex() for key, value in {
        "client": client, "server": server, "changed_boot": changed,
        "old_proof_changed_boot": cloned_proof, "downgraded": downgraded, "tampered": tampered,
        "fingerprint": sha(device), "wrong_fingerprint": sha(operator),
        "device_seed": device_seed, "operator_seed": operator_seed, "operator": operator,
        "operator_proof": operator_proof, "transcript": sha(client, server, operator_proof),
    }.items()}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--openssl", default="openssl")
    print(json.dumps(fixture(parser.parse_args().openssl), sort_keys=True, indent=2))
