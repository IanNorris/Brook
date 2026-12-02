#pragma once
#include <stdint.h>
namespace brook {
// Kernel-owned immutable launch environments. Mesa's virtio-specific driver
// and ICD overrides must not constrain machines without a virtio GPU backend.
template<uint32_t N> struct DesktopGpuEnvironment {
    const char* entries[N+6]{};
    const char* profileFontEntries[N+6]{};
    constexpr const char* const* forProfile(bool profileFonts) const {
        return profileFonts ? profileFontEntries : entries;
    }
};
struct DesktopMesaPaths { const char* dri; const char* gbm; const char* egl; };
constexpr bool DesktopTrustedGpuPath(uint32_t uid,uint16_t mode,bool isDir,bool isSymlink,bool expectDir) {
    return uid==0 && !(mode&0022) && !isSymlink && isDir==expectDir;
}
// A store path is immutable by convention, not by uid: on a single-user Nix
// store (the RTX desktop) every store file belongs to the store's owner, never
// root. A file is trusted when its fully resolved path lies inside /nix/store,
// every directory from the store item down and the file itself belong to root
// or the store owner and are not group/other writable, /nix and /nix/store are
// not writable by others (a group-writable store needs the sticky bit, as Nix's
// multi-user layout has), and every symlink followed to reach it (/nix/profile,
// buildEnv links) belongs to root or the store owner. A marker outside the
// store, or reached through a link someone else owns, is never trusted.
struct DesktopPathInfo { uint32_t uid=0; uint16_t mode=0; bool isDir=false, isSymlink=false; };
constexpr uint32_t DesktopStorePathMax=256;
constexpr bool DesktopStoreDirSafe(const DesktopPathInfo& s,uint32_t storeOwner) {
    return s.isDir && !s.isSymlink && (s.uid==0 || s.uid==storeOwner) &&
           !(s.mode&0002) && (!(s.mode&0020) || (s.mode&01000));
}
// lstat(const char*, DesktopPathInfo*) -> bool; readlink(const char*, char*, uint32_t cap) -> length or <0.
template<class Lstat,class Readlink>
bool DesktopTrustedStoreFile(const char* path,Lstat lstat,Readlink readlink) {
    constexpr uint32_t Max=DesktopStorePathMax;
    if(!path || path[0]!='/')return false;
    DesktopPathInfo nix{},store{};
    if(!lstat("/nix",&nix) || !lstat("/nix/store",&store))return false;
    const uint32_t owner=store.uid;
    if(!DesktopStoreDirSafe(store,owner) || !DesktopStoreDirSafe(nix,owner))return false;
    auto trusted=[&](uint32_t uid){return uid==0 || uid==owner;};
    char cur[Max]{};uint32_t curLen=0;      // the resolved prefix, no trailing '/'
    char rest[Max]{};uint32_t restLen=0;    // what is left to resolve
    while(path[restLen]){if(restLen+1>=Max)return false;rest[restLen]=path[restLen];++restLen;}
    uint32_t pos=0,links=0;
    for(;;) {
        while(pos<restLen && rest[pos]=='/')++pos;
        if(pos>=restLen)break;
        uint32_t end=pos;while(end<restLen && rest[end]!='/')++end;
        uint32_t after=end;while(after<restLen && rest[after]=='/')++after;
        const bool last=after>=restLen;
        const uint32_t n=end-pos;
        if(n==1 && rest[pos]=='.'){pos=end;continue;}
        if(n==2 && rest[pos]=='.' && rest[pos+1]=='.') {
            while(curLen && cur[curLen-1]!='/')--curLen;
            if(curLen)--curLen;
            cur[curLen]=0;pos=end;continue;
        }
        const uint32_t parentLen=curLen;
        if(curLen+1+n>=Max)return false;
        cur[curLen++]='/';
        for(uint32_t i=0;i<n;++i)cur[curLen++]=rest[pos+i];
        cur[curLen]=0;
        DesktopPathInfo st{};
        if(!lstat(cur,&st))return false;
        if(st.isSymlink) {
            if(!trusted(st.uid) || ++links>16)return false;
            char target[Max]{};
            const int got=readlink(cur,target,Max-1);
            if(got<=0 || uint32_t(got)>=Max)return false;
            target[got]=0;
            char next[Max]{};uint32_t nextLen=0;
            for(int i=0;i<got;++i)next[nextLen++]=target[i];
            if(end<restLen) {
                if(nextLen+1+(restLen-end)>=Max)return false;
                next[nextLen++]='/';
                for(uint32_t i=end;i<restLen;++i)next[nextLen++]=rest[i];
            }
            for(uint32_t i=0;i<nextLen;++i)rest[i]=next[i];
            restLen=nextLen;rest[restLen]=0;pos=0;
            curLen=target[0]=='/'?0:parentLen;cur[curLen]=0;
            continue;
        }
        if(!last && !st.isDir)return false;
        pos=end;
    }
    constexpr char prefix[]="/nix/store/";
    constexpr uint32_t prefixLen=sizeof(prefix)-1;
    if(curLen<=prefixLen)return false;
    for(uint32_t i=0;i<prefixLen;++i)if(cur[i]!=prefix[i])return false;
    // Every component from the store item down to the file, as resolved.
    for(uint32_t i=prefixLen+1;i<=curLen;++i) {
        if(i<curLen && cur[i]!='/')continue;
        const char saved=cur[i];cur[i]=0;
        DesktopPathInfo st{};
        const bool ok=lstat(cur,&st);
        cur[i]=saved;
        const bool file=i==curLen;
        if(!ok || st.isSymlink || !trusted(st.uid) || (st.mode&0022) || st.isDir==file)return false;
    }
    return true;
}
constexpr bool DesktopEnvPrefix(const char* value,const char* prefix) {
    while(*prefix)if(*value++!=*prefix++)return false;
    return true;
}
template<uint32_t N> constexpr DesktopGpuEnvironment<N> DesktopBuildGpuEnvironment(
    const char* const (&source)[N],bool virtio,bool direct,const DesktopMesaPaths* mesa=nullptr,const char* intelIcd=nullptr,
    bool nvFullscreenCopy=false,bool xwaylandDri3=false) {
    DesktopGpuEnvironment<N> out{};uint32_t count=0;
    for(uint32_t i=0;i<N && source[i];++i) {
        if(!virtio && (DesktopEnvPrefix(source[i],"MESA_LOADER_DRIVER_OVERRIDE=") ||
                       DesktopEnvPrefix(source[i],"VK_DRIVER_FILES=")))continue;
        if(!virtio && mesa) {
            if(DesktopEnvPrefix(source[i],"LIBGL_DRIVERS_PATH=")){out.entries[count++]=mesa->dri;continue;}
            if(DesktopEnvPrefix(source[i],"GBM_BACKENDS_PATH=")){out.entries[count++]=mesa->gbm;continue;}
            if(DesktopEnvPrefix(source[i],"__EGL_VENDOR_LIBRARY_DIRS=")){out.entries[count++]=mesa->egl;continue;}
        }
        out.entries[count++]=source[i];
    }
    if(!virtio && intelIcd){out.entries[count++]=intelIcd;out.entries[count++]="BROOK_I915_PARTIAL_CAPTURE=1";}
    out.entries[count++]=direct?"MESA_VK_WSI_DEBUG=":"MESA_VK_WSI_DEBUG=sw,noshm";
    out.entries[count++]=direct?"BROOK_VULKAN_PRESENTATION=direct":"BROOK_VULKAN_PRESENTATION=staged";
    if(nvFullscreenCopy)out.entries[count++]="BROOK_NV_FULLSCREEN_COPY=1";
    if(xwaylandDri3)out.entries[count++]="BROOK_XWAYLAND_DRI3=1";
    for(uint32_t i=0;i<count;++i) {
        const char* entry=out.entries[i];
        if(DesktopEnvPrefix(entry,"FONTCONFIG_FILE="))
            entry="FONTCONFIG_FILE=/nix/profile/etc/fonts/brook-selected.conf";
        else if(DesktopEnvPrefix(entry,"FONTCONFIG_PATH="))
            entry="FONTCONFIG_PATH=/nix/profile/etc/fonts";
        out.profileFontEntries[i]=entry;
    }
    return out;
}
}
