// QR code panic screen — renders CPU state as a scannable QR code.
//
// Pipeline: PanicCPURegs → binary packet → Base45 → Nayuki QR → framebuffer
//
// Uses Base45 encoding (alphanumeric mode) so the QR is readable by any
// phone camera app.  Multi-page support splits data across multiple QR
// codes if a single QR cannot hold it all.

#include "panic_qr.h"
#include "panic_pairing_privacy.h"
#include "intel_bdw_exec_snapshot.h"
#include "panic_qr_layout.h"
#include "base45.h"
#if defined(BROOK_GENERIC_INSTALL)
#include "debug_bridge_v3.h"
#endif
#include "debug_overlay.h"
#include "serial.h"
#include "string.h"
#if defined(BROOK_AHCI_PANIC_TEST) || defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_AUTO_RECOVERY)
#include "ahci_readonly.h"
#endif

extern "C" {
#include "qrcodegen.h"
#include "lz4.h"
}

namespace brook {

static constexpr uint32_t PANIC_FULL_PAYLOAD_MAX=49152;
static uint8_t g_capturedPacket[sizeof(PanicHeader) + PANIC_FULL_PAYLOAD_MAX];
static uint32_t g_capturedPacketBytes = 0;
static uint8_t g_displayPacket[sizeof(PanicHeader) + 4096];
static uint32_t g_displayPacketBytes=0;
static BdwGpuCapture g_gpuCapture{};
static uint32_t g_gpuCaptureReady=0;
void PanicSetGpuCapture(const BdwGpuCapture& capture){
    __atomic_store_n(&g_gpuCaptureReady,0,__ATOMIC_RELAXED);
    g_gpuCapture=capture;
    __atomic_store_n(&g_gpuCaptureReady,1,__ATOMIC_RELEASE);
}

bool PanicCapturedPacket(const uint8_t** data, uint32_t* bytes)
{
    if (!data || !bytes) return false;
    const uint32_t length = __atomic_load_n(&g_capturedPacketBytes, __ATOMIC_ACQUIRE);
    *data = length ? g_capturedPacket : nullptr;
    *bytes = length;
    return length != 0;
}

// Maximum Base45 chars that fit in a single QR (Version 25, Low ECC, alphanumeric)
// Version 25 = 117 modules → very scannable at 3px/module on a 1024x768 screen.
// Alphanumeric capacity at Low ECC: 3057 chars.
// We leave headroom for the per-page PanicHeader (Base45-encoded ~12 chars).
static constexpr uint32_t QR_MAX_ALPHANUMERIC_CHARS = 3000;

// Max binary payload bytes per page (before Base45 expansion).
// Base45 expands 2 bytes → 3 chars, so maxBytes ≈ maxChars * 2 / 3
static constexpr uint32_t QR_MAX_PAYLOAD_BYTES_PER_PAGE =
    (QR_MAX_ALPHANUMERIC_CHARS * 2) / 3 - sizeof(PanicHeader);

// Assemble the binary panic payload (TLV packets, no header — header added per page)
static uint32_t BuildPanicPayload(uint8_t* buf, uint32_t bufLen,
                                  const PanicCPURegs* regs,
                                  const PanicStackTrace* trace,
                                  const PanicExceptionInfo* excInfo,
                                  const PanicProcessList* procList,
                                  const PanicSystemInfo* sysInfo,
                                  const PanicStackDump* stackDump,
                                  const PanicCpuList* cpuList,
                                  const char* message,
                                  const uint8_t* log, uint32_t logBytes,bool includeGpu=true)
{
    uint32_t messageLen=0;
    if(message) while(messageLen<PANIC_MESSAGE_MAX_BYTES && message[messageLen]) ++messageLen;
    // A panic may follow memory corruption. Never trust counts stored next
    // to the fixed-size diagnostic arrays when reading or sizing the packet.
    const uint8_t traceCount=trace->depth>PANIC_MAX_STACK_DEPTH?PANIC_MAX_STACK_DEPTH:trace->depth;
    const uint8_t processCount=procList?(procList->count>PANIC_MAX_PROCESSES?PANIC_MAX_PROCESSES:procList->count):0;
    const uint8_t cpuCount=cpuList?(cpuList->count>PANIC_MAX_CPUS_DUMP?PANIC_MAX_CPUS_DUMP:cpuList->count):0;
    const uint16_t stackBytes=stackDump?(stackDump->length>PANIC_STACK_DUMP_BYTES?PANIC_STACK_DUMP_BYTES:stackDump->length):0;
    uint32_t tracePayloadSize = 1 + traceCount * 8;

    uint32_t needed = sizeof(PanicPacketHeader) + sizeof(PanicCPURegs)
                    + sizeof(PanicPacketHeader) + tracePayloadSize;
    if (excInfo) needed += sizeof(PanicPacketHeader) + sizeof(PanicExceptionInfo);
    if (procList) needed += sizeof(PanicPacketHeader) + 1
                          + processCount * PANIC_PROCESS_ENTRY_WIRE_SIZE
                          + sizeof(PanicPacketHeader) + 1
                          + processCount * sizeof(PanicProcessExtEntry);
    if (sysInfo) needed += sizeof(PanicPacketHeader) + sizeof(PanicSystemInfo);
    if (cpuList) needed += sizeof(PanicPacketHeader) + 1
                         + cpuCount * sizeof(PanicCpuEntry);
    if (stackDump) needed += sizeof(PanicPacketHeader) + 8 + 2 + stackBytes;
    if (messageLen) needed += sizeof(PanicPacketHeader) + messageLen;
    needed += sizeof(PanicPacketHeader) + logBytes;

    if (bufLen < needed) return 0;

    uint32_t off = 0;
    auto appendRaw = [&](const void* data, uint32_t size) {
        auto* p = static_cast<const uint8_t*>(data);
        memcpy(buf + off, p, size);
        off += size;
    };

    // Packet 1: CPU registers
    PanicPacketHeader ph;
    ph.type = QR_PACKET_TYPE_CPU_REGS;
    ph.size = sizeof(PanicCPURegs);
    appendRaw(&ph, sizeof(ph));
    appendRaw(regs, sizeof(PanicCPURegs));

    // Packet 2: Stack trace
    ph.type = QR_PACKET_TYPE_STACK_TRACE;
    ph.size = tracePayloadSize;
    appendRaw(&ph, sizeof(ph));
    buf[off++] = traceCount;
    for (uint8_t d = 0; d < traceCount; d++)
        appendRaw(&trace->rip[d], 8);

    // Packet 3: Exception info (optional)
    if (excInfo)
    {
        ph.type = QR_PACKET_TYPE_EXCEPTION_INFO;
        ph.size = sizeof(PanicExceptionInfo);
        appendRaw(&ph, sizeof(ph));
        appendRaw(excInfo, sizeof(PanicExceptionInfo));
    }

    // Packet 4: Process list (optional) — STABLE 24-byte wire entries only.
    if (processCount > 0)
    {
        uint32_t plSize = 1 + processCount * PANIC_PROCESS_ENTRY_WIRE_SIZE;
        ph.type = QR_PACKET_TYPE_PROCESS_LIST;
        ph.size = plSize;
        appendRaw(&ph, sizeof(ph));
        buf[off++] = processCount;
        for (uint8_t i = 0; i < processCount; i++)
            // Only the first 24 bytes (pid/state/cpu/name/rip) are on the wire.
            appendRaw(&procList->entries[i], PANIC_PROCESS_ENTRY_WIRE_SIZE);

        // Packet 4b: Process reap-gate extension (BRO-176). Optional, self-
        // describing TLV — old decoders skip it; new ones merge by pid.
        uint32_t extSize = 1 + processCount * sizeof(PanicProcessExtEntry);
        ph.type = QR_PACKET_TYPE_PROCESS_EXT;
        ph.size = extSize;
        appendRaw(&ph, sizeof(ph));
        buf[off++] = processCount;
        for (uint8_t i = 0; i < processCount; i++)
        {
            const PanicProcessEntry& e = procList->entries[i];
            PanicProcessExtEntry x;
            x.pid           = e.pid;
            x.tgid          = e.tgid;
            x.asLiveThreads = e.asLiveThreads;
            x.refCount      = e.refCount;
            x.flags         = e.flags;
            x.reserved      = 0;
            appendRaw(&x, sizeof(x));
        }
    }

    // Packet 5: System info (optional)
    if (sysInfo)
    {
        ph.type = QR_PACKET_TYPE_SYSTEM_INFO;
        ph.size = sizeof(PanicSystemInfo);
        appendRaw(&ph, sizeof(ph));
        appendRaw(sysInfo, sizeof(PanicSystemInfo));
    }

    // Packet 5b: Per-CPU state (optional TLV extension)
    if (cpuCount > 0)
    {
        uint32_t clSize = 1 + cpuCount * sizeof(PanicCpuEntry);
        ph.type = QR_PACKET_TYPE_CPU_STATE;
        ph.size = clSize;
        appendRaw(&ph, sizeof(ph));
        buf[off++] = cpuCount;
        for (uint8_t i = 0; i < cpuCount; i++)
            appendRaw(&cpuList->entries[i], sizeof(PanicCpuEntry));
    }

    // Packet 6: Stack dump (optional)
    if (stackBytes > 0)
    {
        uint32_t sdSize = 8 + 2 + stackBytes;  // rsp + length + data
        ph.type = QR_PACKET_TYPE_STACK_DUMP;
        ph.size = sdSize;
        appendRaw(&ph, sizeof(ph));
        appendRaw(&stackDump->rsp, 8);
        appendRaw(&stackBytes, 2);
        appendRaw(stackDump->data, stackBytes);
    }

    if (messageLen) {
        ph.type = QR_PACKET_TYPE_MESSAGE;
        ph.size = messageLen;
        appendRaw(&ph, sizeof(ph));
        appendRaw(message, messageLen);
    }
    ph.type = QR_PACKET_TYPE_LOG_TAIL;
    ph.size = logBytes;
    appendRaw(&ph,sizeof(ph));
    appendRaw(log,logBytes);
    // Optional diagnostics never displace the core panic report. The worker
    // publishes a fixed-size copy before panic; no GPU or heap access here.
    if(includeGpu && __atomic_load_n(&g_gpuCaptureReady,__ATOMIC_ACQUIRE) && g_gpuCapture.count<=4 &&
       off<=bufLen && sizeof(ph)+16<=bufLen-off){
        const uint32_t packetOffset=off;ph.type=QR_PACKET_TYPE_GPU_CAPTURE;ph.size=0;appendRaw(&ph,sizeof(ph));
        const uint32_t version=4,requested=g_gpuCapture.requested,reserved=0;uint32_t written=0;
        appendRaw(&version,4);const uint32_t countOffset=off;appendRaw(&written,4);appendRaw(&requested,4);appendRaw(&reserved,4);
        for(uint32_t i=0;i<g_gpuCapture.count && bufLen-off>=24;++i){
            const auto& entry=g_gpuCapture.entries[i];uint32_t length=entry.bytes;
            if(length>sizeof(entry.data))length=sizeof(entry.data);
            if(length>bufLen-off-24)length=bufLen-off-24;
            appendRaw(&entry.address,8);appendRaw(&entry.size,8);appendRaw(&length,4);appendRaw(&reserved,4);
            appendRaw(entry.data,length);++written;
        }
        memcpy(buf+countOffset,&written,4);const uint32_t size=off-packetOffset-sizeof(ph);
        memcpy(buf+packetOffset+4,&size,4);
    }
#if defined(BROOK_GENERIC_INSTALL)
    if (off <= bufLen) off += DebugBridgeV3AppendBootIdentity(buf + off, bufLen - off);
#endif
    return off;
}

// Emit the binary packet as hex to serial for host-side capture.
__attribute__((noinline)) static void DumpPacketToSerial(const uint8_t* data, uint32_t len)
{
    // The exception handler suppresses ordinary serial writers while it owns
    // the crash dump. Emit directly: taking its reserved ticket lock here
    // would either suppress the structured packet or deadlock the handler.
    for (const char* p = "PANIC_HEX:"; *p; ++p) SerialPanicPutChar(*p);
    static const char hex[] = "0123456789ABCDEF";
    for (uint32_t i = 0; i < len; i++)
    {
        SerialPanicPutChar(hex[data[i] >> 4]);
        SerialPanicPutChar(hex[data[i] & 0x0F]);
    }
    SerialPanicPutChar('\n');
}

// Build a page buffer: PanicHeader + chunk of payload, then Base45-encode it.
// Returns length of Base45 string (excluding null terminator), or 0 on failure.
static uint32_t BuildBase45Page(char* b45Buf, uint32_t b45BufLen,
                                const uint8_t* payload, uint32_t payloadLen,
                                uint8_t page, uint8_t pageCount, uint8_t version)
{
    // Prepend the per-page PanicHeader to this chunk
    static uint8_t pageBuf[2048];
    uint32_t pageDataLen = sizeof(PanicHeader) + payloadLen;
    if (pageDataLen > sizeof(pageBuf)) return 0;

    PanicHeader hdr;
    hdr.magic     = QR_MAGIC_BYTE;
    hdr.version   = version;
    hdr.page      = page;
    hdr.pageCount = pageCount;
    hdr.pad       = QR_HEADER_PAD;
    memcpy(pageBuf, &hdr, sizeof(hdr));
    memcpy(pageBuf + sizeof(hdr), payload, payloadLen);

    int result = Base45Encode(b45Buf, b45BufLen, pageBuf, pageDataLen);
    if (result < 0)
    {
        SerialPanicPuts("PANIC QR: Base45 encode failed\n");
        return 0;
    }
    return static_cast<uint32_t>(result);
}

// Render a single QR code to framebuffer at a given X origin.
static void RenderQRToFramebuffer(uint32_t* fb, uint32_t fbWidth, uint32_t fbHeight,
                                   uint32_t fbStride, const uint8_t* qrcode,
                                   uint32_t originX, uint32_t originY,
                                   uint32_t pixelsPerModule)
{
    int size = qrcodegen_getSize(qrcode);
    uint32_t strideQuads = fbStride / 4;

    const uint32_t moduleBlack = 0x00000000;
    const uint32_t moduleWhite = 0xFFFFFFFF - (QR_CONTRAST * 0x11111111);

    // Inverted mode: white modules on black background (like Enkel's QRDump for text)
    const uint32_t moduleColour = QR_INVERT_MODULES ? moduleWhite : moduleBlack;
    const uint32_t bgColour     = QR_INVERT_MODULES ? moduleBlack : moduleWhite;

    for (int y = -QR_BORDER_WIDTH; y < size + QR_BORDER_WIDTH; ++y)
    {
        for (int x = -QR_BORDER_WIDTH; x < size + QR_BORDER_WIDTH; ++x)
        {
            bool valid = (x >= 0 && x < size && y >= 0 && y < size);
            bool set = valid && qrcodegen_getModule(qrcode, x, y);
            uint32_t colour = set ? moduleColour : bgColour;

            for (uint32_t my = 0; my < pixelsPerModule; ++my)
            {
                for (uint32_t mx = 0; mx < pixelsPerModule; ++mx)
                {
                    uint32_t px = originX + static_cast<uint32_t>(
                        (x + QR_BORDER_WIDTH) * static_cast<int>(pixelsPerModule)) + mx;
                    uint32_t py = originY + static_cast<uint32_t>(
                        (y + QR_BORDER_WIDTH) * static_cast<int>(pixelsPerModule)) + my;
                    if (px < fbWidth && py < fbHeight)
                        fb[py * strideQuads + px] = colour;
                }
            }
        }
    }
}

void PanicPreparePacket(const PanicCPURegs* regs,
                   const PanicStackTrace* trace,
                   const PanicExceptionInfo* excInfo,
                   const PanicProcessList* procList,
                   const PanicSystemInfo* sysInfo,
                   const PanicStackDump* stackDump,
                   const PanicCpuList* cpuList,
                   const char* message)
{
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    PanicCPURegs redacted{};
    if (PanicPairingProtectRawState()) {
        redacted = PanicPairingRedactedRegisters(*regs);
        regs = &redacted;
        stackDump = nullptr;
    }
#endif
    __atomic_store_n(&g_capturedPacketBytes, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_displayPacketBytes,0,__ATOMIC_RELEASE);
    // Step 1: Build binary TLV payload (no header yet — added per page)
    static uint8_t payloadBuf[PANIC_FULL_PAYLOAD_MAX];
    static uint8_t logBuf[1+PANIC_LOG_MAX_BYTES];
    const int logBytes=DebugOverlayTryPanicSnapshot(reinterpret_cast<char*>(logBuf+1),PANIC_LOG_MAX_BYTES);
    logBuf[0]=logBytes<0?1:0;
    const uint32_t logSize=1+(logBytes<0?0:static_cast<uint32_t>(logBytes));
    uint32_t payloadLen = BuildPanicPayload(payloadBuf, sizeof(payloadBuf),
                                            regs, trace, excInfo, procList,
                                            sysInfo, stackDump, cpuList, message, logBuf, logSize);
    if (payloadLen == 0)
    {
        SerialPanicPuts("PANIC QR: payload build failed\n");
        return;
    }

    SerialPrintf("PANIC QR: payload %u bytes\n", payloadLen);

    // Step 1b: Compress with LZ4
    static uint8_t compressedBuf[PANIC_FULL_PAYLOAD_MAX];
    int compressedLen = LZ4_compress_default(
        reinterpret_cast<const char*>(payloadBuf),
        reinterpret_cast<char*>(compressedBuf + 4),  // leave 4 bytes for uncompressed size
        static_cast<int>(payloadLen),
        static_cast<int>(sizeof(compressedBuf) - 4));

    // Prepend uncompressed size (little-endian u32) so decoder knows output buffer size
    const uint8_t* dataToEncode;
    uint32_t dataLen;
    if (compressedLen > 0 && static_cast<uint32_t>(compressedLen + 4) < payloadLen)
    {
        // Compression helped — prefix with original size
        compressedBuf[0] = static_cast<uint8_t>(payloadLen & 0xFF);
        compressedBuf[1] = static_cast<uint8_t>((payloadLen >> 8) & 0xFF);
        compressedBuf[2] = static_cast<uint8_t>((payloadLen >> 16) & 0xFF);
        compressedBuf[3] = static_cast<uint8_t>((payloadLen >> 24) & 0xFF);
        dataLen = static_cast<uint32_t>(compressedLen) + 4;
        dataToEncode = compressedBuf;
        SerialPrintf("PANIC QR: LZ4 compressed %u → %u bytes\n", payloadLen, dataLen);
    }
    else
    {
        // Compression didn't help — use raw payload
        dataToEncode = payloadBuf;
        dataLen = payloadLen;
        SerialPrintf("PANIC QR: LZ4 compression skipped (no benefit)\n");
    }

    // Publish the packet before either transport consumes it.
    {
        PanicHeader hdr;
        hdr.magic     = QR_MAGIC_BYTE;
        hdr.version   = (dataToEncode == compressedBuf) ? QR_VERSION : QR_VERSION_RAW;
        hdr.page      = 0;
        hdr.pageCount = 1;
        hdr.pad       = QR_HEADER_PAD;
        memcpy(g_capturedPacket, &hdr, sizeof(hdr));
        memcpy(g_capturedPacket + sizeof(hdr), dataToEncode, dataLen);
        __atomic_store_n(&g_capturedPacketBytes, sizeof(hdr) + dataLen, __ATOMIC_RELEASE);
    }

    // QR has four pages. If the full disk record will not fit, encode a
    // separate complete core report rather than displaying truncated pages.
    if(dataLen>QR_MAX_PAYLOAD_BYTES_PER_PAGE*QR_MAX_PAGES){
        static uint8_t core[4096],compressedCore[4096];
        const uint32_t coreLen=BuildPanicPayload(core,sizeof(core),regs,trace,excInfo,procList,sysInfo,stackDump,cpuList,message,logBuf,logSize,false);
        if(coreLen){
            const int n=LZ4_compress_default(reinterpret_cast<const char*>(core),reinterpret_cast<char*>(compressedCore+4),coreLen,sizeof(compressedCore)-4);
            const bool compressed=n>0 && uint32_t(n+4)<coreLen;
            if(compressed){compressedCore[0]=uint8_t(coreLen);compressedCore[1]=uint8_t(coreLen>>8);compressedCore[2]=uint8_t(coreLen>>16);compressedCore[3]=uint8_t(coreLen>>24);}
            const uint32_t size=compressed?uint32_t(n+4):coreLen;
            const PanicHeader hdr{QR_MAGIC_BYTE,uint8_t(compressed?QR_VERSION:QR_VERSION_RAW),0,1,QR_HEADER_PAD};
            memcpy(g_displayPacket,&hdr,sizeof(hdr));memcpy(g_displayPacket+sizeof(hdr),compressed?compressedCore:core,size);
            __atomic_store_n(&g_displayPacketBytes,sizeof(hdr)+size,__ATOMIC_RELEASE);
        }
    }

#if defined(BROOK_AHCI_PANIC_TEST) || defined(BROOK_SSD_GUARD_PENDING_TEST) || defined(BROOK_SSD_AUTO_RECOVERY)
    // Attempt persistence before serial hex output and display operations.
    AhciPanicTestCapture();
#endif
    // Also dump hex to serial for host-side capture (crash_decoder.py --hex).
    const uint32_t displayBytes=__atomic_load_n(&g_displayPacketBytes,__ATOMIC_ACQUIRE);
    if(displayBytes){SerialPanicPuts("PANIC: full capture is in disk journal; serial/QR contain core report\n");DumpPacketToSerial(g_displayPacket,displayBytes);}
    else DumpPacketToSerial(g_capturedPacket, sizeof(PanicHeader) + dataLen);
}

void PanicRenderPreparedQR(uint32_t* fbBase, uint32_t fbWidth, uint32_t fbHeight,
                           uint32_t fbStride)
{
    const uint8_t* packet=nullptr;
    uint32_t packetBytes=0;
    if (!PanicCapturedPacket(&packet,&packetBytes) || packetBytes<=sizeof(PanicHeader)) return;
    const uint32_t displayBytes=__atomic_load_n(&g_displayPacketBytes,__ATOMIC_ACQUIRE);
    if(displayBytes){packet=g_displayPacket;packetBytes=displayBytes;}
    const auto* hdr=reinterpret_cast<const PanicHeader*>(packet);
    const uint8_t* dataToEncode=packet+sizeof(PanicHeader);
    const uint32_t dataLen=packetBytes-sizeof(PanicHeader);

    // The serial crash record must also be available on headless systems or
    // when the framebuffer could not be initialized. No drawing is possible.
    if (!fbBase || !fbWidth || !fbHeight || fbStride / 4 < fbWidth)
        return;

    // Step 2: Calculate pagination
    uint32_t maxPerPage = QR_MAX_PAYLOAD_BYTES_PER_PAGE;
    uint8_t pageCount = static_cast<uint8_t>((dataLen + maxPerPage - 1) / maxPerPage);
    if (pageCount == 0) pageCount = 1;
    if (pageCount > QR_MAX_PAGES) pageCount = QR_MAX_PAGES;

    SerialPrintf("PANIC QR: %u pages (max %u bytes/page)\n", pageCount, maxPerPage);

    // Calculate QR layout: position pages horizontally in the right column
    uint32_t qrAreaX = fbWidth * 55 / 100;
    uint32_t qrAreaW = fbWidth - qrAreaX;

    // Step 2b: render a small STATIC "ingest URL" QR at the top of the QR column.
    // Scanning it opens the Brook panic scanner site, which then reads the dense
    // payload QR(s) below.  Kept separate so the payload stays full-density (see
    // PANIC_INGEST_URL note in panic_qr.h).  Failure here is non-fatal.
    uint32_t urlBandH = 60; // below panic banner; reserve footer below payload
    {
        static uint8_t urlQrBuf[qrcodegen_BUFFER_LEN_MAX];
        static uint8_t urlTmpBuf[qrcodegen_BUFFER_LEN_MAX];
        if (qrcodegen_encodeText(PANIC_INGEST_URL, urlTmpBuf, urlQrBuf,
                                 qrcodegen_Ecc_MEDIUM,
                                 qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                                 qrcodegen_Mask_AUTO, true))
        {
            int urlSize = qrcodegen_getSize(urlQrBuf);
            const auto placement=FitPanicQr({qrAreaX,60,qrAreaW,fbHeight>100?fbHeight/4:0},
                static_cast<uint32_t>(urlSize+2*QR_BORDER_WIDTH),QR_PIXELS_PER_MODULE,0,1);
            if(placement.scale) {
                RenderQRToFramebuffer(fbBase,fbWidth,fbHeight,fbStride,urlQrBuf,
                                      placement.x,placement.y,placement.scale);
                urlBandH=placement.y+placement.side+16;
            }
            SerialPanicPuts("PANIC QR: ingest URL QR rendered (" PANIC_INGEST_URL ")\n");
        }
    }

    // Step 3: Encode and render each page
    static char b45Buf[4096];
    static uint8_t qrBuf[qrcodegen_BUFFER_LEN_MAX];
    static uint8_t tempBuf[qrcodegen_BUFFER_LEN_MAX];

    // Use v2 (compressed) or v1 (raw) version in QR headers
    uint8_t qrVersion = hdr->version;

    for (uint8_t page = 0; page < pageCount; page++)
    {
        uint32_t chunkStart = page * maxPerPage;
        uint32_t chunkLen = dataLen - chunkStart;
        if (chunkLen > maxPerPage) chunkLen = maxPerPage;

        // Base45 encode this page
        uint32_t b45Len = BuildBase45Page(b45Buf, sizeof(b45Buf),
                                          dataToEncode + chunkStart, chunkLen,
                                          page, pageCount, qrVersion);
        if (b45Len == 0)
        {
            SerialPrintf("PANIC QR: page %u Base45 encode failed\n", page);
            continue;
        }

        SerialPrintf("PANIC QR: page %u: %u bytes → %u Base45 chars\n",
                     page, chunkLen, b45Len);

        // Also dump the Base45 text to serial for phone-scan-equivalent testing
        SerialPanicPuts("PANIC_B45_P");
        {
            char pageStr[2] = { static_cast<char>('0' + page), '\0' };
            SerialPanicPuts(pageStr);
        }
        SerialPanicPuts(":");
        SerialPanicPuts(b45Buf);
        SerialPanicPuts("\n");

        // Generate QR code using alphanumeric mode (encodeText auto-selects)
        bool ok = qrcodegen_encodeText(b45Buf, tempBuf, qrBuf,
                                        qrcodegen_Ecc_LOW,
                                        qrcodegen_VERSION_MIN,
                                        qrcodegen_VERSION_MAX,
                                        qrcodegen_Mask_AUTO, true);
        if (!ok)
        {
            SerialPrintf("PANIC QR: page %u QR generation failed\n", page);
            continue;
        }

        int qrSize = qrcodegen_getSize(qrBuf);
        SerialPrintf("PANIC QR: page %u: QR %d modules\n", page, qrSize);

        const uint32_t available=fbHeight>urlBandH+40?fbHeight-urlBandH-40:0;
        const auto placement=FitPanicQr({qrAreaX,urlBandH,qrAreaW,available},
            static_cast<uint32_t>(qrSize+2*QR_BORDER_WIDTH),QR_PIXELS_PER_MODULE,page,pageCount);
        if(!placement.scale) {
            SerialPrintf("PANIC QR: page %u cannot fit; serial dump retained\n",page);
            continue;
        }
        RenderQRToFramebuffer(fbBase,fbWidth,fbHeight,fbStride,qrBuf,
                              placement.x,placement.y,placement.scale);

    }

    SerialPanicPuts("PANIC QR: rendered to framebuffer\n");
}

void PanicRenderQR(uint32_t* fbBase, uint32_t fbWidth, uint32_t fbHeight,
                   uint32_t fbStride, const PanicCPURegs* regs,
                   const PanicStackTrace* trace, const PanicExceptionInfo* excInfo,
                   const PanicProcessList* procList, const PanicSystemInfo* sysInfo,
                   const PanicStackDump* stackDump, const PanicCpuList* cpuList,
                   const char* message)
{
    PanicPreparePacket(regs,trace,excInfo,procList,sysInfo,stackDump,cpuList,message);
    PanicRenderPreparedQR(fbBase,fbWidth,fbHeight,fbStride);
}

} // namespace brook
