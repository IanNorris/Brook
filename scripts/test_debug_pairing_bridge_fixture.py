#!/usr/bin/env python3
"""Verify deterministic suite-2 interoperability against the native bridge C API."""
import argparse
import ctypes
import json
from pathlib import Path


def test(library, vectors):
    def raw(name):
        return bytes.fromhex(vectors[name])

    def buffer(size):
        return ctypes.create_string_buffer(size)

    hello = buffer(80)
    accepted = library.BrookBridgeV3VerifyDevice
    client, server, fingerprint = raw("client"), raw("server"), raw("fingerprint")
    assert library.BrookBridgeV3DecodePairedClient(buffer(160), client)
    assert not library.BrookBridgeV3DecodeClient(buffer(160), client)
    assert accepted(hello, client, server, fingerprint)
    assert not library.BrookBridgeV3DecodeServer(buffer(80), server)
    rebuilt = buffer(192)
    assert library.BrookBridgeV3ProveDevice(rebuilt, hello, client, raw("device_seed"))
    assert rebuilt.raw == server
    assert not accepted(hello, client, server, raw("wrong_fingerprint"))
    for name in ("old_proof_changed_boot", "downgraded", "tampered"):
        assert not accepted(hello, client, raw(name), fingerprint), name
    assert accepted(hello, client, raw("changed_boot"), fingerprint)
    assert hello.raw[:16] != client[16:32]
    assert not accepted(hello, client[:-1] + bytes([client[-1] ^ 1]), server, fingerprint)

    verify = library.BrookBridgeV3VerifyPaired
    assert verify(raw("operator_proof"), raw("operator"), client, server)
    assert not verify(raw("operator_proof"), raw("operator"), client, raw("changed_boot"))
    assert not verify(raw("operator_proof"), raw("operator"), client, raw("downgraded"))

    # The static proof fixture uses exact synthetic wire contributions. Real
    # ephemeral inputs drive this distinct KDF control in both directions.
    private_a, private_b = bytes(range(64, 96)), bytes(range(96, 128))
    public_a, public_b = buffer(32), buffer(32)
    library.crypto_x25519_public_key(public_a, private_a)
    library.crypto_x25519_public_key(public_b, private_b)
    start = library.BrookBridgeV3StartPaired
    stream_a_in, stream_a_out = buffer(128), buffer(128)
    stream_b_in, stream_b_out = buffer(128), buffer(128)
    proof = raw("operator_proof")
    assert start(stream_a_in, stream_a_out, private_a, public_b, client, server, proof)
    assert start(stream_b_in, stream_b_out, private_b, public_a, client, server, proof)
    assert stream_a_in.raw == stream_b_in.raw and stream_a_out.raw == stream_b_out.raw
    assert stream_a_in.raw[36:68] == raw("transcript")
    assert not start(stream_a_in, stream_a_out, private_a, public_b, client, raw("downgraded"), proof)
    print("DEBUG_PAIRING_BRIDGE_V3_SUITE2_PASS")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("library", type=Path)
    parser.add_argument("vectors", type=Path)
    args = parser.parse_args()
    test(ctypes.CDLL(str(args.library.resolve())), json.loads(args.vectors.read_text()))
