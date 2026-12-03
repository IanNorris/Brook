#include "debug_bridge_ro_policy.h"

#include "bridge_reply.h"
#include "compositor.h"
#include "memory/heap.h"
#include "net.h"
#include "session_lock.h"
#include "vfs_path.h"
#include "../../shared/brook_debug_frame.h"

namespace brook {
namespace {

using Reply=BridgeReplyBuffer<DebugChannelSend>;
constexpr uint64_t RoFrameOwner=~uint64_t{0};
constexpr uint32_t ChunkBytes=65536;

void Error(const char* message)
{
    Reply reply;reply.text("{\"ro_error\":");reply.quoted(message);reply.text("}\n");reply.send();
}

bool ReadRange(const char*& text,uint64_t& offset,uint64_t& count)
{
    return DebugRoNumber(text,offset,uint64_t{1}<<40) && *text++==' ' &&
        DebugRoNumber(text,count,ChunkBytes) && count;
}

void Bytes(Reply& reply,const uint8_t* data,uint32_t count)
{
    static constexpr char hex[]="0123456789abcdef";
    reply.text(",\"data\":\"");
    for(uint32_t i=0;i<count;++i) {
        reply.append(hex[data[i]>>4]);reply.append(hex[data[i]&15]);
    }
    reply.text("\"}\n");reply.send();
}

bool SameFile(const VnodeStat& a,const VnodeStat& b)
{
    return a.dev==b.dev && a.ino==b.ino && a.size==b.size && a.mode==b.mode && b.nlink==1 &&
        a.mtime.sec==b.mtime.sec && a.mtime.nsec==b.mtime.nsec &&
        a.ctime.sec==b.ctime.sec && a.ctime.nsec==b.ctime.nsec;
}

void Artifact(const char* text)
{
    uint64_t offset=0,length=0;
    if(!ReadRange(text,offset,length) || *text++!=' ' || !DebugRoArtifactAllowed(text)) {
        Error("Invalid read-only artifact path or range");return;
    }
    auto* data=static_cast<uint8_t*>(kmalloc(static_cast<uint32_t>(length)));
    if(!data) { Error("Artifact buffer unavailable");return; }
    VnodeStat before{},after{};
    int error=0;
    Vnode* node=VfsOpenReadOnlyArtifact(text,&before,&error);
    if(!node) {
        kfree(data);
        Reply reply;reply.text("{\"ro_error\":\"Artifact open refused\",");
        reply.field("errno",error<0?uint64_t(-error):0);reply.text("}\n");reply.send();return;
    }
    uint64_t position=offset;
    const int count=offset<=before.size?VfsRead(node,data,length,&position):-22;
    const int statError=VfsStat(node,&after);
    VfsClose(node);
    if(count<0) { kfree(data);Error("Artifact range could not be read");return; }
    if(statError || !SameFile(before,after) || static_cast<uint64_t>(count)>length ||
       static_cast<uint64_t>(count)>before.size-offset) {
        kfree(data);Error("Artifact changed during read");return;
    }
    Reply reply;reply.text("{\"ro_fetch_api\":1,");reply.field("bytes",count);
    reply.text(",");reply.field("size",before.size);
    reply.text(",");reply.field("device",before.dev);
    reply.text(",");reply.field("inode",before.ino);
    reply.text(",");reply.field("ctime_s",uint64_t(before.ctime.sec));
    reply.text(",");reply.field("ctime_ns",before.ctime.nsec);
    reply.text(",");reply.field("mtime_s",uint64_t(before.mtime.sec));
    reply.text(",");reply.field("mtime_ns",before.mtime.nsec);
    reply.text(",");reply.field("offset",offset);
    Bytes(reply,data,static_cast<uint32_t>(count));
    kfree(data);
}

void FrameInfo(const DebugFrameSnapshot& frame)
{
    Reply reply;reply.text("{\"ro_frame_api\":1,");reply.field("token",frame.token);
    reply.text(",");reply.field("state",static_cast<uint32_t>(frame.state));
    reply.text(",");reply.field("width",frame.width);
    reply.text(",");reply.field("height",frame.height);
    reply.text(",");reply.field("tick",frame.tick);
    reply.text(",");reply.field("epoch",frame.epoch);
    reply.text("}\n");reply.send();
}

void Frame(const char* text)
{
    uint64_t token=0;
    if(DebugRoPrefix(text,"release ") && DebugRoNumber(text,token,0xffffffffu) && token && !*text) {
        DebugChannelSend(CompositorReleaseDebugFrame(static_cast<uint32_t>(token),RoFrameOwner)?
            "{\"released\":true}\n":"{\"released\":false}\n");
        return;
    }
    if(SessionLocked()) { Error("Session is locked");return; }
    if(DebugRoPrefix(text,"request ")) {
        uint64_t flags=0,window=0,incarnation=0;
        constexpr uint32_t AllowedFlags=BROOK_DEBUG_FRAME_FLAG_CURSOR|BROOK_DEBUG_FRAME_FLAG_WINDOW_CROP;
        if(!DebugRoNumber(text,flags,AllowedFlags) || (flags & ~AllowedFlags) ||
           *text++!=' ' || !DebugRoNumber(text,window,0xffffffffu) ||
           *text++!=' ' || !DebugRoNumber(text,incarnation,~uint64_t{0}) || *text ||
           ((flags & BROOK_DEBUG_FRAME_FLAG_WINDOW_CROP)?(!window || !incarnation):(window || incarnation))) {
            Error("Invalid frame request");return;
        }
        int error=0;
        const auto frame=CompositorRequestDebugFrameOptions(RoFrameOwner,
            static_cast<uint32_t>(flags),static_cast<uint32_t>(window),incarnation,&error);
        if(error) { Error("Frame unavailable or excluded from capture");return; }
        FrameInfo(frame);return;
    }
    if(DebugRoPrefix(text,"status ") && DebugRoNumber(text,token,0xffffffffu) && token && !*text) {
        FrameInfo(CompositorDebugFrameStatus(static_cast<uint32_t>(token),RoFrameOwner));
        return;
    }
    uint64_t offset=0,length=0;
    if(!DebugRoPrefix(text,"read ") || !DebugRoNumber(text,token,0xffffffffu) || !token ||
       *text++!=' ' || !ReadRange(text,offset,length) || *text) {
        Error("Invalid frame operation or range");return;
    }
    auto* data=static_cast<uint8_t*>(kmalloc(static_cast<uint32_t>(length)));
    if(!data) { Error("Frame buffer unavailable");return; }
    const int64_t count=CompositorReadDebugFrame(static_cast<uint32_t>(token),RoFrameOwner,
        offset,data,static_cast<uint32_t>(length));
    if(count<0 || static_cast<uint64_t>(count)>length || SessionLocked()) {
        kfree(data);Error("Frame range unavailable");return;
    }
    Reply reply;reply.text("{\"ro_frame_api\":1,");reply.field("bytes",count);
    reply.text(",");reply.field("offset",offset);
    Bytes(reply,data,static_cast<uint32_t>(count));kfree(data);
}
}

bool DebugRoHandleCommand(const char* text)
{
    if(!DebugRoPrefix(text,"bridge ro "))return false;
    if(!DebugChannelReplyAuthenticated()) { Error("Authenticated bridge required");return true; }
    if(DebugRoEqual(text,"caps"))DebugChannelSend("{\"ro_api\":1,\"chunk_bytes\":65536}\n");
    else if(DebugRoPrefix(text,"fetch "))Artifact(text);
    else if(DebugRoPrefix(text,"frame "))Frame(text);
    else Error("Unknown read-only operation");
    return true;
}
} // namespace brook
