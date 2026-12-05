"""Bounded binary data plane. Public results contain metadata and paths only.

API 1's explicit getz/framez actions select independently compressed 64 KiB
chunks; get/frame retain their original uncompressed wire format. The digest
and final receipt always describe the uncompressed payload.
"""
import hashlib,json,os,platform,socket,stat,struct,sys,time,zlib
from pathlib import Path
import relay_client
from binary_bridge import BULK_OPERATIONS, binary_stream, finish_request, require_response_end

LIMIT=1024**3
def validate_pacing(rate):
    if rate is not None and (isinstance(rate,bool) or not isinstance(rate,int) or not 0<rate<=0x7fffffff):
        raise ValueError('Pacing rate must be a positive signed 32-bit byte-per-second value')
    if rate is not None and sys.platform != 'linux':
        raise OSError('SO_MAX_PACING_RATE is unavailable on this host')
    if rate is not None and not hasattr(socket,'SO_MAX_PACING_RATE') and platform.machine() not in ('x86_64','amd64'):
        raise OSError('SO_MAX_PACING_RATE is not known for this Linux architecture')

def apply_pacing(connection,rate):
    validate_pacing(rate)
    if rate is not None:
        connection.setsockopt(socket.SOL_SOCKET,getattr(socket,'SO_MAX_PACING_RATE',47),rate)

def identifier(value):
    if not isinstance(value,str) or len(value)!=32 or any(c not in '0123456789abcdef' for c in value):
        raise ValueError('Expected 32 lowercase hex characters')
    return value

def line(connection):
    data=bytearray()
    while len(data)<4096:
        byte=connection.recv(1)
        if not byte:raise ConnectionError('Bulk connection closed; inspect the original guest job before retrying')
        if byte==b'\n':
            result=json.loads(data)
            if not isinstance(result,dict):raise ValueError('Invalid bulk response')
            if result.get('state')=='failed':raise RuntimeError(result)
            return result
        data+=byte
    raise ValueError('Oversized bulk response')

def authenticate(connection,key,boot,transaction,action='get'):
    ids=b''.join(identifier(v).encode() for v in (boot,transaction))
    connection,key_field=binary_stream(connection,key,3,BULK_OPERATIONS[action],boot,transaction)
    connection.sendall(b'BRBULK01'+key_field+ids)
    if action not in ('put','disk'):
        finish_request(connection)
    ready=line(connection)
    if ready!={'state':'ready','bulk_api':1}:raise ValueError('Unsupported bulk receiver')
    return connection


def connect_receiver(host, port, key, boot, op, broker):
    if not relay_client.enabled():
        relay_client.require_direct_permission(op)
        return socket.create_connection((host, port), timeout=30)
    return relay_client.receiver_connection(host, port, key, boot, op, **(broker or {}))

def upload(host,port,key,boot,transaction,path,finalize=True,*,max_bytes=LIMIT,timeout=60,pace_bytes_per_second=None,broker=None):
    validate_pacing(pace_bytes_per_second)
    path=Path(path).resolve(strict=True)
    with path.open('rb') as source:
        before=os.fstat(source.fileno())
        if not stat.S_ISREG(before.st_mode) or not 0<=before.st_size<=max_bytes:raise ValueError('Source must be a regular file within the transfer limit')
        digest=hashlib.file_digest(source,'sha256').digest();source.seek(0)
        with connect_receiver(host,port,key,boot,"upload",broker) as connection:
            if pace_bytes_per_second is not None:
                # Linux SO_MAX_PACING_RATE is bytes/second. Never silently
                # ignore an unsupported option: this is a controlled test knob.
                apply_pacing(connection,pace_bytes_per_second)
            connection.settimeout(timeout);connection=authenticate(connection,key,boot,transaction,'put')
            connection.sendall(struct.pack('<Q',before.st_size)+digest)
            sent=0
            while sent<before.st_size:
                data=source.read(min(65536,before.st_size-sent))
                if not data:raise OSError('Source shortened during transfer')
                connection.sendall(data);sent+=len(data)
            after=os.fstat(source.fileno())
            if (before.st_size,before.st_mtime_ns,before.st_ctime_ns)!=(after.st_size,after.st_mtime_ns,after.st_ctime_ns):raise OSError('Source changed during transfer')
            staged=line(connection)
            if staged!={'state':'staged','published':False}:raise ValueError('Receiver did not verify staging')
            if not finalize:
                finish_request(connection);require_response_end(connection)
                return staged
            connection.sendall(b'FINALIZE');finish_request(connection)
            completed=line(connection);require_response_end(connection)
            if (completed.get('state'),completed.get('transaction_id'),completed.get('action'),completed.get('bytes'),completed.get('sha256'))!=('completed',transaction,'put',sent,digest.hex()):raise ValueError('Final receipt mismatch')
            return completed

