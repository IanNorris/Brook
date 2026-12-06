#!/usr/bin/env python3
"""Deterministic public cross-language fixture, with a mocked 64-byte SPAKE result."""

import argparse
import hashlib
import hmac
import json
import subprocess
import tempfile
from pathlib import Path


WORDLIST_SHA256 = "2f5eed53a4727b4bf8880d8f3f199efc90e58503646d9ff8eff3a2ed3b24dbda"
ALPHABET = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ $%*+-./:"


def sha(*values):
    return hashlib.sha256(b"".join(values)).digest()


def mac(key, *values):
    return hmac.digest(key, b"".join(values), "sha256")


def b45(packet):
    output = []
    for i in range(0, len(packet), 2):
        pair = packet[i:i + 2]
        value = int.from_bytes(pair, "big")
        for _ in range(len(pair) + 1):
            output.append(ALPHABET[value % 45])
            value //= 45
    return "".join(output)


def derive_public_fixture_key(seed, openssl):
    # This is a test PKCS#8 Ed25519 seed wrapper. Never use the deterministic keys below.
    private = bytes.fromhex("302e020100300506032b657004220420") + seed
    pub_prefix = bytes.fromhex("302a300506032b6570032100")
    with tempfile.TemporaryDirectory() as temp:
        key = Path(temp) / "seed.der"
        key.write_bytes(private)
        signed = subprocess.check_output([openssl, "pkey", "-inform", "DER", "-in",
                                          str(key), "-pubout", "-outform", "DER"])
    if not signed.startswith(pub_prefix) or len(signed) != len(pub_prefix) + 32:
        raise ValueError("unexpected Ed25519 public key shape")
    return signed[len(pub_prefix):]


def sign_fixture(seed, message, openssl):
    private = bytes.fromhex("302e020100300506032b657004220420") + seed
    with tempfile.TemporaryDirectory() as temp:
        directory = Path(temp)
        key, data = directory / "seed.der", directory / "input"
        key.write_bytes(private)
        data.write_bytes(message)
        signature = subprocess.check_output([openssl, "pkeyutl", "-sign", "-rawin",
                                              "-keyform", "DER", "-inkey", str(key), "-in", str(data)])
    if len(signature) != 64:
        raise ValueError("unexpected Ed25519 signature size")
    return signature


def fixture(openssl, wordlist_path):
    wordlist = wordlist_path.read_bytes()
    if sha(wordlist).hex() != WORDLIST_SHA256:
        raise ValueError("word list digest mismatch")
    words = wordlist.decode("ascii").splitlines()
    indices = [0, 1, 2, 3, 4, 2047]
    code = sum(value << ((5 - i) * 11) for i, value in enumerate(indices)).to_bytes(9, "big")
    device_seed = bytes(range(32))
    operator_seed = bytes(range(32, 64))
    device = derive_public_fixture_key(device_seed, openssl)
    operator = derive_public_fixture_key(operator_seed, openssl)
    fingerprint = sha(device)
    boot = bytes(range(0x10, 0x20))
    ipv4, port = bytes([192, 0, 2, 17]), (1234).to_bytes(2, "big")
    kind = b"\x01"
    qr = "BRKPAIR1:" + b45(b"\x01" + kind + ipv4 + port + boot + fingerprint + code)

    # Synthetic named public inputs at the BoringSSL API boundary. These are not valid SPAKE points.
    guest_spake_msg, client_spake_msg = bytes(range(64, 96)), bytes(range(96, 128))
    client_nonce, guest_nonce = bytes(range(128, 160)), bytes(range(160, 192))
    spake_result = bytes(range(192, 256))
    origin = b"HTTPS://BOARD.EXAMPLE:9150"
    c1 = (b"BRKPC001" + client_spake_msg + client_nonce + operator + boot + fingerprint
          + bytes([len(origin)]) + origin.ljust(96, b"\0"))
    s1_prefix = b"BRKPS001" + guest_spake_msg + guest_nonce + device + boot + kind + ipv4 + port
    device_proof_input = sha(b"BRKPAIR1 device proof", c1, s1_prefix)
    s1 = s1_prefix + sign_fixture(device_seed, device_proof_input, openssl)
    th = sha(b"BRKPAIR1 transcript", c1, s1)
    prk = mac(th, spake_result)
    first = mac(prk, b"BRKPAIR1 keys\x01")
    second = mac(prk, first, b"BRKPAIR1 keys\x02")
    third = mac(prk, second, b"BRKPAIR1 keys\x03")
    s1 += mac(first, b"BRKPAIR1 server confirm", th)
    operator_proof_input = sha(b"BRKPAIR1 operator proof", th)
    operator_proof = sign_fixture(operator_seed, operator_proof_input, openssl)
    c2 = b"BRKPC002" + operator_proof + mac(second, b"BRKPAIR1 client confirm", th, operator_proof)
    s2 = b"BRKPS002\x01" + mac(third, b"BRKPAIR1 committed", th, c2, b"\x01")
    assert tuple(map(len, (c1, s1, c2, s2))) == (249, 223, 104, 41)
    return {
        "scope": "Public test inputs. SPAKE points and shared output are synthetic.",
        "word_indices": indices,
        "words": " ".join(words[i] for i in indices),
        "qr": qr,
        "pairing_port": 1238,
        **{key: value.hex() for key, value in dict(
            password=code, device_seed=device_seed, operator_seed=operator_seed,
            spake_result=spake_result, device_public=device, operator_public=operator,
            fingerprint=fingerprint, device_proof_input=device_proof_input,
            operator_proof_input=operator_proof_input, transcript_hash=th,
            key_material=first + second + third, c1=c1, s1=s1, c2=c2, s2=s2,
        ).items()},
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--openssl", default="openssl")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    print(json.dumps(fixture(args.openssl, root / "src/shared/update/debug_pairing_words.txt"),
                     indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
