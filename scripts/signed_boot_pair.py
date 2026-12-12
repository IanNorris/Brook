"""Build and verify the fixed signed boot-pair manifest used by the Dell installer."""

from dataclasses import dataclass
import hashlib
import hmac
import struct

from nacl.exceptions import BadSignatureError
from nacl.signing import VerifyKey
from boot_compression import MAGIC as COMPRESSED_MAGIC, PREFIX_SIZE as COMPRESSED_PREFIX_BYTES


MAGIC = b"BRKPAIR1"
SIGN_DOMAIN = b"BROOK-SIGNED-BOOT-PAIR-V1\0"
NORMAL = 1
RECOVERY = 2
INITRD_LZ4 = 1 << 0
HEADER = struct.Struct("<8sIIQQ32s32s32s")
MANIFEST_BYTES = HEADER.size + 64
KERNEL_MAX = 16 * 1024**2
INITRD_MAX = 64 * 1024**2
ZERO_HASH = bytes(32)


@dataclass(frozen=True)
class VerifiedManifest:
    role: int
    kernel_size: int
    initrd_size: int
    kernel_hash: bytes
    initrd_hash: bytes
    inventory_hash: bytes
    manifest_id: bytes
    initrd_is_compressed: bool

    def verify_payloads(self, kernel, initrd):
        """Authenticate stored bytes. Callers expand compressed data and check filesystem structure."""
        if (len(kernel), len(initrd)) != (self.kernel_size, self.initrd_size):
            raise ValueError("boot payload size mismatch")
        if not hmac.compare_digest(_sha(kernel), self.kernel_hash):
            raise ValueError("boot kernel hash mismatch")
        if not hmac.compare_digest(_sha(initrd), self.initrd_hash):
            raise ValueError("boot initrd hash mismatch")
        if initrd.startswith(COMPRESSED_MAGIC) != self.initrd_is_compressed:
            raise ValueError("boot initrd compression flag mismatch")

    def verify_inventory(self, inventory):
        if not hmac.compare_digest(_inventory_hash(self.role, inventory), self.inventory_hash):
            raise ValueError("install inventory hash mismatch")


def _sha(data):
    return hashlib.sha256(data).digest()


def _inventory_hash(role, inventory):
    if role == NORMAL and inventory:
        return _sha(inventory)
    if role == RECOVERY and inventory is None:
        return ZERO_HASH
    raise ValueError("invalid inventory for boot pair role")


def _validate_sizes(kernel_size, initrd_size, compressed):
    min_initrd = COMPRESSED_PREFIX_BYTES + 1 if compressed else 512
    if not 64 <= kernel_size <= KERNEL_MAX or not min_initrd <= initrd_size <= INITRD_MAX:
        raise ValueError("boot payload size outside limits")


def make_manifest(role, kernel, initrd, inventory, signer, *, initrd_is_compressed=False):
    """Sign exact payload bytes and the canonical inventory supplied by the caller."""
    _validate_sizes(len(kernel), len(initrd), initrd_is_compressed)
    if initrd.startswith(COMPRESSED_MAGIC) != initrd_is_compressed:
        raise ValueError("boot initrd compression flag mismatch")
    flags = INITRD_LZ4 if initrd_is_compressed else 0
    header = HEADER.pack(MAGIC, role, flags, len(kernel), len(initrd), _sha(kernel),
                         _sha(initrd), _inventory_hash(role, inventory))
    return header + signer.sign(SIGN_DOMAIN + header).signature


def verify_manifest(manifest, public_key, expected_role):
    """Verify the release pin before exposing the manifest's lengths or digests."""
    if len(manifest) != MANIFEST_BYTES:
        raise ValueError("boot manifest size mismatch")
    header, signature = manifest[:HEADER.size], manifest[HEADER.size:]
    try:
        VerifyKey(public_key).verify(SIGN_DOMAIN + header, signature)
    except BadSignatureError as error:
        raise ValueError("invalid boot manifest signature") from error
    magic, role, flags, kernel_size, initrd_size, kernel_hash, initrd_hash, inventory_hash = HEADER.unpack(header)
    if magic != MAGIC or flags & ~INITRD_LZ4:
        raise ValueError("invalid boot manifest format")
    if role not in (NORMAL, RECOVERY) or role != expected_role:
        raise ValueError("boot manifest role mismatch")
    compressed = bool(flags & INITRD_LZ4)
    _validate_sizes(kernel_size, initrd_size, compressed)
    if (inventory_hash != ZERO_HASH) != (role == NORMAL):
        raise ValueError("invalid inventory hash for boot pair role")
    return VerifiedManifest(role, kernel_size, initrd_size, kernel_hash, initrd_hash, inventory_hash,
                            _sha(manifest), compressed)