def valid_frame_head(head):
    return type(head) is int and head in (0, 1)


def require_frame_head(meta, head):
    flags = meta.get('info_flags')
    observed = meta.get('head')
    if (meta.get('info_version') != 4 or meta.get('source_kind') != 8 or
        meta.get('request_flags') != 8 or type(flags) is not int or not flags & 16 or
        not valid_frame_head(observed) or observed != head):
        raise ValueError('Guest did not prove pixels from the requested NVIDIA head')


def download(host,port,key,boot,transaction,path,action='get',*,max_bytes=LIMIT,timeout=60,broker=None,expected_head=None):
    if expected_head is not None and (action != 'framez' or not valid_frame_head(expected_head) or isinstance(key,str)):
        raise ValueError('A valid head requires authenticated v3 framez')
    if action not in ('get','frame','getz','framez'):raise ValueError('Invalid download action')
    path=Path(path).absolute();partial=path.with_name(path.name+'.part')
    # Exclusive temporary creation; final no-replace publication occurs only
    # after payload hash AND the final guest receipt have both been verified.
    fd=os.open(partial,os.O_WRONLY|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW,0o600)
    try:
        with os.fdopen(fd,'wb') as output,connect_receiver(host,port,key,boot,"fetch",broker) as connection:
            connection.settimeout(timeout);connection=authenticate(connection,key,boot,transaction,action);meta=line(connection)
            count=meta.get('bytes')
            if meta.get('state')!='payload' or isinstance(count,bool) or not isinstance(count,int) or not 0<=count<=max_bytes:raise ValueError('Invalid binary extent')
            digest=meta.get('sha256')
            if not isinstance(digest,str) or len(digest)!=64 or any(c not in '0123456789abcdef' for c in digest):raise ValueError('Invalid payload hash')
            if action in ('frame','framez'):
                w,h=meta.get('width'),meta.get('height')
                if isinstance(w,bool) or isinstance(h,bool) or not isinstance(w,int) or not isinstance(h,int) or not 0<w<=4096 or not 0<h<=2160 or meta.get('format')!=1 or count!=w*h*4:raise ValueError('Invalid frame geometry')
            if expected_head is not None:
                require_frame_head(meta, expected_head)
            remaining=count;hasher=hashlib.sha256()
            while remaining:
                if action in ('getz','framez'):
                    def exact(n):
                        result=bytearray()
                        while len(result)<n:
                            piece=connection.recv(n-len(result))
                            if not piece:raise ConnectionError('Truncated compressed payload')
                            result.extend(piece)
                        return bytes(result)
                    rawlen,storedlen,codec=struct.unpack('<IIB',exact(9))
                    if rawlen!=min(65536,remaining) or storedlen<=0 or storedlen>rawlen:
                        raise ValueError('Invalid compressed chunk extent')
                    encoded=exact(storedlen)
                    if codec==0:
                        if storedlen!=rawlen:raise ValueError('Invalid raw chunk length')
                        data=encoded
                    elif codec==1:
                        if storedlen>=rawlen:raise ValueError('Invalid compressed chunk length')
                        decoder=zlib.decompressobj();data=decoder.decompress(encoded,rawlen+1)
                        if len(data)!=rawlen or not decoder.eof or decoder.unused_data or decoder.unconsumed_tail:
                            raise ValueError('Invalid compressed chunk')
                    else:raise ValueError('Unknown chunk codec')
                else:
                    data=connection.recv(min(65536,remaining))
                    if not data:raise ConnectionError('Truncated binary payload')
                output.write(data);hasher.update(data);remaining-=len(data)
            if hasher.hexdigest()!=digest:raise ValueError('Payload SHA256 mismatch')
            completed=line(connection);require_response_end(connection)
            if (completed.get('state'),completed.get('transaction_id'),completed.get('action'),completed.get('bytes'),completed.get('sha256'))!=('completed',transaction,action,count,digest):raise ValueError('Final receipt mismatch')
            output.flush();os.fsync(output.fileno())
        os.link(partial,path)
        return {**completed,'artifact_path':str(path),'payload':meta}
    finally:
        # Keep no unverified artifact under the public name. Never remove an
        # existing destination belonging to the user.
        partial.unlink(missing_ok=True)

