#pragma once

#include <stdint.h>

namespace brook {

inline constexpr uint16_t DebugBridgeRoPort = 1237;

enum class DebugRoKind { Denied, Inspect, Fetch, Frame };

inline bool DebugRoPrefix(const char*& text,const char* prefix)
{
    const char* at=text;
    while(*prefix && *at==*prefix) { ++at;++prefix; }
    if(*prefix)return false;
    text=at;return true;
}

inline bool DebugRoEqual(const char* text,const char* expected)
{
    return DebugRoPrefix(text,expected) && !*text;
}

inline bool DebugRoNumber(const char*& text,uint64_t& value,uint64_t maximum)
{
    if(*text<'0' || *text>'9')return false;
    value=0;
    do {
        const unsigned digit=*text++-'0';
        if(digit>maximum || value>(maximum-digit)/10)return false;
        value=value*10+digit;
    } while(*text>='0' && *text<='9');
    return true;
}

inline bool DebugRoRange(const char* text,const char* prefix,uint64_t countLimit)
{
    uint64_t offset=0,count=0;
    return DebugRoPrefix(text,prefix) && DebugRoNumber(text,offset,0xffffffffu) &&
        *text++==' ' && DebugRoNumber(text,count,countLimit) && count && !*text;
}

inline bool DebugRoArtifactAllowed(const char* path)
{
    if(!path || *path!='/')return false;
    bool partStart=true;
    for(const char* p=path+1;*p;++p) {
        const char c=*p;
        if(c=='/') {
            if(partStart)return false;
            partStart=true;
        }else {
            if(!((c>='a' && c<='z') || (c>='A' && c<='Z') || (c>='0' && c<='9') ||
                 c=='-' || c=='_' || (c=='.' && !partStart)))return false;
            partStart=false;
        }
    }
    if(partStart)return false;
    if(DebugRoEqual(path,"/tmp/brook-desktop-stats.json"))return true;
    const char* tail=path;
    if(DebugRoPrefix(tail,"/tmp/brook-stamps-") || DebugRoPrefix(tail,"/tmp/PROF_")) {
        if(!*tail)return false;
        for(;*tail;++tail)if(*tail=='/')return false;
        return true;
    }
    if(DebugRoPrefix(tail,"/tmp/prof/") || DebugRoPrefix(tail,"/tmp/brook-profiler/"))return *tail;
    if(!DebugRoPrefix(tail,"/data/home/"))return false;
    return DebugRoPrefix(tail,"aq-") || DebugRoPrefix(tail,"prof/") || DebugRoPrefix(tail,"gfxcap/");
}

inline bool DebugRoBootToken(const char*& text,char terminator=' ')
{
    for(unsigned i=0;i<32;++i) {
        const char c=*text++;
        if(!((c>='0' && c<='9') || (c>='a' && c<='f')))return false;
    }
    return *text++==terminator;
}

// Input is a v3-authenticated printable command stripped of its reply envelope.
inline DebugRoKind DebugRoClassify(const char* text)
{
    if(!text)return DebugRoKind::Denied;
    if(DebugRoPrefix(text,"bridge guard ") && !DebugRoBootToken(text))return DebugRoKind::Denied;
    constexpr const char* inspection[]{
        "bridge epoch","bridge hardware caps","bridge job caps","bridge ui caps",
        "bridge status","bridge stats","bridge ro caps","bridge hardware tpm info",
        "audio stats","thermal status","thermal history","thermal graph","thermal power",
        "bridge features list","bridge features history","bridge slot status",
        "wait-stats status"
    };
    for(const char* entry:inspection)
        if(DebugRoEqual(text,entry))return DebugRoKind::Inspect;
    const char* ui=text;
    if((DebugRoPrefix(ui,"bridge ui windows ") || DebugRoPrefix(ui,"bridge ui apps ")) &&
       DebugRoBootToken(ui,'\0'))return DebugRoKind::Inspect;
    if(DebugRoRange(text,"bridge hardware logs ",64) ||
       DebugRoRange(text,"bridge hardware pci ",16))return DebugRoKind::Inspect;
    if(DebugRoPrefix(text,"bridge ro fetch "))return DebugRoKind::Fetch;
    if(DebugRoPrefix(text,"bridge ro frame "))return DebugRoKind::Frame;
    return DebugRoKind::Denied;
}

bool DebugRoHandleCommand(const char* text);

} // namespace brook
