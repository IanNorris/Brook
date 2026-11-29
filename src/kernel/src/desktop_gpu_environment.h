#pragma once
#include <stdint.h>
namespace brook {
// Kernel-owned immutable launch environments. Mesa's virtio-specific driver
// and ICD overrides must not constrain machines without a virtio GPU backend.
template<uint32_t N> struct DesktopGpuEnvironment {
    const char* entries[N+4]{};
    const char* profileFontEntries[N+4]{};
    constexpr const char* const* forProfile(bool profileFonts) const {
        return profileFonts ? profileFontEntries : entries;
    }
};
struct DesktopMesaPaths { const char* dri; const char* gbm; const char* egl; };
constexpr bool DesktopTrustedGpuPath(uint32_t uid,uint16_t mode,bool isDir,bool isSymlink,bool expectDir) {
    return uid==0 && !(mode&0022) && !isSymlink && isDir==expectDir;
}
constexpr bool DesktopEnvPrefix(const char* value,const char* prefix) {
    while(*prefix)if(*value++!=*prefix++)return false;
    return true;
}
template<uint32_t N> constexpr DesktopGpuEnvironment<N> DesktopBuildGpuEnvironment(
    const char* const (&source)[N],bool virtio,bool direct,const DesktopMesaPaths* mesa=nullptr,const char* intelIcd=nullptr,
    bool shmPresent=false) {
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
    // Staged presentation is Mesa's software WSI. "noshm" makes its X11 path send each frame as
    // PutImage requests to the window, split at the maximum request length: Xwayland can commit
    // between the pieces of a large frame. shmPresent leaves MIT-SHM on, so a frame is one
    // PresentPixmap of a shared-memory pixmap.
    out.entries[count++]=direct?"MESA_VK_WSI_DEBUG=":shmPresent?"MESA_VK_WSI_DEBUG=sw":"MESA_VK_WSI_DEBUG=sw,noshm";
    out.entries[count++]=direct?"BROOK_VULKAN_PRESENTATION=direct":"BROOK_VULKAN_PRESENTATION=staged";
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