def disk_download(host,port,key,boot,transaction,path,expected,max_bytes,on_event=lambda *_:None,*,broker=None):
    """Stream one pinned, read-only AHCI disk; never synthesize missing data.

    The caller must independently obtain the exact expected identity from the
    same boot and use a private destination directory. The guest export is not
    an atomic snapshot of a disk writable outside Brook's current boot policy.
    """
    keys=('sectors','logical_sector_bytes','physical_sector_bytes','port','model','serial')
    if not isinstance(expected,dict) or set(expected)!=set(keys):raise ValueError('Exact disk identity required')
    for keyname in keys[:4]:
        if type(expected[keyname]) is not int or expected[keyname]<0:raise ValueError('Invalid expected disk geometry')
    if not all(isinstance(expected[k],str) and expected[k] for k in keys[4:]):raise ValueError('Invalid expected disk identity')
    if type(max_bytes) is not int or max_bytes<=0:raise ValueError('Explicit maximum byte count required')
    path=Path(path).absolute();partial=path.with_name(path.name+'.part');published=False
    def exact(connection,n):
        data=bytearray()
        while len(data)<n:
            part=connection.recv(n-len(data))
            if not part:raise ConnectionError('Incomplete disk offer')
            data.extend(part)
        return bytes(data)
    def text_field(raw):
        zero=raw.find(b'\0')
        if zero<=0 or any(raw[zero:]) or any(c<32 or c>126 for c in raw[:zero]):raise ValueError('Invalid disk identity text')
        return raw[:zero].decode('ascii')
    fd=os.open(partial,os.O_RDWR|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW,0o600)
    try:
        with os.fdopen(fd,'w+b') as output,connect_receiver(host,port,key,boot,"bulk",broker) as connection:
            connection.settimeout(120);connection=authenticate(connection,key,boot,transaction,'disk')
            offer=exact(connection,154);magic,sectors,logical,physical,portnum,model,serial,offer_boot,offer_tx=struct.unpack('<8sQIII41s21s32s32s',offer)
            actual={'sectors':sectors,'logical_sector_bytes':logical,'physical_sector_bytes':physical,'port':portnum,'model':text_field(model),'serial':text_field(serial)}
            if magic!=b'BRDISK01' or offer_boot.decode('ascii')!=identifier(boot) or offer_tx.decode('ascii')!=identifier(transaction) or actual!=expected:
                raise ValueError('Disk offer does not match the pinned expected identity')
            if logical!=512 or not sectors or sectors>1<<48 or physical<512 or physical&(physical-1) or physical>16777216 or portnum>31:
                raise ValueError('Unsupported disk geometry')
            count=sectors*logical
            if count>max_bytes:raise ValueError('Disk exceeds explicit maximum')
            space=os.fstatvfs(output.fileno())
            if count>space.f_bavail*space.f_frsize:raise OSError('Insufficient destination space')
            on_event('offer_validated',{'identity':actual,'bytes':count})
            on_event('transferring',{'bytes_completed':0,'total_bytes':count})
            connection.sendall(b'READONLY');finish_request(connection);remaining=count;hasher=hashlib.sha256();last_progress=time.monotonic()
            while remaining:
                data=connection.recv(min(65536,remaining))
                if not data:raise ConnectionError('Truncated disk stream')
                output.write(data);hasher.update(data);remaining-=len(data)
                now=time.monotonic()
                if now-last_progress>=10 or not remaining:
                    on_event('transferring',{'bytes_completed':count-remaining,'total_bytes':count});last_progress=now
            completed=line(connection);require_response_end(connection);digest=hasher.hexdigest()
            if (completed.get('state'),completed.get('transaction_id'),completed.get('action'),completed.get('bytes'),completed.get('sha256'))!=('completed',transaction,'disk',count,digest):
                raise ValueError('Disk receipt or streaming checksum mismatch')
            connection.close() # The guest does not wait for the independent host reread.
            output.flush();os.fsync(output.fileno())
            on_event('guest_receipt',completed)
            output.seek(0);check=hashlib.sha256();verified=0;last_progress=time.monotonic()
            on_event('verifying',{'bytes_completed':0,'total_bytes':count})
            while True:
                data=output.read(1024*1024)
                if not data:break
                check.update(data);verified+=len(data);now=time.monotonic()
                if now-last_progress>=10 or verified>=count:
                    on_event('verifying',{'bytes_completed':verified,'total_bytes':count});last_progress=now
            independent=check.hexdigest()
            if independent!=digest or os.fstat(output.fileno()).st_size!=count:raise ValueError('Independent backup readback failed')
        os.link(partial,path);published=True
        on_event('published',{'artifact_path':str(path),'bytes':count,'sha256':digest})
        partial.unlink()
        directory_fd=os.open(path.parent,os.O_RDONLY|os.O_DIRECTORY|os.O_NOFOLLOW)
        try:os.fsync(directory_fd)
        except OSError:
            on_event('published_durability_uncertain',{'artifact_path':str(path)})
            raise
        finally:os.close(directory_fd)
        return {**completed,'artifact_path':str(path),'identity':actual,'independent_sha256':independent}
    finally:
        if not published:partial.unlink(missing_ok=True)

