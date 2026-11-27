#define _GNU_SOURCE
// Minimal Vulkan logging layer (diagnostic only): logs instance-level queries an app makes
// (GetInstanceProcAddr names, physical devices, presentation support, surfaces) to
// $BROOK_VKTRACE_DIR/vktrace-<pid>.log. Pass-through for everything else.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <stdarg.h>
#include <pthread.h>
#include <dlfcn.h>
#include <link.h>
#include <elf.h>
#include <sys/mman.h>
__asm__(".symver dlsym,dlsym@GLIBC_2.2.5");
__asm__(".symver dlopen,dlopen@GLIBC_2.2.5");
__asm__(".symver pthread_create,pthread_create@GLIBC_2.2.5");
__asm__(".symver pthread_detach,pthread_detach@GLIBC_2.2.5");
__asm__(".symver dl_iterate_phdr,dl_iterate_phdr@GLIBC_2.2.5");
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
typedef VkBool32 (VKAPI_PTR *PFN_vkGetPhysicalDeviceXlibPresentationSupportKHR)(VkPhysicalDevice, uint32_t, void*, unsigned long);
typedef VkBool32 (VKAPI_PTR *PFN_vkGetPhysicalDeviceWaylandPresentationSupportKHR)(VkPhysicalDevice, uint32_t, void*);
typedef struct { VkStructureType sType; const void* pNext; VkFlags flags; void* dpy; unsigned long window; } VkXlibSurfaceCreateInfoKHR;
typedef struct { VkStructureType sType; const void* pNext; VkFlags flags; void* display; void* surface; } VkWaylandSurfaceCreateInfoKHR;
typedef VkResult (VKAPI_PTR *PFN_vkCreateXlibSurfaceKHR)(VkInstance, const VkXlibSurfaceCreateInfoKHR*, const VkAllocationCallbacks*, VkSurfaceKHR*);
typedef VkResult (VKAPI_PTR *PFN_vkCreateWaylandSurfaceKHR)(VkInstance, const VkWaylandSurfaceCreateInfoKHR*, const VkAllocationCallbacks*, VkSurfaceKHR*);

#define EXPORT __attribute__((visibility("default")))

static FILE* g_log;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static void L(const char* fmt, ...) {
    pthread_mutex_lock(&g_mu);
    if (!g_log) {
        char p[512]; const char* d = getenv("BROOK_VKTRACE_DIR");
        snprintf(p, sizeof p, "%s/vktrace-%d.log", d ? d : "/tmp", (int)getpid());
        g_log = fopen(p, "a");
        if (!g_log) g_log = stderr;
    }
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
    pthread_mutex_unlock(&g_mu);
}

static PFN_vkGetInstanceProcAddr g_next_gipa;
static PFN_vkGetDeviceProcAddr g_next_gdpa;
static VkInstance g_inst;
#define NEXT(name) ((PFN_##name)g_next_gipa(g_inst, #name))


