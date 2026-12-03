#include "desktop_gpu_environment.h"
#include "desktop_steam_environment.h"
#include <cassert>
#include <cstring>
#include <map>
#include <string>
using namespace brook;
// A tiny lstat/readlink model of the RTX profile layout.
struct FakeFs {
    struct Node { DesktopPathInfo info; std::string link; };
    std::map<std::string,Node> nodes;
    void dir(const std::string& p,uint32_t uid,uint16_t mode){nodes[p]={{uid,mode,true,false},{}};}
    void file(const std::string& p,uint32_t uid,uint16_t mode){nodes[p]={{uid,mode,false,false},{}};}
    void link(const std::string& p,uint32_t uid,const std::string& to){nodes[p]={{uid,0777,false,true},to};}
    bool trusted(const char* path) {
        auto lstat=[&](const char* p,DesktopPathInfo* out){auto i=nodes.find(p);if(i==nodes.end())return false;*out=i->second.info;return true;};
        auto readlink=[&](const char* p,char* buf,uint32_t cap)->int{auto i=nodes.find(p);
            if(i==nodes.end()||!i->second.info.isSymlink||i->second.link.size()>cap)return -22;
            std::memcpy(buf,i->second.link.data(),i->second.link.size());return int(i->second.link.size());};
        return DesktopTrustedStoreFile(path,lstat,readlink);
    }
};
static void StoreTrust() {
    const char* marker="/nix/profile/share/brook/xwayland-dri3";
    constexpr char item[]="/nix/store/cq8d-brook-rtx-desktop-xwayland-nvk";
    constexpr char addon[]="/nix/store/aa11-brook-xwayland-dri3";
    auto rtx=[&](uint32_t owner,uint16_t fileMode){
        FakeFs fs;
        fs.dir("/nix",owner,0755);fs.dir("/nix/store",owner,0755);
        fs.link("/nix/profile",owner,"/nix/var/nix/profiles/brook");
        fs.dir("/nix/var",owner,0755);fs.dir("/nix/var/nix",owner,0755);fs.dir("/nix/var/nix/profiles",owner,0755);
        fs.link("/nix/var/nix/profiles/brook",owner,"brook-19-link");
        fs.link("/nix/var/nix/profiles/brook-19-link",owner,item);
        fs.dir(item,owner,0555);fs.dir(std::string(item)+"/share",owner,0555);
        // buildEnv: the profile's share/brook is a link into the add-on's own store path (relative)
        fs.link(std::string(item)+"/share/brook",owner,"../../aa11-brook-xwayland-dri3/share/brook");
        fs.dir(addon,owner,0555);fs.dir(std::string(addon)+"/share",owner,0555);
        fs.dir(std::string(addon)+"/share/brook",owner,0555);
        fs.file(std::string(addon)+"/share/brook/xwayland-dri3",owner,fileMode);
        return fs;
    };
    // int30e on the RTX: a single-user store owned by uid 1000, marker 0644. Now admitted.
    {auto fs=rtx(1000,0644);assert(fs.trusted(marker));}
    {auto fs=rtx(1000,0444);assert(fs.trusted(marker));}
    {auto fs=rtx(0,0444);assert(fs.trusted(marker));}                  // root-owned store
    {auto fs=rtx(1000,0664);assert(!fs.trusted(marker));}               // group-writable marker
    {auto fs=rtx(1000,0646);assert(!fs.trusted(marker));}
    {auto fs=rtx(1000,0644);fs.nodes[std::string(addon)+"/share/brook/xwayland-dri3"].info.uid=1001;
     assert(!fs.trusted(marker));}                                     // another user's file
    {auto fs=rtx(1000,0644);fs.nodes[std::string(addon)+"/share"].info.mode=0775;
     assert(!fs.trusted(marker));}                                     // a writable directory on the path
    {auto fs=rtx(1000,0644);fs.nodes["/nix/store"].info.mode=0777;assert(!fs.trusted(marker));}
    {auto fs=rtx(0,0444);fs.nodes["/nix/store"].info.mode=01775;assert(fs.trusted(marker));}  // multi-user nixbld store
    {auto fs=rtx(0,0444);fs.nodes["/nix/store"].info.mode=0775;assert(!fs.trusted(marker));}  // group-writable, no sticky
    {auto fs=rtx(1000,0644);fs.nodes["/nix"].info.mode=0777;assert(!fs.trusted(marker));}
    {auto fs=rtx(1000,0644);fs.nodes["/nix/var/nix/profiles/brook"].info.uid=1001;
     assert(!fs.trusted(marker));}                                     // a link another user owns
    // A writable marker outside the store, reached through an owner-owned profile link.
    {auto fs=rtx(1000,0644);
     fs.link("/nix/var/nix/profiles/brook-19-link",1000,"/home/user/fake-profile");
     fs.dir("/home",0,0755);fs.dir("/home/user",1000,0755);fs.dir("/home/user/fake-profile",1000,0755);
     fs.dir("/home/user/fake-profile/share",1000,0755);fs.dir("/home/user/fake-profile/share/brook",1000,0755);
     fs.file("/home/user/fake-profile/share/brook/xwayland-dri3",1000,0444);
     assert(!fs.trusted(marker));}
    // .. escapes out of the store resolve lexically after links and are refused
    {auto fs=rtx(1000,0644);
     fs.link(std::string(item)+"/share/brook",1000,"../../../../etc/brook");
     fs.dir("/etc",0,0755);fs.dir("/etc/brook",0,0755);fs.file("/etc/brook/xwayland-dri3",0,0444);
     assert(!fs.trusted(marker));}
    {auto fs=rtx(1000,0644);fs.nodes.erase(std::string(addon)+"/share/brook/xwayland-dri3");assert(!fs.trusted(marker));}
    {auto fs=rtx(1000,0644);fs.dir(std::string(addon)+"/share/brook/xwayland-dri3",1000,0555);assert(!fs.trusted(marker));}
    {auto fs=rtx(1000,0644);   // a link loop
     fs.link("/nix/var/nix/profiles/brook-19-link",1000,"brook");assert(!fs.trusted(marker));}
    {auto fs=rtx(1000,0644);assert(!fs.trusted("/nix/store"));assert(!fs.trusted("relative/path"));
     assert(!fs.trusted(item));}                                       // a store directory is not a marker file
}
static bool has(const char* const* env,const char* value) {
    for(;*env;++env)if(!std::strcmp(*env,value))return true;
    return false;
}
static void SteamEnvironment() {
    assert(BrookSteamLaunchPath("/nix/profile/bin/brook-steam"));
    assert(BrookSteamLaunchPath("/nix/profile/bin/brook-steam-soft"));
    assert(BrookSteamLaunchPath(
        "/nix/store/sb0zh4yd9g78yrvkc6y0fgspjhk91dss-brook-steam-launcher-int30a/bin/brook-steam"));
    assert(!BrookSteamLaunchPath("/nix/profile/bin/hardware-login1"));
    assert(!BrookSteamLaunchPath("/nix/profile/bin/brook-steam-check"));
    assert(!BrookSteamLaunchPath("/data/home/bin/brook-steam"));
    assert(!BrookSteamLaunchPath("/nix/store/too-short-brook-steam-launcher/bin/brook-steam"));
    assert(!BrookSteamLaunchPath(
        "/nix/store/sb0zh4yd9g78yrvkc6y0fgspjhk91dss-brook-steam-launcher-spoof/bin/brook-steam-helper"));

    const char* otherSystemBus = "DBUS_SYSTEM_BUS_ADDRESS=unix:path=/tmp/user-bus";
    const char* sessionBus = "DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/brook-session-bus";
    const char* env[] = {"HOME=/data/home", BrookDesktopSystemBus, sessionBus,
                         otherSystemBus, BrookDesktopSystemBus};
    assert(DropBrookSteamSystemBus(env, 5) == 3);
    assert(std::strcmp(env[0], "HOME=/data/home") == 0);
    assert(env[1] == sessionBus && env[2] == otherSystemBus);
    assert(DropBrookSteamSystemBus(env, 3) == 3);
    assert(DropBrookSteamSystemBus(nullptr, 0) == 0);
}
int main() {
    StoreTrust();
    SteamEnvironment();
    constexpr const char* base[]={"HOME=/home/test","MESA_LOADER_DRIVER_OVERRIDE=virtio_gpu",
        "VK_DRIVER_FILES=/mesa/virtio.json","LIBGL_DRIVERS_PATH=/mesa/dri",
        "GBM_BACKENDS_PATH=/mesa/gbm","__EGL_VENDOR_LIBRARY_DIRS=/mesa/egl",
        "FONTCONFIG_FILE=/store/fonts.conf","FONTCONFIG_PATH=/store/fontconfig",nullptr};
    constexpr DesktopMesaPaths alternate{"LIBGL_DRIVERS_PATH=/other/dri",
        "GBM_BACKENDS_PATH=/other/gbm","__EGL_VENDOR_LIBRARY_DIRS=/other/egl"};
    constexpr auto virtio=DesktopBuildGpuEnvironment(base,true,true);
    constexpr auto staged=DesktopBuildGpuEnvironment(base,true,false);
    constexpr auto other=DesktopBuildGpuEnvironment(base,false,false);
    constexpr auto nvidia=DesktopBuildGpuEnvironment(base,false,false,nullptr,nullptr,false,true);
    constexpr auto nvFullscreen=DesktopBuildGpuEnvironment(base,false,false,nullptr,nullptr,true);
    constexpr auto nvBoth=DesktopBuildGpuEnvironment(base,false,false,nullptr,nullptr,true,true);
    constexpr auto dell=DesktopBuildGpuEnvironment(base,false,false,&alternate);
    constexpr auto intelVulkan=DesktopBuildGpuEnvironment(base,false,false,&alternate,"VK_DRIVER_FILES=/system/intel.json");
    constexpr auto virtioWithIntel=DesktopBuildGpuEnvironment(base,true,true,&alternate,"VK_DRIVER_FILES=/system/intel.json");
    constexpr auto virtioWithAlternate=DesktopBuildGpuEnvironment(base,true,true,&alternate);
    assert(has(virtio.entries,"MESA_LOADER_DRIVER_OVERRIDE=virtio_gpu"));
    assert(has(virtio.entries,"VK_DRIVER_FILES=/mesa/virtio.json"));
    assert(has(virtio.entries,"MESA_VK_WSI_DEBUG="));
    assert(has(virtio.entries,"BROOK_VULKAN_PRESENTATION=direct"));
    assert(has(staged.entries,"VK_DRIVER_FILES=/mesa/virtio.json"));
    assert(has(staged.entries,"MESA_VK_WSI_DEBUG=sw,noshm"));
    assert(!has(other.entries,"MESA_LOADER_DRIVER_OVERRIDE=virtio_gpu"));
    assert(!has(other.entries,"VK_DRIVER_FILES=/mesa/virtio.json"));
    assert(has(other.entries,"LIBGL_DRIVERS_PATH=/mesa/dri"));
    assert(has(other.entries,"HOME=/home/test"));
    assert(has(other.entries,"BROOK_VULKAN_PRESENTATION=staged"));
    assert(has(nvidia.forProfile(true),"BROOK_XWAYLAND_DRI3=1"));
    assert(has(nvidia.entries,"MESA_VK_WSI_DEBUG=sw,noshm"));
    assert(!has(other.entries,"BROOK_XWAYLAND_DRI3=1"));
    assert(!has(virtio.entries,"BROOK_XWAYLAND_DRI3=1"));
    assert(!has(nvidia.entries,"BROOK_NV_FULLSCREEN_COPY=1"));
    assert(has(nvFullscreen.entries,"BROOK_NV_FULLSCREEN_COPY=1"));
    assert(!has(nvFullscreen.entries,"BROOK_XWAYLAND_DRI3=1"));
    assert(has(nvBoth.forProfile(true),"BROOK_NV_FULLSCREEN_COPY=1"));
    assert(has(nvBoth.forProfile(true),"BROOK_XWAYLAND_DRI3=1"));
    assert(has(nvBoth.entries,"MESA_VK_WSI_DEBUG=sw,noshm"));
    assert(has(dell.entries,"LIBGL_DRIVERS_PATH=/other/dri"));
    assert(has(dell.entries,"GBM_BACKENDS_PATH=/other/gbm"));
    assert(has(dell.entries,"__EGL_VENDOR_LIBRARY_DIRS=/other/egl"));
    assert(!has(dell.entries,"LIBGL_DRIVERS_PATH=/mesa/dri"));
    assert(!has(dell.entries,"VK_DRIVER_FILES=/mesa/virtio.json"));
    assert(has(intelVulkan.entries,"VK_DRIVER_FILES=/system/intel.json"));
    assert(has(intelVulkan.entries,"BROOK_I915_PARTIAL_CAPTURE=1"));
    assert(has(intelVulkan.entries,"LIBGL_DRIVERS_PATH=/other/dri"));
    assert(!has(virtioWithIntel.entries,"VK_DRIVER_FILES=/system/intel.json"));
    assert(!has(virtioWithIntel.entries,"BROOK_I915_PARTIAL_CAPTURE=1"));
    assert(DesktopTrustedGpuPath(0,0755,true,false,true));
    assert(DesktopTrustedGpuPath(0,0644,false,false,false));
    assert(!DesktopTrustedGpuPath(1000,0644,false,false,false));
    assert(!DesktopTrustedGpuPath(0,0664,false,false,false));
    assert(!DesktopTrustedGpuPath(0,0755,false,true,false));
    assert(!DesktopTrustedGpuPath(0,0755,false,false,true));
    assert(has(virtioWithAlternate.entries,"LIBGL_DRIVERS_PATH=/mesa/dri"));
    assert(has(other.forProfile(false),"FONTCONFIG_FILE=/store/fonts.conf"));
    assert(has(other.forProfile(false),"FONTCONFIG_PATH=/store/fontconfig"));
    assert(!has(other.forProfile(true),"FONTCONFIG_FILE=/store/fonts.conf"));
    assert(!has(other.forProfile(true),"FONTCONFIG_PATH=/store/fontconfig"));
    assert(has(other.forProfile(true),"FONTCONFIG_FILE=/nix/profile/etc/fonts/brook-selected.conf"));
    assert(has(dell.forProfile(true),"FONTCONFIG_PATH=/nix/profile/etc/fonts"));
    assert(has(dell.forProfile(true),"LIBGL_DRIVERS_PATH=/other/dri"));
}
