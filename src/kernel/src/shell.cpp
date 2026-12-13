#include "debug_bridge_v3.h"
#include "net.h"
#include "flight_recorder_runtime.h"
#include "path_buffer.h"
#include "process_fs.h"
#include "unix_lifetime_trace.h"
// Brook kernel shell — boot script executor and interactive command line.
//
// Provides a simple command interpreter that can:
//   - Execute a startup script (/boot/INIT.RC)
//   - Accept interactive commands from the keyboard
//   - Spawn user-mode ELF processes with compositor auto-tiling
//
// This runs in kernel mode on the BSP.  It's deliberately minimal —
// just enough to launch programs and inspect system state.

#include "shell.h"
#include "fault_signal_log.h"
#include "generic_startup.h"
#include "gpu_window_peer_retirement.h"
#include "nv_glass_vblank_control.h"
#include "shutdown.h"
#include "memory/oom_recovery.h"
#include "exec_image.h"
#include "vfs.h"
#include "process.h"
#include "desktop_identity.h"
#include "scheduler.h"
#include "syscall.h"
#include "compositor.h"
#include "window.h"
#include "terminal.h"
#include "tty.h"
#include "display.h"
#include "font_atlas.h"
#include "kprintf.h"
#include "keyboard.h"
#include "memory/heap.h"
#include "memory/virtual_memory.h"
#include "serial.h"
#include "smp.h"
#include "panic.h"
#include "panic_test_reset.h"
#include "memory/physical_memory.h"
#include "apic.h"
#include "klog.h"
#include "boot_modules.h"
#include "system_notification.h"
#include "profiler.h"
#include "module.h"
#include "audio.h"
#include "debug_overlay.h"
#include "sync/kmutex.h"
#include "gpu_app.h"
#include "desktop_gpu_environment.h"
#include "desktop_steam_environment.h"
#include "ia32_policy.h"
#include "boot_paths.h"
#include "boot_features.h"
#include "tpm.h"
#include "gpu_presentation_policy.h"
#include "intel_bdw_scanout.h"
#include "cryptvol.h"

// Strace control (defined in syscall.cpp)
bool StraceEnablePid(uint32_t pid, bool enable, uint32_t filter = 0);
int  StraceEnableName(const char* name, bool enable, uint32_t filter = 0);
void StraceEnableAll(bool enable, uint32_t filter = 0);