// In-process SDL probe (the app's own SDL, inside its container): what the app's display
// enumeration sees when it creates its Vulkan instance.
typedef struct { uint32_t format; int w, h, refresh_rate; void* driverdata; } SdlMode;
typedef struct { int x, y, w, h; } SdlRect;
static void SdlProbe(void) {
    void* self = dlopen(NULL, RTLD_NOW);
    typedef uint32_t (*F_u_u)(uint32_t); typedef const char* (*F_s_v)(void); typedef int (*F_i_v)(void);
    typedef int (*F_i_i)(int); typedef int (*F_i_im)(int, SdlMode*); typedef int (*F_i_ir)(int, SdlRect*); typedef const char* (*F_s_i)(int);
    #define S(name, type) type name = (type)dlsym(RTLD_DEFAULT, #name); if (!name && self) name = (type)dlsym(self, #name)
    S(SDL_WasInit, F_u_u); S(SDL_GetError, F_s_v);
    S(SDL_GetCurrentVideoDriver, F_s_v); S(SDL_GetNumVideoDisplays, F_i_v);
    S(SDL_GetNumDisplayModes, F_i_i); S(SDL_GetDesktopDisplayMode, F_i_im);
    S(SDL_GetDisplayBounds, F_i_ir); S(SDL_GetDisplayName, F_s_i);
    S(SDL_GetNumVideoDrivers, F_i_v); S(SDL_GetVideoDriver, F_s_i);
    #undef S
    L("env DISPLAY=%s WAYLAND_DISPLAY=%s XDG_RUNTIME_DIR=%s SDL_VIDEODRIVER=%s MESA_VK_WSI_DEBUG=%s", getenv("DISPLAY") ? getenv("DISPLAY") : "-",
      getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "-", getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : "-",
      getenv("SDL_VIDEODRIVER") ? getenv("SDL_VIDEODRIVER") : "-", getenv("MESA_VK_WSI_DEBUG") ? getenv("MESA_VK_WSI_DEBUG") : "-");
    L("access /tmp/.X11-unix/X0=%d xrandr=%s x11=%s xcursor=%s xi=%s", access("/tmp/.X11-unix/X0", F_OK),
      dlopen("libXrandr.so.2", RTLD_NOW | RTLD_NOLOAD) ? "loaded" : (dlopen("libXrandr.so.2", RTLD_LAZY) ? "loadable" : "MISSING"),
      dlopen("libX11.so.6", RTLD_LAZY) ? "ok" : "MISSING", dlopen("libXcursor.so.1", RTLD_LAZY) ? "ok" : "MISSING", dlopen("libXi.so.6", RTLD_LAZY) ? "ok" : "MISSING");
    if (!SDL_WasInit) { L("SDL: symbols not found"); return; }
    L("SDL WasInit(video)=0x%x driver=%s err=%s", SDL_WasInit(0x20), SDL_GetCurrentVideoDriver ? (SDL_GetCurrentVideoDriver() ? SDL_GetCurrentVideoDriver() : "(null)") : "?",
      SDL_GetError ? SDL_GetError() : "?");
    if (SDL_GetNumVideoDrivers && SDL_GetVideoDriver) for (int i = 0; i < SDL_GetNumVideoDrivers(); ++i) L("  video driver %d %s", i, SDL_GetVideoDriver(i));
    if (!SDL_GetNumVideoDisplays) return;
    int n = SDL_GetNumVideoDisplays(); L("SDL displays=%d err=%s", n, SDL_GetError ? SDL_GetError() : "?");
    for (int d = 0; d < n && d < 8; ++d) {
        SdlMode m = {0}; SdlRect r = {0};
        int rc = SDL_GetDesktopDisplayMode ? SDL_GetDesktopDisplayMode(d, &m) : -9; if (SDL_GetDisplayBounds) SDL_GetDisplayBounds(d, &r);
        L("  display %d name=%s desktop rc=%d %dx%d@%d fmt=0x%x bounds %d,%d %dx%d modes=%d", d, SDL_GetDisplayName ? SDL_GetDisplayName(d) : "?", rc, m.w, m.h, m.refresh_rate,
          m.format, r.x, r.y, r.w, r.h, SDL_GetNumDisplayModes ? SDL_GetNumDisplayModes(d) : -9);
    }
}