def frame_png(raw,output,metadata,crop=None):
    """Convert verified packed BGRA bytes on the host; no image JSON/base64.
    crop: optional {x,y,width,height} inside the frame (native pixels)."""
    w,h=metadata['width'],metadata['height']
    if metadata.get('format')!=1 or not 0<w<=4096 or not 0<h<=2160 or Path(raw).stat().st_size!=w*h*4:raise ValueError('Invalid frame artifact')
    x0,y0,cw,ch=0,0,w,h
    if crop is not None:
        x0,y0,cw,ch=(crop[k] for k in ('x','y','width','height'))
        if any(isinstance(v,bool) or not isinstance(v,int) for v in (x0,y0,cw,ch)) or x0<0 or y0<0 or cw<=0 or ch<=0 or x0+cw>w or y0+ch>h:
            raise ValueError('Crop is outside the frame')
    def chunk(stream,kind,data):
        stream.write(struct.pack('>I',len(data))+kind+data+struct.pack('>I',zlib.crc32(kind+data)&0xffffffff))
    with open(raw,'rb') as source,open(output,'xb') as target:
        target.write(b'\x89PNG\r\n\x1a\n');chunk(target,b'IHDR',struct.pack('>IIBBBBB',cw,ch,8,2,0,0,0));compressor=zlib.compressobj()
        for row in range(y0,y0+ch):
            source.seek((row*w+x0)*4)
            bgra=source.read(cw*4);rgb=bytearray(cw*3)
            rgb[0::3]=bgra[2::4];rgb[1::3]=bgra[1::4];rgb[2::3]=bgra[0::4]
            data=compressor.compress(b'\0'+rgb)
            if data:chunk(target,b'IDAT',data)
        chunk(target,b'IDAT',compressor.flush());chunk(target,b'IEND',b'')
    return str(Path(output).absolute())