namespace brook {

// ---------------------------------------------------------------------------
// Shell state
// ---------------------------------------------------------------------------

static constexpr uint32_t MAX_LINE    = 256;
// Match run's 32-entry argv: the GL3 experiment needs 25 shell arguments.
static constexpr uint32_t MAX_ARGS    = 32;


// All shell entrypoints share layout/CWD and shebang storage. Nested `source`
// calls on the same kernel thread reuse the outer dispatch lock. Early boot
// has no current process and is single-threaded, so it needs no sleeping lock.
static KMutex g_dispatchLock{};
static Process* g_dispatchOwner = nullptr;
class ShellDispatchGuard {
public:
    ShellDispatchGuard() {
        Process* self = ProcessCurrent();
        if (!self || __atomic_load_n(&g_dispatchOwner, __ATOMIC_ACQUIRE) == self) return;
        KMutexLock(&g_dispatchLock);
        __atomic_store_n(&g_dispatchOwner, self, __ATOMIC_RELEASE);
        held = true;
    }
    ~ShellDispatchGuard() {
        if (!held) return;
        __atomic_store_n(&g_dispatchOwner, static_cast<Process*>(nullptr), __ATOMIC_RELEASE);
        KMutexUnlock(&g_dispatchLock);
    }
private:
    bool held = false;
};

// Auto-tiling grid state
static uint32_t g_gridCols  = 0;    // 0 = auto-compute
static uint32_t g_gridRows  = 0;
static uint8_t  g_scale     = 3;    // Default downscale factor
static uint32_t g_vfbWidth  = 640;  // Default VFB dimensions
static uint32_t g_vfbHeight = 400;
static int32_t  g_winX     = -1;   // -1 = auto-cascade
static int32_t  g_winY     = -1;
static bool     g_ttyFull   = false; // When true, skip VFB for spawned processes
// 'set vfb auto/full' fullscreen mode: only the first subsequent spawn (the
// rendering server, e.g. waylandd) gets a VFB.  Subsequent processes
// (Wayland clients) talk to that server over the wayland socket and must
// NOT have their own VFB — otherwise the compositor blits their black
// 1920x1080 backbuffer over the server's, producing a flicker-then-black
// effect that's been mistaken for "client only renders one frame".
static bool     g_vfbFullscreenMode = false;
static bool     g_vfbNone = false; // 'set vfb none' — skip auto-Window for all spawns
                                   // (used by wayland scripts; clients call WM_CREATE_WINDOW themselves)
static bool     g_vfbFullscreenConsumed = false;

// Track spawned process count for auto-tiling placement
static uint32_t g_spawnCount = 0;

// Shell CWD — propagated to spawned processes (overrides the /boot default)
static char g_shellCwd[256] = "";

// True while executing a boot script (before scheduler starts)
static bool g_scriptMode = false;

#define BROOK_SYSTEM_DATA_DIRS "XDG_DATA_DIRS=/nix/profile/share:/nix/store/jmp6v1wk4cwrm0m9ba8ri9ah8y4745g7-brook-fonts-0.1/share:/usr/share:/var/lib/flatpak/exports/share"
static constexpr char kSystemDataDirs[] = BROOK_SYSTEM_DATA_DIRS;
static constexpr char kDesktopDataDirs[] = BROOK_SYSTEM_DATA_DIRS
    ":/data/home/.local/share/flatpak/exports/share";
#undef BROOK_SYSTEM_DATA_DIRS

static constexpr char kWaylandShmDamageDefault[] = "BROOK_WAYLAND_SHM_DAMAGE=";
static constexpr char kFirefoxRtxGpuDefault[] = "BROOK_FIREFOX_RTX_GPU=";
// nv-glass-fast-release: read by the Glass renderer (and logged by waylandd).
static constexpr char kNvFastReleaseDefault[] = "BROOK_NV_FAST_RELEASE=";
// nv-glass-blur: read by the Glass supervisor (desktop_supervisor.c); empty = image default (on).
static constexpr char kNvGlassBlurDefault[] = "BROOK_NV_GLASS_BLUR=";
// nv-glass-latch-ready: read by the Glass renderer; empty = image default (on).
static constexpr char kNvGlassLatchReadyDefault[] = "BROOK_NV_GLASS_LATCH_READY=";
static constexpr char kNvGlassOccludedThrottleDefault[] = "BROOK_NV_GLASS_OCCLUDED_THROTTLE=";
// glass-rain: read by the Glass supervisor (desktop_supervisor.c); empty = image default (on).
static constexpr char kGlassRainDefault[] = "BROOK_GLASS_RAIN=";
// glass-snow: a kill switch read by the Glass supervisor; empty = image default (on for the
// RTX Glass compositor, off elsewhere). Snow itself is chosen live in Settings.
static constexpr char kGlassSnowDefault[] = "BROOK_GLASS_SNOW=";

const char* ShellLaunchEnvironmentEntry(const char* entry, uint32_t uid) {
    if (entry == kWaylandShmDamageDefault) {
        constexpr char flag[] = "wayland-shm-damage";
        const auto value = BootFeatureOverride(flag);
        if (value.data) {
            BootFeatureApplied(flag);
            return features::Matches(value, "on") ? "BROOK_WAYLAND_SHM_DAMAGE=1" :
                                                     "BROOK_WAYLAND_SHM_DAMAGE=0";
        }
    }
    if (entry == kGlassRainDefault) {
        constexpr char flag[] = "glass-rain";
        const auto value = BootFeatureOverride(flag);
        if (value.data) {
            BootFeatureApplied(flag);
            return features::Matches(value, "on") ? "BROOK_GLASS_RAIN=1" : "BROOK_GLASS_RAIN=0";
        }
    }
    if (entry == kGlassSnowDefault) {
        constexpr char flag[] = "glass-snow";
        const auto value = BootFeatureOverride(flag);
        if (value.data) {
            BootFeatureApplied(flag);
            return features::Matches(value, "on") ? "BROOK_GLASS_SNOW=1" : "BROOK_GLASS_SNOW=0";
        }
    }
#ifdef BROOK_NV_GSP
    if (entry == kFirefoxRtxGpuDefault) {
        constexpr char flag[] = "firefox-rtx-gpu";
        const auto value = BootFeatureOverride(flag, features::Platform::Nvidia);
        if (value.data) {
            BootFeatureApplied(flag);
            return features::Matches(value, "on") ? "BROOK_FIREFOX_RTX_GPU=1" : "BROOK_FIREFOX_RTX_GPU=0";
        }
    }
    if (entry == kNvFastReleaseDefault) {
        constexpr char flag[] = "nv-glass-fast-release";
        const auto value = BootFeatureOverride(flag, features::Platform::Nvidia);
        if (value.data) {
            BootFeatureApplied(flag);
            return features::Matches(value, "on") ? "BROOK_NV_FAST_RELEASE=1" : "BROOK_NV_FAST_RELEASE=0";
        }
    }
    if (entry == kNvGlassBlurDefault) {
        constexpr char flag[] = "nv-glass-blur";
        const auto value = BootFeatureOverride(flag, features::Platform::Nvidia);
        if (value.data) {
            BootFeatureApplied(flag);
            return features::Matches(value, "on") ? "BROOK_NV_GLASS_BLUR=1" : "BROOK_NV_GLASS_BLUR=0";
        }
    }
    if (entry == kNvGlassLatchReadyDefault) {
        constexpr char flag[] = "nv-glass-latch-ready";
        const auto value = BootFeatureOverride(flag, features::Platform::Nvidia);
        if (value.data) {
            BootFeatureApplied(flag);
            return features::Matches(value, "on") ? "BROOK_NV_GLASS_LATCH_READY=1" : "BROOK_NV_GLASS_LATCH_READY=0";
        }
    }
    if (entry == kNvGlassOccludedThrottleDefault) {
        constexpr char flag[] = "nv-glass-occluded-throttle";
        const auto value = BootFeatureOverride(flag, features::Platform::Nvidia);
        if (value.data) {
            BootFeatureApplied(flag);
            return features::Matches(value, "on") ? "BROOK_NV_GLASS_OCCLUDED_THROTTLE=1" :
                                                     "BROOK_NV_GLASS_OCCLUDED_THROTTLE=0";
        }
    }
#endif
    return entry == kSystemDataDirs && uid == DesktopUid ? kDesktopDataDirs : entry;
}

// Default environment for spawned processes
//
// Exposed via ShellGetDefaultEnvp() so other in-kernel spawners (e.g.
// terminal.cpp -> bash) can extend rather than duplicate this list. Each
// entry that matters for graphical apps (SSL_CERT_FILE, WAYLAND_DISPLAY,
// XDG_*, GTK_*, FONTCONFIG_*) MUST come from a single source of truth; if
// terminal.cpp inlined its own minimal envp, bash and its children would
// run with a stripped-down environment and TLS / fontconfig / wayland
// would silently break.
static constexpr const char* g_defaultEnvp[] = {
    "HOME=/data/home",
    "PATH=/nix/profile/bin:/nix/bin:"
          "/nix/store/sm2nq18jjqp4x0sxpl6lrvwl9rx6mvj2-curl-8.19.0-bin/bin:"
          "/nix/store/2nm5c858fh52s6mhcffm07s3biaxys44-xz-5.8.3-bin/bin:"
          "/nix/store/4bwbk4an4bx7cb8xwffghvjjyfyl7m2i-bash-interactive-5.3p9/bin:"
          "/boot/BIN:/boot/bin:/data/bin:/usr/bin:/bin",
    "TERM=linux",
    ImageBootPaths.shellEnv, // boot_paths.h
    "USER=root",
    "LOGNAME=root",
    "SSL_CERT_FILE=/nix/etc/ssl/certs/ca-bundle.crt",
    "CURL_CA_BUNDLE=/nix/etc/ssl/certs/ca-bundle.crt",
    "ALSA_CONFIG_PATH=/nix/etc/asound.conf",
    "NETSURFRES=/nix/store/gmnvrjdanknxjyp3ccjch8jybi126ayy-netsurf-brook-3.11-brook/share/netsurf/",
    "WAYLAND_DISPLAY=wayland-0",
    kWaylandShmDamageDefault,
    kFirefoxRtxGpuDefault,
    kNvFastReleaseDefault,
    kNvGlassBlurDefault,
    kNvGlassLatchReadyDefault,
    kNvGlassOccludedThrottleDefault,
    kGlassRainDefault,
    kGlassSnowDefault,
    "DISPLAY=:0",
    "XDG_RUNTIME_DIR=/run/user/1000",
    "TMPDIR=/tmp",
    "XCURSOR_PATH=/nix/store/aaipci08wnfa7d64lmd5vyn9l2bkihg5-brook-cursor-theme-0.1/share/icons",
    "XCURSOR_THEME=default",
    "XCURSOR_SIZE=24",
    "FONTCONFIG_FILE=/nix/store/jmp6v1wk4cwrm0m9ba8ri9ah8y4745g7-brook-fonts-0.1/etc/fonts/fonts.conf",
    "FONTCONFIG_PATH=/nix/store/jmp6v1wk4cwrm0m9ba8ri9ah8y4745g7-brook-fonts-0.1/etc/fonts",
    "WESTON_DATA_DIR=/nix/store/ihbxcdlyk93afg1wkcy6sxln4dcq599q-brook-weston-data-0.1/share/weston",
    // GTK / dbus / portal — keep GTK from hanging on session-bus probe.
    "GTK_USE_PORTAL=0",
    // Brook policy: kernel WM draws all chrome (titlebar, border, close
    // button).  Tell GTK not to draw its own client-side decoration on
    // top of ours.  Without this, mousepad/qalc/gimp render a duplicate
    // GTK headerbar inside their content area, producing a visible
    // double-frame.  Toolkits that bind zxdg-decoration-v1 still get
    // server-side mode via that protocol; this covers every other GTK3
    // toolkit that doesn't speak the decoration protocol.
    "GTK_CSD=0",
    // Wayland first, X11 (Xwayland) as the fallback. A bare "wayland" breaks
    // X11-only GTK apps: nixpkgs wrappers do `--prefix GDK_BACKEND : x11`,
    // producing "x11:wayland", which GTK (comma-separated list) can't match;
    // e.g. bsnes-hd failed with "cannot open display: :0". With this list
    // the prefixed value still ends in a valid ",x11" entry.
    "GDK_BACKEND=wayland,x11",
    "GSETTINGS_BACKEND=memory",
    "GIO_USE_VFS=local",
    "NO_AT_BRIDGE=1",
    // Desktop startup owns this Brook-user service outside app launch lineages.
    "DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/brook-session-bus",
    BrookDesktopSystemBus,
    // Reduced GIMP plugin trees are optional image assets. Legacy lite
    // scenarios select them through an explicit gimprc; ordinary package
    // launches must use the package's own plugin directory.
    "LIBVA_DRIVERS_PATH=/nonexistent",
    "VDPAU_DRIVER=none",
    "SAL_USE_VCLPLUGIN=gtk3",
    "GDK_PIXBUF_MODULE_FILE=/nix/store/4cvbp49wlc9d7s6rivyz2s4fg8rrz9wd-librsvg-2.61.4/lib/gdk-pixbuf-2.0/2.10.0/loaders.cache",
    "SAL_DISABLE_OPENCL=1",
    "SAL_DISABLE_PRINTERLIST=1",
    "SAL_DISABLE_EXTENSION_UPDATE=1",
    "CUPS_SERVER=/dev/null",
    "SDL_VIDEODRIVER=wayland",
    "SDL_AUDIODRIVER=alsa",
    // Hardware GL via virtio-gpu/virgl. These point Mesa's loader at the
    // deployed mesa store path so any GL app (gltron, SuperTuxKart, glxgears)
    // gets a working EGL display REGARDLESS of how it's launched (launcher,
    // terminal, or .rc script) — not just via the per-app play wrappers.
    // The virtio-specific overrides below are retained only when the virtio
    // app backend is registered. Other machines let Mesa select its driver.
    // NB: audio-nulling
    // (ALSOFT_DRIVERS/SDL_AUDIODRIVER=dummy) and writable HOME/XDG redirection
    // stay in the per-app wrappers — globalising those would silence all audio
    // and collide app state. Mesa hash matches the play wrappers; bump both if
    // mesa is redeployed at a new store path.
    "MESA_LOADER_DRIVER_OVERRIDE=virtio_gpu",
    "LIBGL_DRIVERS_PATH=/nix/store/b793hmy0383vxaax7hiaslzmizzd3pmg-mesa-26.0.6/lib/dri",
    "GBM_BACKENDS_PATH=/nix/store/b793hmy0383vxaax7hiaslzmizzd3pmg-mesa-26.0.6/lib/gbm",
    "__EGL_VENDOR_LIBRARY_DIRS=/nix/store/b793hmy0383vxaax7hiaslzmizzd3pmg-mesa-26.0.6/share/glvnd/egl_vendor.d",
    "VK_DRIVER_FILES=/nix/store/b793hmy0383vxaax7hiaslzmizzd3pmg-mesa-26.0.6/share/vulkan/icd.d/virtio_icd.x86_64.json",
    "XDG_CACHE_HOME=/data/home/.cache",
    "XDG_CONFIG_HOME=/data/home/.config",
    "XDG_CONFIG_DIRS=/nix/profile/etc/xdg:/etc/xdg",
    "GSETTINGS_SCHEMA_DIR=/nix/profile/share/brook/gsettings",
    "XDG_DATA_HOME=/data/home/.local/share",
    kSystemDataDirs,
    // Python: avoid write attempts to read-only nix store, skip user site
    "PYTHONDONTWRITEBYTECODE=1",
    "PYTHONNOUSERSITE=1",
    "PYTHONIOENCODING=utf-8",
    "LANG=C.UTF-8",
    nullptr
};

// All alternatives are immutable. Concurrent launches never modify a shared
// environment array or inherit a partially updated presentation policy.
static const char* ShellCursorSizeEnv()
{
    switch (WmCursorSize()) {
    case 32: return "XCURSOR_SIZE=32";
    case 48: return "XCURSOR_SIZE=48";
    case 64: return "XCURSOR_SIZE=64";
    default: return "XCURSOR_SIZE=24";
    }
}

static constexpr auto g_directEnvironment=DesktopBuildGpuEnvironment(g_defaultEnvp,true,true);
static constexpr auto g_stagedEnvironment=DesktopBuildGpuEnvironment(g_defaultEnvp,true,false);
static constexpr auto g_nonVirtioEnvironment=DesktopBuildGpuEnvironment(g_defaultEnvp,false,false);
static constexpr auto g_nvXwaylandEnvironment =
    DesktopBuildGpuEnvironment(g_defaultEnvp, false, false, nullptr, nullptr, false, true);
#ifdef BROOK_NV_GSP
static constexpr auto g_nvFullscreenEnvironment =
    DesktopBuildGpuEnvironment(g_defaultEnvp, false, false, nullptr, nullptr, true);
static constexpr auto g_nvFullscreenXwaylandEnvironment =
    DesktopBuildGpuEnvironment(g_defaultEnvp, false, false, nullptr, nullptr, true, true);
#endif
static bool g_xwaylandDri3Admitted = false;
static constexpr char kXwaylandDri3Feature[] = "nv-xwayland-dri3";

static bool NvXwaylandProfileAvailable()
{
    if (!BootFeatureXwaylandDri3Requested()) {
        if (BootFeatureOverride(kXwaylandDri3Feature, features::Platform::Nvidia).data)
            BootFeatureApplied(kXwaylandDri3Feature);
        return false;
    }
    if (__atomic_load_n(&g_xwaylandDri3Admitted, __ATOMIC_ACQUIRE)) return true;
    // The selected profile's marker resolves into the Nix store. On the RTX the
    // store belongs to the desktop user (uid 1000), so a uid 0 rule never admitted it.
    auto lstat = [](const char* path, DesktopPathInfo* out) {
        VnodeStat st{};
        if (VfsLstatPath(path, &st)) return false;
        out->uid = st.uid; out->mode = st.mode; out->isDir = st.isDir; out->isSymlink = st.isSymlink;
        return true;
    };
    auto readlink = [](const char* path, char* buf, uint32_t capacity) {
        return VfsReadlink(path, buf, capacity);
    };
    if (!DesktopTrustedStoreFile("/nix/profile/share/brook/xwayland-dri3", lstat, readlink)) {
        static bool logged = false;
        if (!__atomic_exchange_n(&logged, true, __ATOMIC_ACQ_REL))
            KPrintf("shell: nv-xwayland-dri3 requested but the profile marker is not a trusted store file\n");
        return false;
    }
    // Latched for the boot: launch environments and NVK's tiled-BO report stay consistent.
    if (!__atomic_exchange_n(&g_xwaylandDri3Admitted, true, __ATOMIC_ACQ_REL))
        KPrintf("shell: Xwayland DRI3 admitted (trusted profile marker)\n");
    BootFeatureApplied(kXwaylandDri3Feature);
    return true;
}
const bool* ShellXwaylandDri3Admission() { return &g_xwaylandDri3Admitted; }

// The Dell's staged Mesa closure differs from the QEMU image's closure. Only
// select it after its actual loader components can be opened on this boot.
static constexpr DesktopMesaPaths g_dellMesaPaths{
    "LIBGL_DRIVERS_PATH=/nix/store/9kypdl7xqn01sis0ly591wmnsa7hm509-mesa-26.0.6/lib/dri",
    "GBM_BACKENDS_PATH=/nix/store/9kypdl7xqn01sis0ly591wmnsa7hm509-mesa-26.0.6/lib/gbm",
    "__EGL_VENDOR_LIBRARY_DIRS=/nix/store/9kypdl7xqn01sis0ly591wmnsa7hm509-mesa-26.0.6/share/glvnd/egl_vendor.d"};
static constexpr auto g_dellMesaEnvironment=DesktopBuildGpuEnvironment(g_defaultEnvp,false,false,&g_dellMesaPaths);
static constexpr auto g_dellVulkanEnvironment=DesktopBuildGpuEnvironment(g_defaultEnvp,false,false,&g_dellMesaPaths,
    "VK_DRIVER_FILES=/nix/system/graphics/intel-vulkan-26.0.6-brook1/intel_hasvk.json");
static bool DellVulkanAvailable() {
    struct Item {const char* path;bool dir;};
    const Item paths[]={
        {"/nix",true},{"/nix/system",true},{"/nix/system/graphics",true},
        {"/nix/system/graphics/intel-vulkan-26.0.6-brook1",true},
        {"/nix/system/graphics/intel-vulkan-26.0.6-brook1/intel_hasvk.json",false},
        {"/nix/system/graphics/intel-vulkan-26.0.6-brook1/libvulkan_intel_hasvk.so",false}};
    for(const auto& item:paths){VnodeStat st{};
        if(VfsLstatPath(item.path,&st) || !DesktopTrustedGpuPath(st.uid,st.mode,st.isDir,st.isSymlink,item.dir))return false;
    }
    return true;
}
bool ShellDellVulkanAvailable() { return DellVulkanAvailable(); }
static bool DellMesaAvailable() {
    const char* paths[]={
        "/nix/store/9kypdl7xqn01sis0ly591wmnsa7hm509-mesa-26.0.6/lib/dri/iris_dri.so",
        "/nix/store/9kypdl7xqn01sis0ly591wmnsa7hm509-mesa-26.0.6/lib/gbm/dri_gbm.so",
        "/nix/store/9kypdl7xqn01sis0ly591wmnsa7hm509-mesa-26.0.6/share/glvnd/egl_vendor.d/50_mesa.json"};
    for(const char* path:paths) {
        Vnode* file=VfsOpen(path,VFS_O_STREAM);
        if(!file)return false;
        VnodeStat st{};const bool ok=!VfsStat(file,&st) && !st.isDir && !st.isSymlink;
        VfsClose(file);if(!ok)return false;
    }
    return true;
}
const char* const* ShellGetDefaultEnvp() {
    // Selected profiles provide their own cache location for direct launches,
    // including early services, terminal children and Xwayland.
    VnodeStat fontConfig{};
    const bool profileFonts=!VfsLstatPath("/nix/profile/etc/fonts/brook-selected.conf",&fontConfig)
        && !fontConfig.isDir;
    const auto* app=GpuAppGet();
    if(!app){
        const bool xwaylandDri3=NvXwaylandProfileAvailable();
#ifdef BROOK_NV_GSP
        if (features::Matches(BootFeatureOverride("nv-glass-fullscreen-copy", features::Platform::Nvidia), "on"))
            return (xwaylandDri3?g_nvFullscreenXwaylandEnvironment:g_nvFullscreenEnvironment).forProfile(profileFonts);
#endif
        if(xwaylandDri3)return g_nvXwaylandEnvironment.forProfile(profileFonts);
        if(!DellMesaAvailable())return g_nonVirtioEnvironment.forProfile(profileFonts);
        return (BdwAutomaticRenderRequested() && DellVulkanAvailable()?
            g_dellVulkanEnvironment:g_dellMesaEnvironment).forProfile(profileFonts);
    }
    const auto caps=app && app->Capabilities?app->Capabilities():GpuAppCapabilities{};
    return (GpuVulkanDirectPresentation(CompositorGpuActive(),caps,app && app->PrepareBlobImage)?
        g_directEnvironment:g_stagedEnvironment).forProfile(profileFonts);
}

uint32_t ShellGetDefaultEnvpCount()
{
    uint32_t n = 0;
    const auto* defaults=ShellGetDefaultEnvp();
    while (defaults[n]) ++n;
    return n;
}

// ---------------------------------------------------------------------------
// String helpers (kernel has no libc)
// ---------------------------------------------------------------------------

static uint32_t StrLen(const char* s)
{
    uint32_t n = 0;
    while (s[n]) ++n;
    return n;
}

static bool StrEq(const char* a, const char* b)
{
    while (*a && *b && *a == *b) { ++a; ++b; }
    return *a == *b;
}

static void StrCopy(char* dst, const char* src, uint32_t maxLen)
{
    uint32_t i = 0;
    while (src[i] && i < maxLen - 1) { dst[i] = src[i]; ++i; }
    dst[i] = '\0';
}

static bool IsWhitespace(char c) { return c == ' ' || c == '\t'; }
static bool IsDigit(char c) { return c >= '0' && c <= '9'; }

static uint32_t ParseUint(const char* s)
{
    uint32_t v = 0;
    while (IsDigit(*s)) { v = v * 10 + (*s - '0'); ++s; }
    return v;
}

// ---------------------------------------------------------------------------
// Auto-tiling: compute grid position for the Nth process
// ---------------------------------------------------------------------------

static void ComputeGridPosition(uint32_t index, int16_t* outX, int16_t* outY,
                                 uint32_t* outCols, uint32_t* outRows)
{
    uint32_t physW, physH;
    CompositorGetPhysDims(&physW, &physH);

    uint32_t cellW = g_vfbWidth / g_scale;
    uint32_t cellH = g_vfbHeight / g_scale;
    if (cellW == 0) cellW = 1;
    if (cellH == 0) cellH = 1;

    uint32_t cols = g_gridCols;
    uint32_t rows = g_gridRows;

    if (cols == 0 || rows == 0)
    {
        // Auto-compute: fit as many as possible
        cols = physW / cellW;
        rows = physH / cellH;
        if (cols == 0) cols = 1;
        if (rows == 0) rows = 1;
    }

    uint32_t col = index % cols;
    uint32_t row = (index / cols) % rows;

    // Center the grid
    int16_t gridX0 = static_cast<int16_t>((physW - cellW * cols) / 2);
    int16_t gridY0 = static_cast<int16_t>((physH - cellH * rows) / 2);

    *outX = gridX0 + static_cast<int16_t>(col * cellW);
    *outY = gridY0 + static_cast<int16_t>(row * cellH);
    *outCols = cols;
    *outRows = rows;
}

// ---------------------------------------------------------------------------
// Load an ELF from VFS path into a buffer
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Try to resolve a binary path: check path as-is, then nix paths, then /boot/BIN/<NAME>
// ---------------------------------------------------------------------------

static bool ResolveBinaryPath(const char* name, char* outPath, uint32_t maxLen)
{
    // If it starts with '/', try it directly
    if (name[0] == '/')
    {
        VnodeStat st;
        if (VfsStatPath(name, &st) == 0 && !st.isDir)
        {
            StrCopy(outPath, name, maxLen);
            return true;
        }
    }

    // Try nix paths first (case-sensitive, as-is)
    static const char* nixPrefixes[] = {
        "/nix/profile/bin/",
        "/nix/bin/",
    };
    for (const char* prefix : nixPrefixes)
    {
        char tryNix[128];
        StrCopy(tryNix, prefix, sizeof(tryNix));
        uint32_t pLen = StrLen(tryNix);
        for (uint32_t j = 0; name[j] && pLen < 126; ++j)
            tryNix[pLen++] = name[j];
        tryNix[pLen] = '\0';

        VnodeStat st;
        if (VfsStatPath(tryNix, &st) == 0 && !st.isDir)
        {
            StrCopy(outPath, tryNix, maxLen);
            return true;
        }
    }

    // Try /boot/BIN/<NAME> (upper-case)
    char upper[64] = {};
    uint32_t i = 0;
    while (name[i] && i < 62)
    {
        char c = name[i];
        if (c >= 'a' && c <= 'z') c -= 32;
        upper[i] = c;
        ++i;
    }
    upper[i] = '\0';

    // Build path: /boot/BIN/<UPPER>
    char tryPath[128] = "/boot/BIN/";
    uint32_t pLen = StrLen(tryPath);
    for (uint32_t j = 0; upper[j] && pLen < 126; ++j)
        tryPath[pLen++] = upper[j];
    tryPath[pLen] = '\0';

    VnodeStat st;
    if (VfsStatPath(tryPath, &st) == 0 && !st.isDir)
    {
        StrCopy(outPath, tryPath, maxLen);
        return true;
    }

    // Try /boot/<NAME> (upper-case)
    char tryPath2[128] = "/boot/";
    pLen = StrLen(tryPath2);
    for (uint32_t j = 0; upper[j] && pLen < 126; ++j)
        tryPath2[pLen++] = upper[j];
    tryPath2[pLen] = '\0';

    if (VfsStatPath(tryPath2, &st) == 0 && !st.isDir)
    {
        StrCopy(outPath, tryPath2, maxLen);
        return true;
    }

    return false;
}

// ---------------------------------------------------------------------------
// Shebang resolution — peek first bytes of a file; if "#!interp [arg]\n",
// copy interpreter and optional argument into caller buffers. Returns true
// if a shebang was present and parsed.
// ---------------------------------------------------------------------------

static bool PeekShebang(const char* path, char* outInterp, uint32_t interpSize,
                        char* outArg, uint32_t argSize)
{
    Vnode* vn = VfsOpen(path, 0);
    if (!vn) return false;

    char header[256] = {};
    uint64_t offset = 0;
    int n = VfsRead(vn, reinterpret_cast<uint8_t*>(header), sizeof(header) - 1, &offset);
    VfsClose(vn);
    if (n < 4 || header[0] != '#' || header[1] != '!') return false;

    // Skip leading whitespace after "#!"
    int i = 2;
    while (i < n && (header[i] == ' ' || header[i] == '\t')) ++i;

    // Interpreter path runs until whitespace or newline
    uint32_t j = 0;
    while (i < n && header[i] != ' ' && header[i] != '\t'
           && header[i] != '\n' && header[i] != '\r'
           && j + 1 < interpSize)
    {
        outInterp[j++] = header[i++];
    }
    outInterp[j] = '\0';
    if (j == 0) return false;

    // Optional single argument — everything up to newline (preserving spaces).
    // Traditional Unix: only ONE argument allowed; remaining text is one string.
    outArg[0] = '\0';
    while (i < n && (header[i] == ' ' || header[i] == '\t')) ++i;
    uint32_t k = 0;
    while (i < n && header[i] != '\n' && header[i] != '\r' && k + 1 < argSize)
    {
        outArg[k++] = header[i++];
    }
    // Strip trailing whitespace
    while (k > 0 && (outArg[k-1] == ' ' || outArg[k-1] == '\t')) --k;
    outArg[k] = '\0';
    return true;
}

// ---------------------------------------------------------------------------
// Spawn a process from a binary path with arguments
// ---------------------------------------------------------------------------

// `run --strace-klog`: consumed by the next SpawnProcess (thread_diag.h).
static bool g_spawnStraceKlog = false;

enum class BootScriptOrigin { None, System, GuardedDesktop };

static bool ScopedRemoteShell()
{
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    if(DebugBridgeV3HelperCoexistenceImage()) {
        const auto* caller=ProcessCurrent();
        return ScopedHelperRemoteOrigin(DebugChannelReplyAuthenticated(),caller && caller->debugRemoteShell,
                                       caller?caller->debugJobId:0);
    }
#endif
    return false;
}

static bool VblankBootExecutable(const char* path)
{
    return StrEq(path, "/boot/bin/WAYLANDD") || StrEq(path, "/BOOT/BIN/WAYLANDD");
}

static int SpawnProcess(const char* path, int argc, const char* const* argv,
                             uint32_t uidOverride = CredentialUnchanged,
                             uint32_t gidOverride = CredentialUnchanged,
                             bool strace = false, bool straceErrors = false,
                             bool quiet = false, bool trackLaunch = true, bool service = false,
                             bool consoleOutput = false, BootScriptOrigin boot = BootScriptOrigin::None,
                             const char* initialPath = nullptr, const char* initialCwd = nullptr)
{
    if(!ShutdownLaunchAllowed()) {
        KPrintf("shell: shutdown in progress\n");return -108;
    }
    const uint32_t requestedUid=uidOverride==CredentialUnchanged?DesktopUid:uidOverride;
    if(!service && !OomRecoveryAdmitApplication(path,requestedUid))return -12;
    ExecutableImage image{};
    PathBuffer executablePath;
    if (!executablePath.allocate()) return -12;
    Vnode* vnode = nullptr;
    int readResult = VfsOpenExecutable(path, &vnode, executablePath, executablePath.capacity());
    if (!readResult) readResult = ReadExecutableImage(vnode, &image);
    if (vnode) VfsClose(vnode);
    if (readResult != 0)
    {
        KPrintf("shell: cannot load '%s'\n", path);
        return -1;
    }

    if (ElfIsIa32Executable(image.data, image.size))
    {
        KPrintf("ia32 binary not supported: %s\n", static_cast<const char*>(executablePath));
        FreeExecutableImage(&image);
        return -1;
    }

    DbgPrintf("SHELL: loaded '%s' (%lu bytes)\n", path, image.size);

    // Disable interrupts during process creation to avoid timer ISR interference
    __asm__ volatile("cli");

    // Count environment entries
    int envc = 0;
    const auto* defaults=ShellGetDefaultEnvp();
    while (defaults[envc]) ++envc;

    const uint32_t uid = uidOverride == CredentialUnchanged ? DesktopUid : uidOverride;
    const uint32_t gid = gidOverride == CredentialUnchanged ? LaunchPrimaryGroup(uid) : gidOverride;
    const char* launchEnv[sizeof(g_directEnvironment.entries) / sizeof(g_directEnvironment.entries[0])];
    char userEnv[32], loginEnv[32];
    const char* cursorSize = ShellCursorSizeEnv();
    LaunchIdentityEnvironment(userEnv, false, uid);
    LaunchIdentityEnvironment(loginEnv, true, uid);
    for (int i = 0; i <= envc; ++i) {
        launchEnv[i] = ShellLaunchEnvironmentEntry(defaults[i], uid);
        if (defaults[i] && StrEq(defaults[i], "USER=root")) launchEnv[i] = userEnv;
        if (defaults[i] && StrEq(defaults[i], "LOGNAME=root")) launchEnv[i] = loginEnv;
        if (defaults[i] && StrEq(defaults[i], "XCURSOR_SIZE=24")) launchEnv[i] = cursorSize;
    }
    if (BrookSteamLaunchPath(initialPath ? initialPath : path)) {
        Ia32EntryRequest("steam launch");
        envc = DropBrookSteamSystemBus(launchEnv, envc);
        launchEnv[envc] = nullptr;
    }
    Process* proc = ProcessCreateExecutable(image, argc, argv,
                                   envc, launchEnv, nullptr, uid, gid);

    __asm__ volatile("sti");

    FreeExecutableImage(&image);

    if (!proc)
    {
        KPrintf("shell: failed to create process from '%s'\n", path);
        return -1;
    }

    uint32_t ei = 0;
    while (executablePath[ei] && ei + 1 < sizeof(proc->exePath))
    {
        proc->exePath[ei] = executablePath[ei];
        ++ei;
    }
    proc->exePath[ei] = '\0';

    // Name the process after the binary
    const char* baseName = path;
    for (const char* p = path; *p; ++p)
        if (*p == '/') baseName = p + 1;

    uint32_t ni = 0;
    while (baseName[ni] && ni < 27)
    {
        proc->name[ni] = baseName[ni];
        ++ni;
    }
    // Append spawn index
    proc->name[ni++] = '_';
    if (g_spawnCount >= 10) proc->name[ni++] = static_cast<char>('0' + (g_spawnCount / 10) % 10);
    proc->name[ni++] = static_cast<char>('0' + g_spawnCount % 10);
    proc->name[ni] = '\0';
    FlightRecorderNameTask(proc);

    // Configure the unpublished child completely. Once SchedulerAddProcess
    // makes it runnable, even the next instruction may race its final reaping.
    // An explicit --cwd that cannot be entered (e.g. /data not mounted yet)
    // falls back to the shell's directory rather than failing the launch.
    if (initialCwd && ProcessFsSetInitialCwd(proc,initialCwd)) {
        SerialPrintf("shell: cwd '%s' unavailable for %s\n", initialCwd, path);
        initialCwd = nullptr;
    }
    if (!initialCwd && g_shellCwd[0] && ProcessFsSetInitialCwd(proc,g_shellCwd)) {
        ProcessDiscardUnpublished(proc);return -1;
    }
    proc->straceEnabled = strace || straceErrors;
    proc->straceErrorsOnly = straceErrors;
    proc->straceToKlog = g_spawnStraceKlog && proc->straceEnabled;
    g_spawnStraceKlog = false;
    if(consoleOutput) {
        for(unsigned fd=1;fd<=2;++fd) {
            proc->fds[fd].type=FdType::DebugConsole;
            proc->fds[fd].handle=nullptr;
        }
    }
    if (quiet) {
        proc->fds[1].type = FdType::DevNull;
        proc->fds[1].handle = nullptr;
        proc->fds[2].type = FdType::DevNull;
        proc->fds[2].handle = nullptr;
    }
    Process* launcher = ProcessCurrent();
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    proc->debugRemoteShell=ScopedRemoteShell();
#endif
    proc->launchId = trackLaunch && launcher ? launcher->launchId : 0;
    // Desktop applications have no controlling terminal. Keeping the default
    // kernel-console stdin makes ioquake3 enter its tty console path and makes
    // Wine try to transfer that unsupported descriptor to wineserver. Match
    // the debug-job launch contract for GUI launches while keeping stdout and
    // stderr available for diagnostics and interactive shell launches intact.
    if (proc->launchId && g_vfbNone) {
        proc->fds[0].type = FdType::DevNull;
        proc->fds[0].handle = nullptr;
    }
    proc->lifecycleRole = service ? ProcessLifecycleRole::Service : ProcessLifecycleRole::Application;

    // Set up compositor placement
    bool skipVfb = g_ttyFull || g_vfbNone;
    if (g_vfbFullscreenMode)
    {
        if (g_vfbFullscreenConsumed)
        {
            // Subsequent processes in fullscreen mode are wayland clients —
            // they don't own a VFB, the renderer (first process) does.
            skipVfb = true;
        }
        else
        {
            g_vfbFullscreenConsumed = true;
        }
    }
    if (!skipVfb)
    {
        if (WmIsActive())
        {
            // WM mode: create a window for this process
            int16_t winX = (g_winX >= 0) ? static_cast<int16_t>(g_winX)
                         : static_cast<int16_t>(40 + (g_spawnCount % 8) * 30);
            int16_t winY = (g_winY >= 0) ? static_cast<int16_t>(g_winY)
                         : static_cast<int16_t>(40 + (g_spawnCount % 8) * 30);
            g_winX = -1;  // Reset after use
            g_winY = -1;
            uint16_t vfbW = static_cast<uint16_t>(g_vfbWidth);
            uint16_t vfbH = static_cast<uint16_t>(g_vfbHeight);
            uint8_t upscale = g_scale;

            // Display size = VFB × upscale
            uint16_t displayW = static_cast<uint16_t>(vfbW * upscale);
            uint16_t displayH = static_cast<uint16_t>(vfbH * upscale);

            // Set up the VFB at native resolution
            CompositorSetupProcess(proc, winX + static_cast<uint32_t>(WmDesktopMetrics().clientOffsetX()),
                                   winY + static_cast<uint32_t>(WmDesktopMetrics().clientOffsetY()),
                                   vfbW, vfbH, 1);

            WmCreateWindow(proc, winX, winY, displayW, displayH, proc->name, upscale);
            DbgPrintf("SHELL: spawned '%s' pid=%u as WM window at (%d,%d) %ux%u (vfb %ux%u scale %u)\n",
                          proc->name, proc->pid, winX, winY, displayW, displayH, vfbW, vfbH, upscale);
        }
        else
        {
            int16_t destX, destY;
            uint32_t cols, rows;
            ComputeGridPosition(g_spawnCount, &destX, &destY, &cols, &rows);
            CompositorSetupProcess(proc, destX, destY, g_vfbWidth, g_vfbHeight, g_scale);
            DbgPrintf("SHELL: spawned '%s' pid=%u at (%d,%d) grid=%ux%u scale=%u\n",
                          proc->name, proc->pid, destX, destY, cols, rows, g_scale);
        }
    }
    const int pid = static_cast<int>(proc->pid);
    KPrintf("  → %s (pid %u)\n", proc->name, proc->pid);
    if (straceErrors) KPrintf("[strace-errors enabled for pid %u]\n", proc->pid);
    else if (strace) KPrintf("[strace enabled for pid %u]\n", proc->pid);
    ++g_spawnCount;
    // Only direct launches from the admitted boot script can mint the provider
    // pin. A later shell command, fork, or arbitrary executable cannot claim it.
    if (boot == BootScriptOrigin::GuardedDesktop && service && uid == DesktopUid &&
        (StrEq(executablePath, "/boot/INTLWL.ELF") || StrEq(executablePath, "/BOOT/INTLWL.ELF")) &&
        GpuWindowPinBootProvider(proc->incarnation))
        KPrintf("gpu-window: pinned boot provider pid=%u incarnation=%lu\n", proc->pid, proc->incarnation);
    if (boot != BootScriptOrigin::None && service && uid == DesktopUid &&
        VblankBootExecutable(executablePath) && DesktopVblankPinBootConsumer(proc->incarnation))
        KPrintf("glass-vblank: pinned boot waylandd pid=%u incarnation=%lu\n", proc->pid, proc->incarnation);
    SchedulerAddProcess(proc);
    return pid;
}

// ---------------------------------------------------------------------------
// Parse a line into argv tokens (modifies the line buffer in-place)
// ---------------------------------------------------------------------------

static int ParseLine(char* line, const char* argv[], uint32_t maxArgs)
{
    int argc = 0;
    char* p = line;

    while (*p && argc < static_cast<int>(maxArgs))
    {
        // Skip whitespace
        while (IsWhitespace(*p)) ++p;
        if (*p == '\0' || *p == '#') break;

        // Handle quoted strings
        if (*p == '"')
        {
            ++p;
            argv[argc++] = p;
            while (*p && *p != '"') ++p;
            if (*p == '"') *p++ = '\0';
        }
        else
        {
            argv[argc++] = p;
            while (*p && !IsWhitespace(*p)) ++p;
            if (*p) *p++ = '\0';
        }
    }

    return argc;
}

// ---------------------------------------------------------------------------
// Execute a single parsed command
// ---------------------------------------------------------------------------

// Forward declarations for built-in commands
static void CmdHelp();
static void CmdPs();
static void CmdMem();
static void CmdLs(int argc, const char* const* argv);

// Background wallpaper loader thread — reads ~8MB WALLPAPER.RAW without
// blocking the shell/WM init path.
static void WallpaperLoaderThread(void* /*arg*/)
{
    using namespace brook;
    struct FinishAssets { ~FinishAssets(){CompositorBootAssetsPending(false);} } finish;
    // A generic install keeps its full-resolution wallpaper in the checked
    // store; the 8 MiB capsule INITRD only has room for a reduced copy.
    // boot_paths.h: the store copy first on a generic install, then the initrd.
    const auto& candidates = ImageBootPaths.wallpaper;
    VnodeStat st{};
    const char* path = nullptr;
    for (uint32_t c = 0; c < ImageBootPaths.wallpaperCount; ++c)
    {
        const char* candidate = candidates[c];
        VnodeStat info{};
        if (VfsLstatPath(candidate, &info) == 0 && !info.isDir && !info.isSymlink && info.size > 8 &&
            info.size <= 8 + 3840ull * 2160 * 4)
        {
            st = info;
            path = candidate;
            break;
        }
    }
    if (!path)
    {
        KLog("wallpaper: no usable WALLPAPER.RAW (%u location%s checked)",
             unsigned(sizeof(candidates) / sizeof(candidates[0])), sizeof(candidates) > sizeof(candidates[0]) ? "s" : "");
        return;
    }
    KLog("wallpaper: loading %s (%llu bytes)", path, st.size);

    auto* pixels = static_cast<uint32_t*>(kmalloc(st.size));
    if (!pixels)
    {
        KLog("wallpaper: alloc failed (%llu bytes)", st.size);
        return;
    }

    Vnode* vn = VfsOpen(path, 0);
    if (!vn)
    {
        kfree(pixels);
        KLog("wallpaper: open failed");
        return;
    }

    uint64_t off = 0;
    uint64_t remaining = st.size;
    auto* dest = reinterpret_cast<uint8_t*>(pixels);
    while (remaining > 0)
    {
        uint64_t chunk = remaining > 65536 ? 65536 : remaining;
        int rd = VfsRead(vn, dest + off, chunk, &off);
        if (rd <= 0) break;
        remaining -= rd;
    }
    VfsClose(vn);

    if (remaining != 0)
    {
        kfree(pixels);
        KLog("wallpaper: read error");
        return;
    }

    uint32_t wpW = pixels[0];
    uint32_t wpH = pixels[1];
    uint64_t expected = 8 + static_cast<uint64_t>(wpW) * wpH * 4;
    if (st.size == expected && wpW > 0 && wpH > 0
        && wpW <= 3840 && wpH <= 2160)
    {
        uint32_t displayW=0,displayH=0;
        CompositorGetPhysDims(&displayW,&displayH);
        uint32_t* fitted=nullptr;
        if(displayW && displayH && uint64_t(displayW)*displayH<=16777216 &&
           (displayW!=wpW || displayH!=wpH))
            fitted=static_cast<uint32_t*>(kmalloc(uint64_t(displayW)*displayH*4));
        if(fitted) {
            // Center-cover and filter once at boot. Steady-state rendering still
            // uses the pre-rendered wallpaper with no scaling cost per frame.
            uint32_t cropW=wpW,cropH=wpH;
            if(uint64_t(wpW)*displayH>uint64_t(wpH)*displayW)cropW=uint64_t(wpH)*displayW/displayH;
            else cropH=uint64_t(wpW)*displayH/displayW;
            if(!cropW)cropW=1;if(!cropH)cropH=1;
            const uint64_t originX=uint64_t(wpW-cropW)<<15,originY=uint64_t(wpH-cropH)<<15;
            const uint64_t stepX=displayW>1?(uint64_t(cropW-1)<<16)/(displayW-1):0;
            const uint64_t stepY=displayH>1?(uint64_t(cropH-1)<<16)/(displayH-1):0;
            const auto* image=pixels+2;
            for(uint32_t y=0;y<displayH;++y) {
                const uint64_t sy=originY+y*stepY;const uint32_t y0=sy>>16,y1=y0+1<wpH?y0+1:y0,fy=(sy>>8)&255;
                for(uint32_t x=0;x<displayW;++x) {
                    const uint64_t sx=originX+x*stepX;const uint32_t x0=sx>>16,x1=x0+1<wpW?x0+1:x0,fx=(sx>>8)&255;
                    const uint32_t a=image[uint64_t(y0)*wpW+x0],b=image[uint64_t(y0)*wpW+x1];
                    const uint32_t c=image[uint64_t(y1)*wpW+x0],d=image[uint64_t(y1)*wpW+x1];
                    uint32_t color=0xff000000;
                    for(unsigned shift=0;shift<24;shift+=8) {
                        const uint32_t top=((a>>shift)&255)*(256-fx)+((b>>shift)&255)*fx;
                        const uint32_t bottom=((c>>shift)&255)*(256-fx)+((d>>shift)&255)*fx;
                        color|=((top*(256-fy)+bottom*fy)>>16)<<shift;
                    }
                    fitted[uint64_t(y)*displayW+x]=color;
                }
            }
            kfree(pixels);CompositorSetWallpaper(fitted,displayW,displayH);
            KLog("wallpaper: fitted once %ux%u to %ux%u",wpW,wpH,displayW,displayH);
        } else {
            CompositorSetWallpaper(pixels + 2, wpW, wpH);
            KLog("wallpaper: loaded (%ux%u)", wpW, wpH);
        }
    }
    else
    {
        kfree(pixels);
        KLog("wallpaper: bad header (%ux%u, size %llu)", wpW, wpH, st.size);
    }
}

static int ExecCommand(int argc, const char* const* argv, BootScriptOrigin boot = BootScriptOrigin::None)
{
    if (argc == 0) return 0;

    const char* cmd = argv[0];

    // Built-in: help
    if (StrEq(cmd, "help") || StrEq(cmd, "?"))
    {
        CmdHelp();
        return 0;
    }

    // Built-in: clear
    if (StrEq(cmd, "clear") || StrEq(cmd, "cls"))
    {
        TtyClear();
        return 0;
    }

    // Built-in: source <script> — execute a boot script
    if (StrEq(cmd, "source") && argc >= 2)
    {
        char resolved[128];
        // Try as-is first, then with / prefix
        if (argv[1][0] == '/')
        {
            uint32_t i = 0;
            for (; i < sizeof(resolved) - 1 && argv[1][i]; i++)
                resolved[i] = argv[1][i];
            resolved[i] = '\0';
        }
        else
        {
            resolved[0] = '/';
            uint32_t i = 0;
            for (; i < sizeof(resolved) - 2 && argv[1][i]; i++)
                resolved[i + 1] = argv[1][i];
            resolved[i + 1] = '\0';
        }
        return ShellExecScript(resolved);
    }

    // Built-in: ps
    if (StrEq(cmd, "ps"))
    {
        CmdPs();
        return 0;
    }

    // Built-in: mem
    if (StrEq(cmd, "mem"))
    {
        CmdMem();
        return 0;
    }

    // Built-in: cd <path> — change shell working directory (propagates to spawned procs)
    if (StrEq(cmd, "cd"))
    {
        if (argc < 2)
        {
            KPrintf("cd: %s\n", g_shellCwd[0] ? g_shellCwd : "/");
            return 0;
        }
        const char* target = argv[1];
        if (target[0] == '/')
        {
            StrCopy(g_shellCwd, target, sizeof(g_shellCwd));
        }
        else
        {
            // Relative path: append to current CWD
            char buf[128];
            uint32_t ci = 0;
            const char* base = g_shellCwd[0] ? g_shellCwd : "/";
            for (uint32_t i = 0; base[i] && ci < sizeof(buf) - 2; ++i)
                buf[ci++] = base[i];
            if (ci > 0 && buf[ci-1] != '/') buf[ci++] = '/';
            for (uint32_t i = 0; target[i] && ci < sizeof(buf) - 1; ++i)
                buf[ci++] = target[i];
            buf[ci] = '\0';
            StrCopy(g_shellCwd, buf, sizeof(g_shellCwd));
        }
        // Strip trailing slash (unless root)
        uint32_t len = 0;
        while (g_shellCwd[len]) len++;
        if (len > 1 && g_shellCwd[len-1] == '/') g_shellCwd[len-1] = '\0';
        return 0;
    }

    // Built-in: ls [path]
    if (StrEq(cmd, "ls") || StrEq(cmd, "dir"))
    {
        CmdLs(argc, argv);
        return 0;
    }

    if (StrEq(cmd,"hwprobe") && argc>=2) {
        CompositorSetHardwareProbe(StrEq(argv[1],"on"));
        return 0;
    }

    // Built-in: set <key> [<value>]
    if (StrEq(cmd, "set") && argc >= 2)
    {
        // 'set wm' — enable window manager mode (no value needed)
        if (StrEq(argv[1], "wm"))
        {
            const bool wasActive = WmIsActive();
            WmInit();
            WmSetActive(true);
            g_ttyFull = false; // WM takes over the screen

            // Suppress TTY framebuffer rendering while the desktop is active.
            // Logs remain available over the bridge, serial and optional console.
            TtySuppressDisplay(true);

            if (wasActive)
            {
                // Already running: launcher shortcuts re-source `set wm` for
                // first-run-from-cold scripts. Don't re-spawn the kernel
                // console / wallpaper / debug-TCP threads, that would orphan
                // every prior app's window and leak helper processes.
                return 0;
            }

            // Prepare assets behind the splash, without blocking service startup.
            {
                CompositorBootAssetsPending(true);
                using namespace brook;
                Process* wpThread = KernelThreadCreate("wp_loader",
                    WallpaperLoaderThread, nullptr);
                if (wpThread) SchedulerAddProcess(wpThread);
                else CompositorBootAssetsPending(false);
            }

            KPrintf("window manager: enabled\n");

            // Spawn TCP debug server (streams kernel log on port 1234).
            DebugTcpSpawn();

            return 0;
        }

        if (argc < 3)
        {
            KPrintf("set: missing value\n");
            return -1;
        }

        if (StrEq(argv[1], "grid"))
        {
            // Parse "CxR" format
            const char* val = argv[2];
            uint32_t c = ParseUint(val);
            while (*val && *val != 'x' && *val != 'X') ++val;
            if (*val) ++val;
            uint32_t r = ParseUint(val);
            if (c > 0 && r > 0)
            {
                g_gridCols = c;
                g_gridRows = r;
                KPrintf("grid: %ux%u\n", c, r);
            }
            else
            {
                g_gridCols = 0;
                g_gridRows = 0;
                KPrintf("grid: auto\n");
            }
        }
        else if (StrEq(argv[1], "faultdump"))
        {
            // 'set faultdump verbose' / 'set faultdump summary' — the boot
            // script form of the bridge's `fault dump verbose on|off`.
            const bool verbose = StrEq(argv[2], "verbose");
            FaultDumpSetVerbose(verbose);
            KPrintf("faultdump: %s\n", verbose ? "verbose" : "summary");
        }
        else if (StrEq(argv[1], "scale"))
        {
            uint32_t s = ParseUint(argv[2]);
            if (s >= 1 && s <= 16)
            {
                g_scale = static_cast<uint8_t>(s);
                KPrintf("scale: %u\n", s);
            }
        }
        else if (StrEq(argv[1], "vfb"))
        {
            // 'set vfb auto' / 'set vfb full' — use physical FB size at scale 1
            // (i.e. fullscreen 1:1).  Convenient for wayland_flower.rc and
            // similar single-app shells where you want the client to occupy
            // the whole screen.
            if (StrEq(argv[2], "none"))
            {
                g_vfbNone = true;
                KPrintf("vfb: none (auto-window suppressed for spawned procs)\n");
                return 0;
            }
            if (StrEq(argv[2], "auto") || StrEq(argv[2], "full"))
            {
                uint32_t physW = 0, physH = 0;
                CompositorGetPhysDims(&physW, &physH);
                if (physW > 0 && physH > 0)
                {
                    g_vfbWidth  = physW;
                    g_vfbHeight = physH;
                    g_scale     = 1;
                    g_vfbFullscreenMode = true;
                    g_vfbFullscreenConsumed = false;
                    // Fullscreen client takes over the screen — silence the
                    // TTY framebuffer writer so kernel log lines don't draw
                    // over the client's surface.
                    TtySuppressDisplay(true);
                    KPrintf("vfb: %ux%u (physical, 1:1, tty suppressed, fullscreen)\n", physW, physH);
                }
                else
                {
                    KPrintf("vfb: physical dims unavailable\n");
                }
                return 0;
            }
            // Parse "WxH" format
            const char* val = argv[2];
            uint32_t w = ParseUint(val);
            while (*val && *val != 'x' && *val != 'X') ++val;
            if (*val) ++val;
            uint32_t h = ParseUint(val);
            if (w > 0 && h > 0)
            {
                g_vfbWidth = w;
                g_vfbHeight = h;
                // Asking for a concrete WxH means the next spawn does want
                // an auto-window — clear the sticky 'none'/'fullscreen' flags
                // so a Q2 launch after a Wayland-app launch (which sets
                // g_vfbNone=true) still gets its compositor VFB.
                g_vfbNone = false;
                g_vfbFullscreenMode = false;
                g_vfbFullscreenConsumed = false;
                KPrintf("vfb: %ux%u\n", w, h);
            }
        }
        else if (StrEq(argv[1], "pos"))
        {
            // Parse "XxY" or "X,Y" format for window position
            const char* val = argv[2];
            int32_t x = static_cast<int32_t>(ParseUint(val));
            while (*val && *val != 'x' && *val != 'X' && *val != ',') ++val;
            if (*val) ++val;
            int32_t y = static_cast<int32_t>(ParseUint(val));
            g_winX = x;
            g_winY = y;
            KPrintf("pos: %d,%d\n", x, y);
        }
        else if (StrEq(argv[1], "tty"))
        {
            if (StrEq(argv[2], "full"))
            {
                brook::TtySetRegion(0, 0, 0, 0);
                g_ttyFull = true;
                KPrintf("tty: full screen\n");
            }
            else if (StrEq(argv[2], "bar"))
            {
                constexpr uint32_t STATUS_BAR_LINES = 6;
                uint32_t barH = STATUS_BAR_LINES * brook::TtyLineHeight();
                uint32_t fbW = 0, fbH = 0;
                brook::TtyGetFramebufferDimensions(&fbW, &fbH, nullptr);
                if (fbH > barH)
                    brook::TtySetRegion(0, fbH - barH, fbW, barH);
                g_ttyFull = false;
                KPrintf("tty: status bar\n");
            }
        }
        else
        {
            KPrintf("set: unknown key '%s'\n", argv[1]);
        }
        return 0;
    }

    // Read-only kernel log window is opt-in, keeping normal desktops uncluttered.
    if (StrEq(cmd, "kconsole"))
    {
        if (!WmIsActive()) {
            KPrintf("kconsole: window manager not active (use 'set wm' first)\n");
            return -1;
        }
        KernelConsoleSpawn();
        return 0;
    }

    // Built-in: terminal — also the Terminal launcher's ordinary command.
    if (StrEq(cmd, "terminal"))
    {
        if (!WmIsActive()) {
            KPrintf("terminal: window manager not active (use 'set wm' first)\n");
            return -1;
        }
        return WmSpawnTerminal();
    }

    // Built-in: run [--as <name>] [--uid <uid>] [--gid <gid>] <path> [args...] — explicit run command
    // --as overrides argv[0] for the spawned process (useful for busybox applets)
    if (StrEq(cmd, "run") && argc >= 2)
    {
        int pathIdx = 1;
        const char* argv0Override = nullptr;
        uint32_t uidOverride = CredentialUnchanged;
        uint32_t gidOverride = CredentialUnchanged;
        bool strace = false;
        bool straceErrors = false;
        bool straceKlog = false;
        bool runOnce = false;
        bool quiet = false;
        bool service = false;
        bool consoleOutput = false;
        const char* cwd = nullptr;

        // Parse flags before the path
        while (pathIdx < argc) {
            if (StrEq(argv[pathIdx], "--as") && pathIdx + 1 < argc) {
                argv0Override = argv[pathIdx + 1];
                pathIdx += 2;
            } else if ((StrEq(argv[pathIdx], "--uid") || StrEq(argv[pathIdx], "--gid")) && pathIdx + 1 < argc) {
                uint32_t id;
                if (!ParseLaunchId(argv[pathIdx + 1], &id)) {
                    KPrintf("run: invalid %s value '%s'\n", argv[pathIdx], argv[pathIdx + 1]);
                    return -1;
                }
                if (StrEq(argv[pathIdx], "--uid")) uidOverride = id;
                else gidOverride = id;
                pathIdx += 2;
            } else if (StrEq(argv[pathIdx], "--cwd") && pathIdx + 1 < argc) {
                cwd = argv[pathIdx + 1];
                if (cwd[0] != '/') {
                    KPrintf("run: --cwd needs an absolute path\n");
                    return -1;
                }
                pathIdx += 2;
            } else if (StrEq(argv[pathIdx], "--home")) {
                cwd = DesktopHome;
                pathIdx++;
            } else if (StrEq(argv[pathIdx], "--strace")) {
                strace = true;
                pathIdx++;
            } else if (StrEq(argv[pathIdx], "--strace-klog")) {
                strace = true;
                straceKlog = true;
                pathIdx++;
            } else if (StrEq(argv[pathIdx], "--strace-errors")) {
                straceErrors = true;
                pathIdx++;
            } else if (StrEq(argv[pathIdx], "--service")) {
                service = true;
                pathIdx++;
            } else if (StrEq(argv[pathIdx], "--once")) {
                // Idempotent spawn: skip if a process with the same basename
                // is already running. Used by re-sourceable launcher scripts
                // (`set wm; run --once waylandd; run app`) so re-clicking
                // the launcher doesn't double-spawn the rendering server.
                runOnce = true;
                pathIdx++;
            } else if (StrEq(argv[pathIdx], "--console")) {
                consoleOutput=true;
                pathIdx++;
            } else if (StrEq(argv[pathIdx], "--quiet")) {
                quiet = true;
                pathIdx++;
            } else {
                break;
            }
        }

        if (pathIdx >= argc)
        {
            KPrintf("usage: run [--as <name>] [--uid <uid>] [--gid <gid>] [--cwd <dir>|--home] [--strace|--strace-klog] [--quiet|--console] [--once] [--service] <path> [args...]\n");
            return -1;
        }

        char resolved[128];
        if (!ResolveBinaryPath(argv[pathIdx], resolved, sizeof(resolved)))
        {
            KPrintf("shell: '%s' not found\n", argv[pathIdx]);
            return -1;
        }

        if (runOnce)
        {
            // Extract basename from resolved path for the live-process lookup.
            const char* base = resolved;
            for (const char* q = resolved; *q; ++q)
                if (*q == '/') base = q + 1;
            // The boot GPU provider is the same waylandd built with the Vulkan
            // compositor but runs as INTLWL.ELF; a second server would steal
            // the session socket and route every later app to CPU composition.
            const bool providerRunning = StrEq(base, "waylandd") &&
                SchedulerFindProcessByBaseName("INTLWL.ELF");
            if (providerRunning || SchedulerFindProcessByBaseName(base))
            {
                KPrintf("shell: '%s' already running, skipping\n", base);
                return 0;
            }
        }

        // Build the effective argv starting from the user's args.
        const char* effArgv[32];
        int effArgc = argc - pathIdx;
        if (effArgc > 32) effArgc = 32;
        for (int i = 0; i < effArgc; ++i) effArgv[i] = argv[pathIdx + i];
        effArgv[0] = resolved;

        // Shebang unwinding: up to 4 levels of script-invoking-script.
        static char shebangPath[128];
        static char interpStore[4][128];
        static char interpArgStore[4][128];
        static char scriptStore[4][128];
        StrCopy(shebangPath, resolved, sizeof(shebangPath));

        for (int depth = 0; depth < 4; ++depth)
        {
            char interp[128];
            char interpArg[128];
            if (!PeekShebang(shebangPath, interp, sizeof(interp),
                             interpArg, sizeof(interpArg)))
                break;

            if (!ResolveBinaryPath(interp, interpStore[depth],
                                   sizeof(interpStore[depth])))
            {
                KPrintf("shell: interpreter '%s' not found (for %s)\n",
                        interp, shebangPath);
                return -1;
            }
            StrCopy(interpArgStore[depth], interpArg,
                    sizeof(interpArgStore[depth]));

            // Preserve the script path in a STABLE per-depth buffer before we
            // overwrite shebangPath with the interpreter below. nArgv stores a
            // pointer to this buffer as the script argument; without this copy
            // it would alias shebangPath and get clobbered, so the interpreter
            // would receive its own path as the script (e.g. `bash -e bash`),
            // producing "cannot execute binary file". This is what broke
            // makeWrapper-style nix wrappers (es2gears, supertuxkart, …).
            StrCopy(scriptStore[depth], shebangPath, sizeof(scriptStore[depth]));

            const char* nArgv[32];
            int nArgc = 0;
            nArgv[nArgc++] = interpStore[depth];
            if (interpArgStore[depth][0] && nArgc < 31)
                nArgv[nArgc++] = interpArgStore[depth];
            if (nArgc < 31) nArgv[nArgc++] = scriptStore[depth];
            for (int i = 1; i < effArgc && nArgc < 31; ++i)
                nArgv[nArgc++] = effArgv[i];

            for (int i = 0; i < nArgc; ++i) effArgv[i] = nArgv[i];
            effArgc = nArgc;
            StrCopy(shebangPath, interpStore[depth], sizeof(shebangPath));
        }

        g_spawnStraceKlog = straceKlog;
        if (argv0Override)
        {
            const char* newArgv[32];
            newArgv[0] = argv0Override;
            for (int i = 1; i < effArgc && i < 31; ++i)
                newArgv[i] = effArgv[i];
            return SpawnProcess(shebangPath, effArgc, newArgv, uidOverride, gidOverride,
                                strace, straceErrors, quiet, !runOnce, service, consoleOutput,
                                BootScriptOrigin::None, resolved, cwd);
        }
        return SpawnProcess(shebangPath, effArgc, effArgv, uidOverride, gidOverride,
                            strace, straceErrors, quiet, !runOnce, service, consoleOutput,
                            (StrEq(argv[pathIdx], "/boot/INTLWL.ELF") || VblankBootExecutable(argv[pathIdx]))
                                ? boot : BootScriptOrigin::None, resolved, cwd);
    }

    // Built-in: wait — block until all user processes finish
    if (StrEq(cmd, "wait"))
    {
        // In script mode, 'wait' is a no-op — the scheduler hasn't started yet.
        // Processes will begin running after the script finishes and
        // SchedulerStart() is called. In interactive mode (future), this could
        // block until all child processes have exited.
        if (g_scriptMode)
        {
            KPrintf("(wait deferred until scheduler starts)\n");
            return 0;
        }
        KPrintf("Waiting for processes...\n");
        while (SchedulerReadyCount() > 0)
        {
            __asm__ volatile("hlt");
        }
        KPrintf("All processes finished.\n");
        return 0;
    }

    // TPM GetCapability sample (lockout counter); never any other TPM command.
    if(StrEq(cmd,"tpminfo")) {TpmLogInfo("console");return 0;}
#if defined(BROOK_VOLUME_ENCRYPTION)
    if(StrEq(cmd,"cryptvol")) return CryptVolCommand(argc,argv);
#endif

    // Cooperative desktop lifecycle; never discard unsaved application work.
    if(StrEq(cmd,"shutdown")||StrEq(cmd,"halt")||StrEq(cmd,"reboot")) {
        ShutdownDesktopRequest(StrEq(cmd,"reboot"),ShutdownOrigin::Console);
        KPrintf("%s\n",ShutdownDesktopStatus());return 0;
    }

    // Built-in: panic [message] — deliberately trigger a kernel panic (for testing)
    if (StrEq(cmd, "panic"))
    {
        const char* msg = (argc >= 2) ? argv[1] : "deliberate test panic";
        KernelPanic("SHELL: %s\n", msg);
    }

    // Built-in: crashtest <mode> — trigger specific kernel crash types
    if (StrEq(cmd, "crashtest"))
    {
        const char* mode = (argc >= 2) ? argv[1] : nullptr;
        if (!mode || StrEq(mode, "help"))
        {
            SerialPuts("crashtest modes:\n"
                       "  panic       — KernelPanic() with message\n"
                       "  nullptr     — kernel NULL pointer dereference (#PF)\n"
                       "  divzero     — kernel divide by zero (#DE)\n"
                       "  gpf         — trigger #GP via invalid MSR write\n"
                       "  stackoverflow — kernel stack overflow via recursion\n"
                       "  ud          — undefined opcode (#UD)\n"
                       "  doublefault — corrupt RSP to trigger double fault\n");
            return 0;
        }
        if (StrEq(mode, "panic"))
        {
            KernelPanic("crashtest: deliberate kernel panic");
        }
        else if (StrEq(mode, "seriallock"))
        {
            // The reset test requires explicit QEMU fw_cfg and is unavailable
            // on the physical boot path. Intentionally retain the lock.
            if(!PanicTestResetEnabled()) {SerialPuts("crashtest: seriallock requires QEMU reset test\n");return -1;}
            SerialLock();
            KernelPanic("crashtest: panic while serial lock held");
        }
        else if (StrEq(mode, "badrbp"))
        {
            if(!PanicTestResetEnabled()) {SerialPuts("crashtest: badrbp requires QEMU reset test\n");return -1;}
            __asm__ volatile("movabs $0xffff800000000000, %%rbp; ud2" ::: "memory");
            __builtin_unreachable();
        }
        else if (StrEq(mode, "nullptr"))
        {
            // Write to an unmapped kernel-space address — guaranteed to fault.
            // 0xFFFFFF0000000000 is in the higher half but well outside our mappings.
            volatile int* p = reinterpret_cast<volatile int*>(0xFFFFFF0000000000ULL);
            *p = 42;
        }
        else if (StrEq(mode, "divzero"))
        {
            volatile int a = 1, b = 0;
            *(volatile int*)&a = a / b;
        }
        else if (StrEq(mode, "gpf"))
        {
            // Write to an invalid MSR — triggers #GP
            __asm__ volatile("wrmsr" :: "c"(0xDEAD), "a"(0), "d"(0));
        }
        else if (StrEq(mode, "stackoverflow"))
        {
            // Use a simple recursive function pointer to eat stack
            typedef void (*RecurseFn)(volatile int);
            static RecurseFn g_recurse;
            g_recurse = [](volatile int d) __attribute__((noinline)) {
                volatile char buf[4096];
                buf[0] = (char)d;
                g_recurse(d + 1);
            };
            g_recurse(0);
        }
        else if (StrEq(mode, "ud"))
        {
            __asm__ volatile("ud2");
        }
        else
        {
            SerialPuts("crashtest: unknown mode\n");
        }
        return 0;
    }

    if (StrEq(cmd, "notifications")) { SystemNoticePrintHistory(); return 0; }

    // Built-in: log — dump kernel log
    if (StrEq(cmd, "log"))
    {
        KLogDump();
        return 0;
    }

    if (StrEq(cmd, "flight-recorder") && argc == 1) {
        FlightRecorderPrintStatus();
        return 0;
    }

    // Built-in: profile <duration_s> [absolute_directory] — start sampling profiler
    // Duration is in seconds (converted to ms internally).
    if (StrEq(cmd, "profile"))
    {
        uint32_t secs = 0;
        if (argc >= 2) {
            // Simple atoi
            const char* s = argv[1];
            while (*s >= '0' && *s <= '9')
                secs = secs * 10 + (*s++ - '0');
        }
        if (secs == 0) secs = 10;  // default 10 seconds
        if (const int error = ProfilerStart(secs * 1000, argc >= 3 ? argv[2] : nullptr)) {
            KPrintf("PROFILER: start failed (%d)\n", error);
            return error;
        }
        KPrintf("PROFILER: starting %u second capture\n", secs);
        return 0;
    }

    if (StrEq(cmd, "unixlife") && argc == 2) {
        bool enabled = StrEq(argv[1], "on");
        if (!enabled && !StrEq(argv[1], "off")) return -1;
        UnixLifeControl(enabled);
        KPrintf("Unix lifetime trace: %s\n", enabled ? "armed/reset" : "disabled/preserved");
        return 0;
    }

    // Built-in: heap [check|poison on|poison off] — heap diagnostics
    if (StrEq(cmd, "heap"))
    {
        if (argc >= 2 && StrEq(argv[1], "check"))
        {
            bool ok = HeapCheckIntegrity();
            KPrintf("Heap integrity: %s\n", ok ? "OK" : "CORRUPT");
        }
        else if (argc >= 2 && StrEq(argv[1], "timing"))
        {
            if (argc >= 3) {
                if (StrEq(argv[2], "on")) HeapTimingEnable(true);
                else if (StrEq(argv[2], "off")) HeapTimingEnable(false);
                else if (StrEq(argv[2], "reset")) HeapTimingReset();
                else if (!StrEq(argv[2], "status")) return -1;
            }
            char report[768];
            HeapTimingFormat(report, sizeof(report));
            KPrintf("%s", report);
        }
        else if (argc >= 3 && StrEq(argv[1], "poison"))
        {
            bool on = StrEq(argv[2], "on");
            HeapSetPoison(on);
            KPrintf("Heap poison: %s\n", on ? "enabled" : "disabled");
        }
        else
        {
            HeapDumpStats();
        }
        return 0;
    }

    // Built-in: modload <path> — load a kernel module
    if (StrEq(cmd, "modload") && argc >= 2)
    {
        if(ScopedRemoteShell())return -13;
        ModuleHandle* h = ModuleLoad(argv[1]);
        if (h)
            KPrintf("Loaded module '%s' v%s\n", h->info->name, h->info->version);
        else
            KPrintf("Failed to load '%s'\n", argv[1]);
        return h ? 0 : -1;
    }

    // Built-in: modunload <name> — unload a kernel module
    if (StrEq(cmd, "modunload") && argc >= 2)
    {
        if(ScopedRemoteShell())return -13;
        ModuleHandle* h = ModuleFind(argv[1]);
        if (h)
        {
            KPrintf("Unloading module '%s'\n", argv[1]);
            if (!ModuleUnload(h)) { KPrintf("Module is busy or permanently retained\n"); return -1; }
        }
        else
        {
            KPrintf("Module '%s' not found\n", argv[1]);
        }
        return 0;
    }

    // Built-in: modlist — list loaded modules
    if (StrEq(cmd, "modlist") || StrEq(cmd, "lsmod"))
    {
        ModuleDump();
        return 0;
    }

    // Session master control, also usable before the graphical settings app.
    if (StrEq(cmd,"volume")) {
        uint32_t control=AudioOutputControl();
        if(argc>2){KPrintf("Usage: volume [0..100|mute|unmute]\n");return -1;}
        if(argc==2){
            if(StrEq(argv[1],"mute"))control|=BROOK_AUDIO_MUTED;
            else if(StrEq(argv[1],"unmute"))control&=~BROOK_AUDIO_MUTED;
            else {
                const char* p=argv[1];unsigned value=0,digits=0;
                while(*p>='0'&&*p<='9'&&digits<4){value=value*10+(*p++-'0');++digits;}
                if(*p||!digits||value>100){KPrintf("Usage: volume [0..100|mute|unmute]\n");return -1;}
                control=(control&BROOK_AUDIO_MUTED)|value;
            }
            AudioSetUserOutputControl(control,StrEq(argv[1],"unmute"));
        }
        KPrintf("Volume: %u%% %s (%s)\n",brook_audio_volume(control),
            control&BROOK_AUDIO_MUTED?"muted":"unmuted",AudioAvailable()?"device ready":"no audio device");
        SerialPrintf("AUDIO_OUTPUT level=%u muted=%u available=%u\n",brook_audio_volume(control),
            !!(control&BROOK_AUDIO_MUTED),AudioAvailable());
        return 0;
    }

    // Built-in: beep [freq] [ms] — play a sine wave tone via HDA audio
    if (StrEq(cmd, "beep"))
    {
        if (!AudioAvailable())
        {
            KPrintf("No audio driver registered\n");
            return -1;
        }

        uint32_t freq = 440;    // A4 by default
        uint32_t durationMs = 500;

        if (argc >= 2) {
            const char* s = argv[1]; freq = 0;
            while (*s >= '0' && *s <= '9') freq = freq * 10 + (*s++ - '0');
        }
        if (argc >= 3) {
            const char* s = argv[2]; durationMs = 0;
            while (*s >= '0' && *s <= '9') durationMs = durationMs * 10 + (*s++ - '0');
        }
        if (freq < 20) freq = 20;
        if (freq > 20000) freq = 20000;
        if (durationMs > 10000) durationMs = 10000;

        // Generate 16-bit mono PCM at 48000 Hz
        constexpr uint32_t sampleRate = 48000;
        uint32_t numSamples = (sampleRate * durationMs) / 1000;
        uint32_t bufSize = numSamples * 2; // 16-bit = 2 bytes per sample

        // Sine approximation lookup table (256 entries, Q15 format)
        // sin(i * 2π / 256) * 32767
        static const int16_t sinTable[256] = {
                 0,    804,   1608,   2410,   3212,   4011,   4808,   5602,
              6393,   7179,   7962,   8739,   9512,  10278,  11039,  11793,
             12539,  13279,  14010,  14732,  15446,  16151,  16846,  17530,
             18204,  18868,  19519,  20159,  20787,  21403,  22005,  22594,
             23170,  23731,  24279,  24811,  25329,  25832,  26319,  26790,
             27245,  27683,  28105,  28510,  28898,  29268,  29621,  29956,
             30273,  30571,  30852,  31113,  31356,  31580,  31785,  31971,
             32137,  32285,  32412,  32521,  32609,  32678,  32728,  32757,
             32767,  32757,  32728,  32678,  32609,  32521,  32412,  32285,
             32137,  31971,  31785,  31580,  31356,  31113,  30852,  30571,
             30273,  29956,  29621,  29268,  28898,  28510,  28105,  27683,
             27245,  26790,  26319,  25832,  25329,  24811,  24279,  23731,
             23170,  22594,  22005,  21403,  20787,  20159,  19519,  18868,
             18204,  17530,  16846,  16151,  15446,  14732,  14010,  13279,
             12539,  11793,  11039,  10278,   9512,   8739,   7962,   7179,
              6393,   5602,   4808,   4011,   3212,   2410,   1608,    804,
                 0,   -804,  -1608,  -2410,  -3212,  -4011,  -4808,  -5602,
             -6393,  -7179,  -7962,  -8739,  -9512, -10278, -11039, -11793,
            -12539, -13279, -14010, -14732, -15446, -16151, -16846, -17530,
            -18204, -18868, -19519, -20159, -20787, -21403, -22005, -22594,
            -23170, -23731, -24279, -24811, -25329, -25832, -26319, -26790,
            -27245, -27683, -28105, -28510, -28898, -29268, -29621, -29956,
            -30273, -30571, -30852, -31113, -31356, -31580, -31785, -31971,
            -32137, -32285, -32412, -32521, -32609, -32678, -32728, -32757,
            -32767, -32757, -32728, -32678, -32609, -32521, -32412, -32285,
            -32137, -31971, -31785, -31580, -31356, -31113, -30852, -30571,
            -30273, -29956, -29621, -29268, -28898, -28510, -28105, -27683,
            -27245, -26790, -26319, -25832, -25329, -24811, -24279, -23731,
            -23170, -22594, -22005, -21403, -20787, -20159, -19519, -18868,
            -18204, -17530, -16846, -16151, -15446, -14732, -14010, -13279,
            -12539, -11793, -11039, -10278,  -9512,  -8739,  -7962,  -7179,
             -6393,  -5602,  -4808,  -4011,  -3212,  -2410,  -1608,   -804,
        };

        // Cap buffer at 64KB (HDA buffer limit)
        if (bufSize > 65536) bufSize = 65536;
        numSamples = bufSize / 2;

        auto* buf = static_cast<int16_t*>(kmalloc(bufSize));
        if (!buf) { KPrintf("Out of memory\n"); return -1; }

        // Generate sine wave using fixed-point phase accumulator
        // phase is 24.8 fixed point into the 256-entry table
        uint32_t phaseInc = (freq * 256 * 256) / sampleRate;
        uint32_t phase = 0;
        for (uint32_t i = 0; i < numSamples; i++)
        {
            uint8_t idx = (phase >> 8) & 0xFF;
            buf[i] = sinTable[idx] / 2; // -16383..16383 (50% volume)
            phase += phaseInc;
        }

        KPrintf("Playing %u Hz for %u ms (%u samples)\n", freq, durationMs, numSamples);
        int ret = AudioPlay(buf, bufSize, sampleRate, 1, 16);
        if (ret < 0)
            KPrintf("AudioPlay failed: %d\n", ret);

        kfree(buf);
        return ret >= 0 ? 0 : -1;
    }

    // Built-in: sched [policy_name] — show or switch scheduler policy
    if (StrEq(cmd, "sched"))
    {
        if (argc < 2)
        {
            KPrintf("Scheduler policy: %s\n", SchedulerPolicyName());
            return 0;
        }
        if (StrEq(argv[1], "yield-native")) {
            if (argc > 3 || (argc == 3 && !StrEq(argv[2], "status") &&
                             !StrEq(argv[2], "on") && !StrEq(argv[2], "off"))) {
                KPrintf("Usage: sched yield-native [status|on|off]\n");
                return -1;
            }
            const int mode = argc != 3 ? -1 : StrEq(argv[2], "on") ? 1 : StrEq(argv[2], "off") ? 0 : -1;
            KPrintf("sched yield-native=%s\n", SyscallNativeYieldMode(mode) ? "on" : "off");
            return 0;
        }
        // int30p A/B: sched yield-fast|wake-idle on|off (boot features of the same name).
        if (argc >= 3 && (StrEq(argv[1], "yield-fast") || StrEq(argv[1], "wake-idle")))
        {
            const int mode = StrEq(argv[2], "on") ? 1 : StrEq(argv[2], "off") ? 0 : -1;
            const bool on = StrEq(argv[1], "yield-fast") ? SchedulerYieldFastMode(mode) : SchedulerWakeIdleMode(mode);
            KPrintf("sched %s=%s\n", argv[1], on ? "on" : "off");
            return 0;
        }
        const bool applied = SchedulerSwitchPolicy(argv[1]);
        if (applied)
            KPrintf("Switched to '%s'\n", argv[1]);
        else
            KPrintf("Failed to switch to '%s'\n", argv[1]);
        return applied ? 0 : -1;
    }

    // Built-in: display [WxH] — show or change display mode
    if (StrEq(cmd, "display") || StrEq(cmd, "mode"))
    {
        if (argc < 2)
        {
            DisplayMode dm;
            DisplayGetMode(&dm);
            const DisplayOps* active = DisplayGetActive();
            KPrintf("Display: %s, %ux%u @ %ubpp, stride=%u\n",
                    active->name, dm.width, dm.height, dm.bpp, dm.stride);
            return 0;
        }
        // Parse WxH
        uint32_t w = 0, h = 0;
        const char* p = argv[1];
        while (*p >= '0' && *p <= '9') w = w * 10 + (*p++ - '0');
        if (*p == 'x' || *p == 'X') p++;
        while (*p >= '0' && *p <= '9') h = h * 10 + (*p++ - '0');
        if (w == 0 || h == 0) {
            KPrintf("Usage: display <width>x<height>  (e.g. display 1280x720)\n");
            return -1;
        }
        if (DisplaySetMode(w, h))
            KPrintf("Display mode set to %ux%u\n", w, h);
        else
            KPrintf("Failed to set display mode %ux%u\n", w, h);
        return 0;
    }

    // Built-in: strace <pid|name|all> [off|klog] — enable/disable syscall tracing
    if (StrEq(cmd, "strace"))
    {
        if (argc < 2) {
            KPrintf("Usage: strace <pid|name|all> [off|klog]\n");
            return 0;
        }
        bool enable = !(argc >= 3 && StrEq(argv[2], "off"));
        // klog: records go to the kernel log ring (rate limited), not serial.
        const uint32_t straceFilter = argc >= 3 && StrEq(argv[2], "klog") ? 1u << 7 : 0;

        if (StrEq(argv[1], "all")) {
            StraceEnableAll(enable, straceFilter);
            KPrintf("strace %s for all processes\n", enable ? "ON" : "OFF");
        } else {
            // Try as pid first
            uint32_t pid = 0;
            const char* s = argv[1];
            while (*s >= '0' && *s <= '9')
                pid = pid * 10 + (*s++ - '0');
            if (*s == '\0' && pid > 0) {
                if (StraceEnablePid(pid, enable, straceFilter))
                    KPrintf("strace %s for pid %u\n", enable ? "ON" : "OFF", pid);
                else
                    KPrintf("pid %u not found\n", pid);
            } else {
                int count = StraceEnableName(argv[1], enable, straceFilter);
                KPrintf("strace %s for %d process(es) matching '%s'\n",
                        enable ? "ON" : "OFF", count, argv[1]);
            }
        }
        return 0;
    }

    // Try as a program name (implicit run)
    char resolved[128];
    if (ResolveBinaryPath(cmd, resolved, sizeof(resolved)))
    {
        return SpawnProcess(resolved, argc, argv);
    }

    KPrintf("shell: unknown command '%s'\n", cmd);
    return -1;
}

// ---------------------------------------------------------------------------
// Built-in command implementations
// ---------------------------------------------------------------------------

static void CmdHelp()
{
    KPrintf("Brook shell commands:\n");
    KPrintf("  run [--as name] <prog> [args]  Launch a program\n");
    KPrintf("  terminal           Open a Bash terminal window\n");
    KPrintf("  kconsole           Open the kernel log window\n");
    KPrintf("  <prog> [args]      Same as 'run <prog>'\n");
    KPrintf("  wait               Wait for all processes to exit\n");
    KPrintf("  cd <path>          Change working directory\n");
    KPrintf("  ps                 List running processes\n");
    KPrintf("  mem                Show memory usage\n");
    KPrintf("  ls [path]          List directory contents\n");
    KPrintf("  set grid <CxR>     Set process grid layout\n");
    KPrintf("  set scale <N>      Set compositor downscale\n");
    KPrintf("  set vfb <WxH>      Set VFB dimensions (or 'auto'/'full')\n");
    KPrintf("  set pos <X,Y>      Set next window position\n");
    KPrintf("  clear              Clear screen\n");
    KPrintf("  shutdown           Power off\n");
    KPrintf("  reboot             Reboot\n");
    KPrintf("  panic [msg]        Trigger test panic\n");
    KPrintf("  log                Dump kernel log\n");
    KPrintf("  notifications      Show system notification history\n");
    KPrintf("  modload <path>     Load a kernel module\n");
    KPrintf("  modunload <name>   Unload a kernel module\n");
    KPrintf("  modlist            List loaded modules\n");
    KPrintf("  volume [level|mute|unmute]  Master sound level, 0..100\n");
    KPrintf("  sched [policy]     Show/switch scheduler policy\n");
    KPrintf("  display [WxH]      Show/change display mode\n");
    KPrintf("  strace <pid|name|all> [off|klog]  Syscall tracing (klog: to the log ring)\n");
    KPrintf("  help               Show this help\n");
}

static void CmdPs()
{
    // Query scheduler for process info
    uint32_t ready = SchedulerReadyCount();
    KPrintf("Processes: %u in run queue\n", ready);

    // We don't have direct access to the process list from here,
    // but we can report the spawn count and ready count.
    KPrintf("Total spawned: %u\n", g_spawnCount);
}

static void CmdMem()
{
    uint64_t freePages = PmmGetFreePageCount();
    uint64_t totalPages = PmmGetTotalPageCount();
    uint64_t freeMB = (freePages * 4096) / (1024 * 1024);
    uint64_t totalMB = (totalPages * 4096) / (1024 * 1024);
    uint64_t usedMB = totalMB - freeMB;

    KPrintf("Memory: %lu MB used / %lu MB total (%lu MB free)\n",
            usedMB, totalMB, freeMB);
    KPrintf("Pages:  %lu used / %lu total\n",
            totalPages - freePages, totalPages);
}

static void CmdLs(int argc, const char* const* argv)
{
    const char* path = (argc >= 2) ? argv[1] : "/boot";

    Vnode* dir = VfsOpen(path, 0);
    if (!dir)
    {
        KPrintf("ls: cannot open '%s'\n", path);
        return;
    }

    KPrintf("%s:\n", path);

    DirEntry entry;
    uint32_t cookie = 0;
    while (VfsReaddir(dir, &entry, &cookie) == 1)
    {
        if (entry.isDir)
            KPrintf("  %s/\n", entry.name);
        else
            KPrintf("  %s  (%lu bytes)\n", entry.name, entry.size);
    }

    VfsClose(dir);
}

// ---------------------------------------------------------------------------
// Read a line from VFS file (for script execution)
// ---------------------------------------------------------------------------

static int ReadScriptLine(Vnode* vn, uint64_t* offset, char* buf, uint32_t maxLen)
{
    uint32_t i = 0;
    while (i < maxLen - 1)
    {
        char c;
        int ret = VfsRead(vn, &c, 1, offset);
        if (ret <= 0)
        {
            if (i == 0) return -1; // EOF with no data
            break;
        }
        if (c == '\n') break;
        if (c == '\r') continue;
        buf[i++] = c;
    }
    buf[i] = '\0';
    return static_cast<int>(i);
}

// ---------------------------------------------------------------------------
// Read a line from keyboard (for interactive mode)
// ---------------------------------------------------------------------------

static int ReadInteractiveLine(char* buf, uint32_t maxLen)
{
    uint32_t i = 0;

    while (i < maxLen - 1)
    {
        char c = KbdGetChar();

        // Enter
        if (c == '\n' || c == '\r')
        {
            TtyPutChar('\n');
            break;
        }

        // Backspace
        if (c == '\b' || c == 127)
        {
            if (i > 0)
            {
                do { --i; } while (i && (uint8_t(buf[i]) & 0xc0) == 0x80);
                // Erase character on screen: backspace, space, backspace
                TtyPutChar('\b');
                TtyPutChar(' ');
                TtyPutChar('\b');
            }
            continue;
        }

        // Printable ASCII and the UTF-8 bytes emitted by the layout.
        if (uint8_t(c) >= 32 && uint8_t(c) != 127)
        {
            buf[i++] = c;
            const auto byte=uint8_t(c);
            if (byte < 0x80) TtyPutChar(c);
            else if ((byte & 0xc0) != 0x80) TtyPutChar('?'); // emergency TTY uses an ASCII font
        }
    }

    buf[i] = '\0';
    return static_cast<int>(i);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

int ShellLaunchCommand(const char* command)
{
    ShellDispatchGuard dispatch;
    if (!command || StrLen(command) >= MAX_LINE) return -1;
    char line[MAX_LINE];
    StrCopy(line, command, sizeof(line));
    const char* argv[MAX_ARGS];
    int argc = ParseLine(line, argv, MAX_ARGS);
    if (argc < 2 || !StrEq(argv[0], "run")) return -1;
    return ExecCommand(argc, argv);
}

Process* ShellCreateDebugJob(int argc, const char* const* argv, const char* cwd,
    int envc, const char* const* env, uint32_t uid, const FdEntry* standardFds,uint64_t jobTag,uint8_t requiredImage)
{
    ShellDispatchGuard dispatch;
    if (argc<1 || argc>64 || envc<0 || envc>64 || argv[0][0]!='/' ||
        StrLen(argv[0])>=256 || StrLen(cwd)>=512 || cwd[0]!='/') return nullptr;
    VnodeStat stat;VfsPath root{};
    if(VfsPathRoot(&root))return nullptr;
    const int cwdError=VfsStatAt(root,root,cwd,&stat);VfsPathRelease(root);
    if(cwdError || !stat.isDir)return nullptr;
    char paths[5][256]{};char extra[4][256]{};
    const char* effective[80];int count=argc;
    for (int i=0;i<argc;++i) effective[i]=argv[i];
    StrCopy(paths[0],argv[0],sizeof(paths[0]));
    int depth=0;
    for (;depth<4;++depth) {
        char interpreter[256],argument[256];
        if (!PeekShebang(paths[depth],interpreter,sizeof(interpreter),argument,sizeof(argument))) break;
        if (!ResolveBinaryPath(interpreter,paths[depth+1],sizeof(paths[0]))) return nullptr;
        StrCopy(extra[depth],argument,sizeof(extra[0]));
        const int added=extra[depth][0]?2:1;
        if (count+added>80) return nullptr;
        for (int i=count-1;i>=1;--i) effective[i+added]=effective[i];
        effective[0]=paths[depth+1];
        if (added==2) effective[1]=extra[depth];
        effective[added]=paths[depth];count+=added;
    }
    char user[32],login[32];
    LaunchIdentityEnvironment(user,false,uid);LaunchIdentityEnvironment(login,true,uid);
    const char* launchEnv[192];int n=0;
    const auto* defaults=ShellGetDefaultEnvp();
    for (int i=0;defaults[i];++i) {
        if (n>=127) return nullptr;
        const char* value=ShellLaunchEnvironmentEntry(defaults[i], uid);
        if (StrEq(value,"USER=root")) value=user;
        if (StrEq(value,"LOGNAME=root")) value=login;
        if (StrEq(value,"XCURSOR_SIZE=24")) value=ShellCursorSizeEnv();
        bool replaced=false;
        for (int j=0;j<envc;++j) {
            uint32_t k=0;
            while (env[j][k] && env[j][k]!='=' && value[k]==env[j][k]) ++k;
            if (env[j][k]=='=' && value[k]=='=') {replaced=true;break;}
        }
        if (!replaced) launchEnv[n++]=value;
    }
    for (int i=0;i<envc;++i) launchEnv[n++]=env[i];
    if (BrookSteamLaunchPath(argv[0])) {
        Ia32EntryRequest("steam launch");
        n = DropBrookSteamSystemBus(launchEnv, n);
    }
    ExecutableImage image{};Vnode* vnode=nullptr;char executable[256];
    int result=VfsOpenExecutable(paths[depth],&vnode,executable,sizeof(executable));
    if (!result) result=ReadExecutableImage(vnode,&image);
    if (vnode) VfsClose(vnode);
    if (result) return nullptr;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    const auto pairedImage=DebugBridgeV3CheckPairedHelperImage(executable,image);
    if(requiredImage && uint8_t(pairedImage)!=requiredImage) {
        FreeExecutableImage(&image);return nullptr;
    }
#else
    (void)requiredImage;
#endif
    Process* proc=ProcessCreateDebugExecutable(image,count,effective,n,launchEnv,standardFds,
                                         uid,LaunchPrimaryGroup(uid),jobTag);
    FreeExecutableImage(&image);
    if (!proc) return nullptr;
#if defined(BROOK_RTX_PAIRING_RUNTIME)
    proc->debugPairedHelperImage=uint8_t(pairedImage);
#endif
    StrCopy(proc->exePath,executable,sizeof(proc->exePath));
    const char* base=argv[0];for (const char* p=base;*p;++p) if (*p=='/') base=p+1;
    StrCopy(proc->name,base,sizeof(proc->name));
    FlightRecorderNameTask(proc);
    if(ProcessFsSetInitialCwd(proc,cwd)) { ProcessDiscardUnpublished(proc);return nullptr; }
    return proc;
}

static int ExecScript(const char* path, BootScriptOrigin boot, bool checkedDesktopBoot = false)
{
    ShellDispatchGuard dispatch;
    Vnode* vn = VfsOpen(path, 0);
    if (!vn)
    {
        SerialPrintf("SHELL: script '%s' not found\n", path);
        return -1;
    }

    KPrintf("Executing %s\n", path);
    SerialPrintf("SHELL: executing script '%s'\n", path);
    const bool previousScriptMode = g_scriptMode;
    g_scriptMode = true;
    int result = 0;

    char line[MAX_LINE];
    uint64_t offset = 0;
    [[maybe_unused]] uint32_t lineNum = 0;

    while (ReadScriptLine(vn, &offset, line, MAX_LINE) >= 0)
    {
        ++lineNum;

        // Skip empty lines and comments
        const char* p = line;
        while (IsWhitespace(*p)) ++p;
        if (*p == '\0' || *p == '#') continue;

        DbgPrintf("SHELL: [%u] %s\n", lineNum, line);

        const char* argv[MAX_ARGS];
        int argc = ParseLine(line, argv, MAX_ARGS);
        if (argc > 0)
        {
            const int status = ExecCommand(argc, argv, boot);
            if (status >= 0) continue;
            const bool driver = argc >= 2 && StrEq(argv[0], "modload");
            const bool policy = argc >= 2 && StrEq(argv[0], "sched") &&
                !StrEq(argv[1], "yield-fast") && !StrEq(argv[1], "wake-idle") && !StrEq(argv[1], "yield-native");
            if ((checkedDesktopBoot || StrEq(path, "/boot/INIT.RC")) && (driver || policy)) {
                if (argc == 3 && StrEq(argv[2], "--optional")) continue;
                BootModuleRequiredFailure(driver ? "driver module" : "scheduler policy", argv[1]);
            }
            result = -1;
        }
    }

    VfsClose(vn);
    g_scriptMode = previousScriptMode;

    SerialPrintf("SHELL: script '%s' finished\n", path);
    return result;
}

int ShellExecScript(const char* path)
{
    return ExecScript(path, BootScriptOrigin::None);
}

int ShellExecBootInit()
{
    return ExecScript("/boot/INIT.RC", BootScriptOrigin::System);
}

int ShellExecGuardedDesktop()
{
    return ExecScript("/boot/INIT.RC", BootScriptOrigin::GuardedDesktop);
}

#if defined(BROOK_GENERIC_INSTALL)
int ShellExecCheckedDesktop()
{
    if (!GenericDesktopReady()) return -1;
    VnodeStat directory{}, script{};
    if (VfsLstatPath(GenericInstalledBootDir, &directory) || !directory.isDir || directory.isSymlink ||
        VfsLstatPath(GenericInstalledInitPath, &script) || script.isDir || script.isSymlink ||
        (script.mode & 0170000) != 0100000)
        return -1;
    return ExecScript(GenericInstalledInitPath, BootScriptOrigin::None, true);
}
#endif

int ShellExecString(const char* script)
{
    ShellDispatchGuard dispatch;
    if (!script || !script[0]) return -1;

    SerialPrintf("SHELL: executing inline script\n");
    const bool previousScriptMode = g_scriptMode;
    g_scriptMode = true;
    int result = 0;

    char line[MAX_LINE];
    [[maybe_unused]] uint32_t lineNum = 0;
    const char* src = script;

    while (*src)
    {
        // Copy one line
        uint32_t li = 0;
        while (*src && *src != '\n' && li < MAX_LINE - 1)
            line[li++] = *src++;
        line[li] = '\0';
        if (*src == '\n') ++src;
        ++lineNum;

        // Skip empty lines and comments
        const char* p = line;
        while (IsWhitespace(*p)) ++p;
        if (*p == '\0' || *p == '#') continue;

        DbgPrintf("SHELL: [inline:%u] %s\n", lineNum, line);

        const char* argv[MAX_ARGS];
        int argc = ParseLine(line, argv, MAX_ARGS);
        if (argc > 0)
        {
            if (ExecCommand(argc, argv) < 0) result = -1;
        }
    }

    g_scriptMode = previousScriptMode;
    SerialPrintf("SHELL: inline script finished\n");
    return result;
}

[[noreturn]] void ShellInteractive()
{
    KPrintf("\nBrook OS shell — type 'help' for commands\n");

    char line[MAX_LINE];

    for (;;)
    {
        // Print prompt
        TtyPrintf("brook> ");

        int len = ReadInteractiveLine(line, MAX_LINE);
        if (len <= 0) continue;

        ShellDispatchGuard dispatch;
        const char* argv[MAX_ARGS];
        int argc = ParseLine(line, argv, MAX_ARGS);
        if (argc > 0)
        {
            ExecCommand(argc, argv);
        }
    }
}

} // namespace brook