// GOT hooks on the main executable's SDL imports: log the app's own SDL calls with results and
// the same-thread SDL_GetError (the error string is thread-local).
typedef const char* (*F_err)(void);
static F_err g_sdl_err;
static const char* SErr(void) { if (!g_sdl_err) g_sdl_err = (F_err)dlsym(RTLD_DEFAULT, "SDL_GetError"); const char* e = g_sdl_err ? g_sdl_err() : ""; return e ? e : ""; }
static int (*o_Init)(uint32_t); static int (*o_InitSub)(uint32_t); static int (*o_VideoInit)(const char*);
static int (*o_NumDisp)(void); static int (*o_NumModes)(int); static int (*o_Desk)(int, SdlMode*); static int (*o_Mode)(int, int, SdlMode*);
static int (*o_Bounds)(int, SdlRect*); static int (*o_SetHint)(const char*, const char*); static const char* (*o_DispName)(int);
static void (*o_QuitSub)(uint32_t); static void* (*o_CreateWindow)(const char*, int, int, int, int, uint32_t);
static int h_Init(uint32_t f) { int r = o_Init(f); L("SDLHOOK SDL_Init(0x%x) -> %d err=%s", f, r, SErr()); return r; }
static int h_InitSub(uint32_t f) { int r = o_InitSub(f); L("SDLHOOK SDL_InitSubSystem(0x%x) -> %d err=%s", f, r, SErr()); return r; }
static int h_VideoInit(const char* d) { int r = o_VideoInit(d); L("SDLHOOK SDL_VideoInit(%s) -> %d err=%s", d ? d : "NULL", r, SErr()); return r; }
static int h_NumDisp(void) { int r = o_NumDisp(); static int n; if (n++ < 20) L("SDLHOOK SDL_GetNumVideoDisplays() -> %d err=%s", r, SErr()); return r; }
static int h_NumModes(int d) { int r = o_NumModes(d); static int n; if (n++ < 20) L("SDLHOOK SDL_GetNumDisplayModes(%d) -> %d err=%s", d, r, SErr()); return r; }
static int h_Desk(int d, SdlMode* m) { int r = o_Desk(d, m); static int n; if (n++ < 20) L("SDLHOOK SDL_GetDesktopDisplayMode(%d) -> %d %dx%d@%d err=%s", d, r, m ? m->w : 0, m ? m->h : 0, m ? m->refresh_rate : 0, SErr()); return r; }
static int h_Mode(int d, int i, SdlMode* m) { int r = o_Mode(d, i, m); static int n; if (n++ < 10) L("SDLHOOK SDL_GetDisplayMode(%d,%d) -> %d %dx%d@%d", d, i, r, m ? m->w : 0, m ? m->h : 0, m ? m->refresh_rate : 0); return r; }
static int h_Bounds(int d, SdlRect* b) { int r = o_Bounds(d, b); static int n; if (n++ < 20) L("SDLHOOK SDL_GetDisplayBounds(%d) -> %d %d,%d %dx%d", d, r, b ? b->x : 0, b ? b->y : 0, b ? b->w : 0, b ? b->h : 0); return r; }
static int h_SetHint(const char* k, const char* v) { int r = o_SetHint(k, v); L("SDLHOOK SDL_SetHint(%s,%s) -> %d", k ? k : "NULL", v ? v : "NULL", r); return r; }
static const char* h_DispName(int d) { const char* r = o_DispName(d); L("SDLHOOK SDL_GetDisplayName(%d) -> %s", d, r ? r : "NULL"); return r; }
static void h_QuitSub(uint32_t f) { L("SDLHOOK SDL_QuitSubSystem(0x%x)", f); o_QuitSub(f); }
static void* h_CreateWindow(const char* t, int x, int y, int w, int h, uint32_t fl) { void* r = o_CreateWindow(t, x, y, w, h, fl); L("SDLHOOK SDL_CreateWindow(%s,%d,%d,%dx%d,0x%x) -> %p err=%s", t ? t : "NULL", x, y, w, h, fl, r, SErr()); return r; }
struct HookDef { const char* name; void* hook; void** orig; };
static struct HookDef g_hooks[] = {
    {"SDL_Init", (void*)h_Init, (void**)&o_Init}, {"SDL_InitSubSystem", (void*)h_InitSub, (void**)&o_InitSub},
    {"SDL_VideoInit", (void*)h_VideoInit, (void**)&o_VideoInit}, {"SDL_GetNumVideoDisplays", (void*)h_NumDisp, (void**)&o_NumDisp},
    {"SDL_GetNumDisplayModes", (void*)h_NumModes, (void**)&o_NumModes}, {"SDL_GetDesktopDisplayMode", (void*)h_Desk, (void**)&o_Desk},
    {"SDL_GetDisplayMode", (void*)h_Mode, (void**)&o_Mode}, {"SDL_GetDisplayBounds", (void*)h_Bounds, (void**)&o_Bounds},
    {"SDL_SetHint", (void*)h_SetHint, (void**)&o_SetHint}, {"SDL_GetDisplayName", (void*)h_DispName, (void**)&o_DispName},
    {"SDL_QuitSubSystem", (void*)h_QuitSub, (void**)&o_QuitSub}, {"SDL_CreateWindow", (void*)h_CreateWindow, (void**)&o_CreateWindow},
};
static int HookMain(struct dl_phdr_info* info, size_t size, void* data) {
    (void)size; int* done = (int*)data; if (*done) return 1; *done = 1;   // first object = the executable
    const ElfW(Dyn)* dyn = NULL;
    for (int i = 0; i < info->dlpi_phnum; ++i) if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) dyn = (const ElfW(Dyn)*)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
    if (!dyn) { L("SDLHOOK: no PT_DYNAMIC"); return 1; }
    uintptr_t base = info->dlpi_addr, symtab = 0, strtab = 0, jmprel = 0, rela = 0; size_t pltsz = 0, relasz = 0;
    for (const ElfW(Dyn)* d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) { case DT_SYMTAB: symtab = d->d_un.d_ptr; break; case DT_STRTAB: strtab = d->d_un.d_ptr; break;
            case DT_JMPREL: jmprel = d->d_un.d_ptr; break; case DT_PLTRELSZ: pltsz = d->d_un.d_val; break;
            case DT_RELA: rela = d->d_un.d_ptr; break; case DT_RELASZ: relasz = d->d_un.d_val; break; }
    }
    #define FIX(x) do { if (x && x < base) x += base; } while (0)
    FIX(symtab); FIX(strtab); FIX(jmprel); FIX(rela);
    int patched = 0;
    for (int pass = 0; pass < 2; ++pass) {
        const ElfW(Rela)* r = (const ElfW(Rela)*)(pass ? rela : jmprel); size_t n = (pass ? relasz : pltsz) / sizeof(ElfW(Rela));
        for (size_t i = 0; r && i < n; ++i) {
            unsigned type = ELF64_R_TYPE(r[i].r_info), si = ELF64_R_SYM(r[i].r_info);
            if (!si || (type != R_X86_64_JUMP_SLOT && type != R_X86_64_GLOB_DAT)) continue;
            const char* nm = (const char*)strtab + ((const ElfW(Sym)*)symtab)[si].st_name;
            for (size_t k = 0; k < sizeof g_hooks / sizeof g_hooks[0]; ++k) {
                if (strcmp(nm, g_hooks[k].name)) continue;
                void** slot = (void**)(base + r[i].r_offset);
                uintptr_t pg = (uintptr_t)slot & ~(uintptr_t)4095;
                mprotect((void*)pg, 8192, PROT_READ | PROT_WRITE);
                if (*slot != g_hooks[k].hook) { if (!*g_hooks[k].orig) *g_hooks[k].orig = *slot; *slot = g_hooks[k].hook; ++patched; }
            }
        }
    }
    // A lazy-bound JUMP_SLOT holds the PLT stub, not the function: resolve originals by name.
    for (size_t k = 0; k < sizeof g_hooks / sizeof g_hooks[0]; ++k) { void* real = dlsym(RTLD_DEFAULT, g_hooks[k].name); if (real) *g_hooks[k].orig = real; }
    L("SDLHOOK: patched %d GOT slots in %s", patched, info->dlpi_name && *info->dlpi_name ? info->dlpi_name : "(main)");
    return 1;
}
static void InstallSdlHooks(void) { static int once; if (once) return; once = 1; int done = 0; dl_iterate_phdr(HookMain, &done); }

