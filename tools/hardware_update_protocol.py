"""Host side of the opt-in RAM maintenance upload protocol; no implicit retries."""
import hashlib, json, struct, zlib
from relay_client import receiver_connection
from pathlib import Path
from binary_bridge import binary_stream, finish_request, require_response_end
from hardware_bulk_protocol import apply_pacing,validate_pacing
LEGACY_KERNEL_MAX = 8 * 1024 * 1024
KERNEL_MAX = 16 * 1024 * 1024
KERNEL_16M_MARKER = "BROOK-UPDATE-KERNEL-16M-1".encode("utf-16-le") + b"\0\0"

def kernel_capacity(mib):
    if mib not in (8, 16):
        raise ValueError("Kernel capacity must be 8 or 16 MiB")
    return mib * 1024 * 1024

INITRD_MAX=64*1024*1024

def record(generation,slot,kernel,initrd):
    if not (0<generation<2**64 and slot in (0,1,2) and 64<=len(kernel)<=KERNEL_MAX and 512<=len(initrd)<=INITRD_MAX):
        raise ValueError('Invalid generation, slot or payload length')
    raw=struct.pack('<8sQIIQQ',b'BROOKUP1',generation,slot,0,len(kernel),len(initrd))
    raw+=hashlib.sha256(kernel).digest()+hashlib.sha256(initrd).digest()+bytes(20)
    return raw+struct.pack('<I',zlib.crc32(raw))

def read_payload(path,limit):
    path=Path(path).resolve(strict=True)
    with path.open('rb') as stream:
        payload=stream.read(limit+1)
    if len(payload)>limit:raise ValueError('Payload exceeds capacity: '+str(path))
    return payload

def line(connection):
    raw=bytearray()
    while len(raw)<1024:
        value=connection.recv(1)
        if not value:raise ConnectionError('Updater disconnected; inspect the original guest job before retrying')
        if value==b'\n':return json.loads(raw)
        raw+=value
    raise ValueError('Oversize updater response')

def _authenticate(connection,key,boot_id,transaction_id):
    for value in (boot_id,transaction_id):
        if len(value)!=32 or any(c not in '0123456789abcdef' for c in value):raise ValueError('Expected 32 lowercase hex characters')
    connection,key_field=binary_stream(connection,key,2,1,boot_id,transaction_id)
    connection.sendall(b'BRUPLOAD'+key_field+boot_id.encode()+transaction_id.encode())
    plan=line(connection)
    if plan.get('state')!='ready':raise RuntimeError(plan)
    return plan,connection

def authenticate(connection,key,boot_id,transaction_id):
    plan,_=_authenticate(connection,key,boot_id,transaction_id)
    return plan

def upload(host,port,key,boot_id,transaction_id,kernel,initrd,activate=False,*,pace_bytes_per_second=None,broker=None):
    validate_pacing(pace_bytes_per_second)
    with receiver_connection(host, port, key, boot_id, 'update', **(broker or {})) as connection:
        apply_pacing(connection,pace_bytes_per_second)
        connection.settimeout(180)
        plan,connection=_authenticate(connection,key,boot_id,transaction_id)
        maximum = plan.get('kernel_max', LEGACY_KERNEL_MAX)
        if maximum not in (LEGACY_KERNEL_MAX, KERNEL_MAX) or len(kernel) > maximum:
            raise ValueError(f'Kernel payload exceeds the receiver slot capacity ({maximum} bytes)')
        connection.sendall(record(plan['generation'],plan['slot'],kernel,initrd))
        connection.sendall(kernel);connection.sendall(initrd)
        staged=line(connection)
        if staged.get('state')!='staged':raise RuntimeError(staged)
        if not activate:
            finish_request(connection);require_response_end(connection)
            return {'plan':plan,**staged}
        connection.sendall(b'ACTIVATE')
        finish_request(connection)
        activated=line(connection);require_response_end(connection)
        if activated.get('state')!='activated':raise RuntimeError(activated)
        return {'plan':plan,**activated}

def promote(host,port,key,boot_id,transaction_id,expected_slot,kernel,initrd,activate=False,*,expected_generation=None,broker=None):
    """Select a verified older payload; caller must persist the transaction ID.

    A missing reply after ACTIVATE is uncertain, never automatically retried.
    The exact local payload identity must match the on-disk older selector.
    """
    for value in (boot_id,transaction_id):
        if len(value)!=32 or any(c not in '0123456789abcdef' for c in value):raise ValueError('Expected 32 lowercase hex characters')
    if expected_slot not in (0,1):raise ValueError('Expected slot 0 or 1')
    with receiver_connection(host, port, key, boot_id, 'update', **(broker or {})) as connection:
        connection.settimeout(180)
        connection,key_field=binary_stream(connection,key,2,2,boot_id,transaction_id)
        connection.sendall(b'BRPROMOT'+key_field+boot_id.encode()+transaction_id.encode())
        plan=line(connection)
        if (plan.get('state')!='promote_ready' or plan.get('slot')!=expected_slot or
            (expected_generation is not None and plan.get('generation')!=expected_generation)):raise RuntimeError(plan)
        connection.sendall(record(plan['generation'],expected_slot,kernel,initrd))
        staged=line(connection)
        if staged.get('state')!='staged':raise RuntimeError(staged)
        if not activate:
            finish_request(connection);require_response_end(connection)
            return {'plan':plan,**staged}
        connection.sendall(b'ACTIVATE')
        finish_request(connection)
        result=line(connection);require_response_end(connection)
        if result.get('state')!='promoted' or result.get('generation')!=plan['generation'] or result.get('slot')!=expected_slot:raise RuntimeError(result)
        return {'plan':plan,**result}