// Follow SDL's video state after instance creation (BG3 creates its instance before SDL video).
static void* SdlWatch(void* arg) {
    (void)arg;
    typedef uint32_t (*F_u_u)(uint32_t); typedef const char* (*F_s_v)(void); typedef int (*F_i_v)(void);
    uint32_t last_init = 0xffffffff; int last_n = -100; char last_err[160] = "";
    for (int i = 0; i < 400; ++i) {   // 20 s
        F_u_u was = (F_u_u)dlsym(RTLD_DEFAULT, "SDL_WasInit"); F_s_v err = (F_s_v)dlsym(RTLD_DEFAULT, "SDL_GetError");
        F_i_v num = (F_i_v)dlsym(RTLD_DEFAULT, "SDL_GetNumVideoDisplays"); F_s_v drv = (F_s_v)dlsym(RTLD_DEFAULT, "SDL_GetCurrentVideoDriver");
        if (was) {
            uint32_t w = was(0xffffffffu); int n = (w & 0x20) && num ? num() : -1; const char* e = err ? err() : "";
            if (w != last_init || n != last_n || strncmp(e ? e : "", last_err, sizeof last_err - 1)) {
                L("watch t=%dms SDL WasInit=0x%x video_driver=%s displays=%d err=%s", i * 50, w, drv && drv() ? drv() : "(null)", n, e ? e : "");
                last_init = w; last_n = n; snprintf(last_err, sizeof last_err, "%s", e ? e : "");
            }
        }
        usleep(50000);
    }
    return NULL;
}
// Driver diagnostics: Mesa reports vk_error() sites (file:line) to debug-utils messengers, so a
// messenger registered right after instance creation names the source of an error result.
static VkBool32 VKAPI_PTR DebugMessage(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                      const VkDebugUtilsMessengerCallbackDataEXT* d, void* user) {
    (void)user; static int n;
    if (n++ < 400) L("DEBUG sev=0x%x type=0x%x id=%s: %s", sev, type, d && d->pMessageIdName ? d->pMessageIdName : "-",
                     d && d->pMessage ? d->pMessage : "-");
    return VK_FALSE;
}
static void InstallMessenger(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, const VkInstanceCreateInfo* ci) {
    int has = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) if (!strcmp(ci->ppEnabledExtensionNames[i], "VK_EXT_debug_utils")) has = 1;
    if (!has || getenv("BROOK_VKTRACE_NODEBUG")) { L("debug messenger: not installed (VK_EXT_debug_utils %s)", has ? "enabled" : "not enabled"); return; }
    PFN_vkCreateDebugUtilsMessengerEXT create = (PFN_vkCreateDebugUtilsMessengerEXT)gipa(inst, "vkCreateDebugUtilsMessengerEXT");
    if (!create) { L("debug messenger: no entry point"); return; }
    VkDebugUtilsMessengerCreateInfoEXT info = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    info.pfnUserCallback = DebugMessage;
    VkDebugUtilsMessengerEXT m; VkResult r = create(inst, &info, NULL, &m);
    L("debug messenger: create -> %d", r);
}
static VkResult VKAPI_CALL t_CreateInstance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks* a, VkInstance* out) {
    VkLayerInstanceCreateInfo* li = (VkLayerInstanceCreateInfo*)ci->pNext;
    while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
        li = (VkLayerInstanceCreateInfo*)li->pNext;
    if (!li) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    li->u.pLayerInfo = li->u.pLayerInfo->pNext;
    PFN_vkCreateInstance create = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    const VkApplicationInfo* ai = ci->pApplicationInfo;
    L("vkCreateInstance app=%s engine=%s api=0x%x layers=%u exts=%u allocator=%p", ai && ai->pApplicationName ? ai->pApplicationName : "-",
      ai && ai->pEngineName ? ai->pEngineName : "-", ai ? ai->apiVersion : 0, ci->enabledLayerCount, ci->enabledExtensionCount, (const void*)a);
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) L("  ext %s", ci->ppEnabledExtensionNames[i]);
    SdlProbe();
    const char* only = getenv("BROOK_VKTRACE_APP");   // hooks/video init only for this application name
    const int target = !only || (ai && ai->pApplicationName && strstr(ai->pApplicationName, only));
    if (target && getenv("BROOK_VKTRACE_SDLHOOK")) InstallSdlHooks();
    if (target && getenv("BROOK_VKTRACE_SDLVIDEO")) {   // try the app's missing video init ourselves, on its thread
        typedef int (*F_i_u)(uint32_t); typedef uint32_t (*F_u_u)(uint32_t); typedef int (*F_i_v)(void); typedef const char* (*F_s_v)(void);
        F_i_u isub = (F_i_u)dlsym(RTLD_DEFAULT, "SDL_InitSubSystem"); F_u_u was = (F_u_u)dlsym(RTLD_DEFAULT, "SDL_WasInit");
        F_i_v num = (F_i_v)dlsym(RTLD_DEFAULT, "SDL_GetNumVideoDisplays"); F_s_v drv = (F_s_v)dlsym(RTLD_DEFAULT, "SDL_GetCurrentVideoDriver");
        if (isub && was && !(was(0x20) & 0x20)) {
            int r = isub(0x20);
            L("SDLVIDEO SDL_InitSubSystem(VIDEO) -> %d err=%s driver=%s displays=%d", r, SErr(), drv && drv() ? drv() : "(null)", num ? num() : -9);
        }
    }
    { static int started; if (!started) { started = 1; pthread_t t; if (!pthread_create(&t, NULL, SdlWatch, NULL)) pthread_detach(t); } }
    VkResult r = create(ci, a, out);
    L("vkCreateInstance -> %d", r);
    if (r == VK_SUCCESS) { g_next_gipa = gipa; g_inst = *out; if (target) InstallMessenger(gipa, *out, ci); }
    return r;
}
static VkResult VKAPI_CALL t_EnumeratePhysicalDevices(VkInstance i, uint32_t* n, VkPhysicalDevice* d) {
    VkResult r = NEXT(vkEnumeratePhysicalDevices)(i, n, d);
    L("vkEnumeratePhysicalDevices(%s) -> %d count %u", d ? "list" : "count", r, n ? *n : 0);
    return r;
}
static void VKAPI_CALL t_GetPhysicalDeviceProperties(VkPhysicalDevice p, VkPhysicalDeviceProperties* pr) {
    NEXT(vkGetPhysicalDeviceProperties)(p, pr);
    static int n; if (n++ < 6) L("vkGetPhysicalDeviceProperties %p name=%s type=%d api=0x%x", (void*)p, pr->deviceName, pr->deviceType, pr->apiVersion);
}
static void VKAPI_CALL t_GetPhysicalDeviceProperties2(VkPhysicalDevice p, VkPhysicalDeviceProperties2* pr) {
    NEXT(vkGetPhysicalDeviceProperties2)(p, pr);
    static int n; if (n++ < 6) L("vkGetPhysicalDeviceProperties2 %p name=%s", (void*)p, pr->properties.deviceName);
}
static VkBool32 VKAPI_CALL t_XlibPres(VkPhysicalDevice p, uint32_t q, void* dpy, unsigned long v) {
    VkBool32 r = NEXT(vkGetPhysicalDeviceXlibPresentationSupportKHR)(p, q, dpy, v);
    L("vkGetPhysicalDeviceXlibPresentationSupportKHR q=%u visual=0x%lx -> %u", q, (unsigned long)v, r);
    return r;
}
static VkBool32 VKAPI_CALL t_WlPres(VkPhysicalDevice p, uint32_t q, void* dpy) {
    VkBool32 r = NEXT(vkGetPhysicalDeviceWaylandPresentationSupportKHR)(p, q, dpy);
    L("vkGetPhysicalDeviceWaylandPresentationSupportKHR q=%u -> %u", q, r);
    return r;
}
static VkResult VKAPI_CALL t_CreateXlib(VkInstance i, const VkXlibSurfaceCreateInfoKHR* ci, const VkAllocationCallbacks* a, VkSurfaceKHR* s) {
    VkResult r = NEXT(vkCreateXlibSurfaceKHR)(i, ci, a, s);
    L("vkCreateXlibSurfaceKHR window=0x%lx -> %d", (unsigned long)ci->window, r);
    return r;
}
static VkResult VKAPI_CALL t_CreateWl(VkInstance i, const VkWaylandSurfaceCreateInfoKHR* ci, const VkAllocationCallbacks* a, VkSurfaceKHR* s) {
    VkResult r = NEXT(vkCreateWaylandSurfaceKHR)(i, ci, a, s);
    L("vkCreateWaylandSurfaceKHR -> %d", r);
    return r;
}
static VkResult VKAPI_CALL t_SurfSupport(VkPhysicalDevice p, uint32_t q, VkSurfaceKHR s, VkBool32* b) {
    VkResult r = NEXT(vkGetPhysicalDeviceSurfaceSupportKHR)(p, q, s, b);
    L("vkGetPhysicalDeviceSurfaceSupportKHR q=%u -> %d supported %u", q, r, b ? *b : 0);
    return r;
}
static VkResult VKAPI_CALL t_PresentRects(VkPhysicalDevice p, VkSurfaceKHR s, uint32_t* n, VkRect2D* rc) {
    VkResult r = NEXT(vkGetPhysicalDevicePresentRectanglesKHR)(p, s, n, rc);
    L("vkGetPhysicalDevicePresentRectanglesKHR -> %d count %u", r, n ? *n : 0);
    if (rc && n) for (uint32_t i = 0; i < *n && i < 8; ++i) L("  rect %d,%d %ux%u", rc[i].offset.x, rc[i].offset.y, rc[i].extent.width, rc[i].extent.height);
    return r;
}
static VkResult VKAPI_CALL t_SurfCaps(VkPhysicalDevice p, VkSurfaceKHR s, VkSurfaceCapabilitiesKHR* c) {
    VkResult r = NEXT(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)(p, s, c);
    L("vkGetPhysicalDeviceSurfaceCapabilitiesKHR -> %d cur %ux%u min %u max %u", r, c->currentExtent.width, c->currentExtent.height, c->minImageCount, c->maxImageCount);
    return r;
}
static VkResult VKAPI_CALL t_DevGroupPresent(VkPhysicalDevice p, VkSurfaceKHR s, uint32_t* n, VkRect2D* rc) { return t_PresentRects(p, s, n, rc); }
// Memory placement: the device's memory types/heaps at vkCreateDevice, and per-type totals of the
// app's vkAllocateMemory (first 40 allocations, then a summary every 256).
static PFN_vkAllocateMemory g_next_alloc; static VkPhysicalDeviceMemoryProperties g_mem;
static uint64_t g_type_bytes[VK_MAX_MEMORY_TYPES], g_type_count[VK_MAX_MEMORY_TYPES]; static uint64_t g_allocs;
static VkResult VKAPI_CALL t_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks* a, VkDeviceMemory* m) {
    VkResult r = g_next_alloc(d, ai, a, m);
    pthread_mutex_lock(&g_mu);
    const uint32_t t = ai->memoryTypeIndex < VK_MAX_MEMORY_TYPES ? ai->memoryTypeIndex : 0;
    if (r == VK_SUCCESS) { g_type_bytes[t] += ai->allocationSize; g_type_count[t]++; }
    const uint64_t n = ++g_allocs;
    pthread_mutex_unlock(&g_mu);
    if (n <= 40 || r != VK_SUCCESS) L("vkAllocateMemory type=%u flags=0x%x size=%llu -> %d", t, g_mem.memoryTypes[t].propertyFlags, (unsigned long long)ai->allocationSize, r);
    if (n % 256 == 0) for (uint32_t i = 0; i < g_mem.memoryTypeCount; ++i) if (g_type_count[i])
        L("ALLOC-SUMMARY after %llu: type %u flags=0x%x heap %u: %llu allocs, %llu MiB", (unsigned long long)n, i, g_mem.memoryTypes[i].propertyFlags,
          g_mem.memoryTypes[i].heapIndex, (unsigned long long)g_type_count[i], (unsigned long long)(g_type_bytes[i] >> 20));
    return r;
}
static VkResult VKAPI_CALL t_CreateDevice(VkPhysicalDevice p, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks* a, VkDevice* d) {
    VkLayerDeviceCreateInfo* li = (VkLayerDeviceCreateInfo*)ci->pNext;
    while (li && !(li->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && li->function == VK_LAYER_LINK_INFO))
        li = (VkLayerDeviceCreateInfo*)li->pNext;
    if (!li) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr gipa = li->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    g_next_gdpa = li->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    li->u.pLayerInfo = li->u.pLayerInfo->pNext;
    PFN_vkCreateDevice create = (PFN_vkCreateDevice)gipa(g_inst, "vkCreateDevice");
    for (uint32_t i = 0; i < ci->enabledExtensionCount; ++i) L("  dev ext %s", ci->ppEnabledExtensionNames[i]);
    L("vkCreateDevice allocator=%p", (const void*)a);
    VkResult r = create(p, ci, a, d);
    L("vkCreateDevice -> %d", r);
    if (r == VK_SUCCESS) {
        NEXT(vkGetPhysicalDeviceMemoryProperties)(p, &g_mem);
        for (uint32_t i = 0; i < g_mem.memoryHeapCount; ++i) L("  heap %u size %llu MiB flags 0x%x", i, (unsigned long long)(g_mem.memoryHeaps[i].size >> 20), g_mem.memoryHeaps[i].flags);
        for (uint32_t i = 0; i < g_mem.memoryTypeCount; ++i) L("  type %u heap %u flags 0x%x", i, g_mem.memoryTypes[i].heapIndex, g_mem.memoryTypes[i].propertyFlags);
        g_next_alloc = (PFN_vkAllocateMemory)g_next_gdpa(*d, "vkAllocateMemory");
    }
    return r;
}

static PFN_vkVoidFunction Intercept(const char* n) {
#define I(name, fn) if (!strcmp(n, #name)) return (PFN_vkVoidFunction)fn;
    I(vkCreateInstance, t_CreateInstance) I(vkEnumeratePhysicalDevices, t_EnumeratePhysicalDevices)
    I(vkGetPhysicalDeviceProperties, t_GetPhysicalDeviceProperties) I(vkGetPhysicalDeviceProperties2, t_GetPhysicalDeviceProperties2)
    I(vkGetPhysicalDeviceXlibPresentationSupportKHR, t_XlibPres) I(vkGetPhysicalDeviceWaylandPresentationSupportKHR, t_WlPres)
    I(vkCreateXlibSurfaceKHR, t_CreateXlib) I(vkCreateWaylandSurfaceKHR, t_CreateWl)
    I(vkGetPhysicalDeviceSurfaceSupportKHR, t_SurfSupport) I(vkGetPhysicalDevicePresentRectanglesKHR, t_PresentRects)
    I(vkGetPhysicalDeviceSurfaceCapabilitiesKHR, t_SurfCaps) I(vkCreateDevice, t_CreateDevice)
    (void)t_DevGroupPresent;
#undef I
    return NULL;
}
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL brook_vktrace_GetDeviceProcAddr(VkDevice d, const char* n);
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL brook_vktrace_GetInstanceProcAddr(VkInstance i, const char* n) {
    static char seen[256][64]; static int ns;
    int known = 0; for (int k = 0; k < ns; ++k) if (!strcmp(seen[k], n)) { known = 1; break; }
    if (!known && ns < 256) { strncpy(seen[ns++], n, 63); L("GIPA %s", n); }
    PFN_vkVoidFunction f = Intercept(n);
    if (f) return f;
    if (!strcmp(n, "vkAllocateMemory") && g_next_alloc) return (PFN_vkVoidFunction)t_AllocateMemory;
    if (!strcmp(n, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)brook_vktrace_GetDeviceProcAddr;
    if (!g_next_gipa) return NULL;
    return g_next_gipa(i ? i : g_inst, n);
}
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL brook_vktrace_GetDeviceProcAddr(VkDevice d, const char* n) {
    if (!strcmp(n, "vkAllocateMemory") && g_next_alloc) return (PFN_vkVoidFunction)t_AllocateMemory;
    return g_next_gdpa ? g_next_gdpa(d, n) : NULL;
}
EXPORT VKAPI_ATTR VkResult VKAPI_CALL brook_vktrace_Negotiate(VkNegotiateLayerInterface* v) {
    if (v->loaderLayerInterfaceVersion > 2) v->loaderLayerInterfaceVersion = 2;
    v->pfnGetInstanceProcAddr = brook_vktrace_GetInstanceProcAddr;
    v->pfnGetDeviceProcAddr = brook_vktrace_GetDeviceProcAddr;
    v->pfnGetPhysicalDeviceProcAddr = NULL;
    L("layer negotiated (pid %d)", (int)getpid());
    return VK_SUCCESS;
}
