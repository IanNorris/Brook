#define _GNU_SOURCE
// LD_PRELOAD spy for a game's early SDL2 and environment use (diagnostic only). The Vulkan layer
// loads at vkCreateInstance, too late to see a game's SDL_Init; this library is in the global
// scope from process start. It interposes SDL_Init/SDL_InitSubSystem/SDL_VideoInit/SDL_SetHint*,
// the first display queries, and getenv/secure_getenv, and logs to
// $BROOK_VKTRACE_DIR/sdlspy-<pid>.log. Only processes whose executable path contains
// $BROOK_SDLSPY_EXE (default "/bg3") log anything; others pass straight through.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <pthread.h>
#include <dlfcn.h>
#include <time.h>
#include <errno.h>
#include <sys/syscall.h>
__asm__(".symver dlsym,dlsym@GLIBC_2.2.5");
__asm__(".symver dladdr,dladdr@GLIBC_2.2.5");

#define EXPORT __attribute__((visibility("default")))

static int g_state;   // 0 unknown, 1 active, 2 inactive
static FILE* g_log;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread int t_inside;   // getenv from our own code (fopen, readlink) is not logged

static char* (*real_getenv)(const char*);
static char* RealGetenv(const char* n) {
    if (!real_getenv) real_getenv = (char* (*)(const char*))dlsym(RTLD_NEXT, "getenv");
    return real_getenv ? real_getenv(n) : NULL;
}
static int Active(void) {
    if (g_state) return g_state == 1;
    t_inside++;
    char exe[512]; ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    exe[n > 0 ? n : 0] = 0;
    const char* want = RealGetenv("BROOK_SDLSPY_EXE"); if (!want || !*want) want = "/bg3";
    g_state = strstr(exe, want) ? 1 : 2;
    t_inside--;
    return g_state == 1;
}
static void L(const char* fmt, ...) {
    t_inside++;
    pthread_mutex_lock(&g_mu);
    if (!g_log) {
        char p[512]; const char* d = RealGetenv("BROOK_VKTRACE_DIR");
        snprintf(p, sizeof p, "%s/sdlspy-%d.log", d ? d : "/tmp", (int)getpid());
        g_log = fopen(p, "a");
        if (!g_log) g_log = stderr;
    }
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    fprintf(g_log, "%ld.%03ld [%d] ", (long)ts.tv_sec, ts.tv_nsec / 1000000, (int)syscall(186));
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
    pthread_mutex_unlock(&g_mu);
    t_inside--;
}
static const char* SErr(void) {
    static const char* (*e)(void); if (!e) e = (const char* (*)(void))dlsym(RTLD_NEXT, "SDL_GetError");
    const char* s = e ? e() : ""; return s ? s : "";
}
static void Caller(const char* what, void* ra) {
    Dl_info di; if (dladdr(ra, &di) && di.dli_fname) L("  %s caller %s+0x%lx", what, di.dli_fname, (unsigned long)((uintptr_t)ra - (uintptr_t)di.dli_fbase));
}

// getenv: log each distinct name once, with its value (truncated).
static char g_seen[512][48]; static int g_nseen;
static void LogEnv(const char* fn, const char* n, const char* v) {
    if (t_inside || !n || !Active()) return;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nseen; ++i) if (!strncmp(g_seen[i], n, 47)) { pthread_mutex_unlock(&g_mu); return; }
    if (g_nseen < 512) { strncpy(g_seen[g_nseen], n, 47); g_seen[g_nseen][47] = 0; g_nseen++; }
    pthread_mutex_unlock(&g_mu);
    L("%s(%s) = %.120s", fn, n, v ? v : "(null)");
}
EXPORT char* getenv(const char* n) { char* v = RealGetenv(n); LogEnv("getenv", n, v); return v; }
EXPORT char* secure_getenv(const char* n) {
    static char* (*r)(const char*); if (!r) r = (char* (*)(const char*))dlsym(RTLD_NEXT, "secure_getenv");
    char* v = r ? r(n) : NULL; LogEnv("secure_getenv", n, v); return v;
}

typedef int (*F_u)(uint32_t); typedef int (*F_s)(const char*); typedef int (*F_v)(void);
typedef int (*F_ss)(const char*, const char*); typedef int (*F_ssi)(const char*, const char*, int);
#define NEXTFN(type, name) static type real; if (!real) real = (type)dlsym(RTLD_NEXT, name); if (!real) return -1
EXPORT int SDL_Init(uint32_t f) {
    NEXTFN(F_u, "SDL_Init");
    if (Active()) { L("SDL_Init(0x%x) ...", f); Caller("SDL_Init", __builtin_return_address(0)); }
    int r = real(f);
    if (Active()) L("SDL_Init(0x%x) -> %d err=%s", f, r, SErr());
    return r;
}
EXPORT int SDL_InitSubSystem(uint32_t f) {
    NEXTFN(F_u, "SDL_InitSubSystem");
    if (Active()) { L("SDL_InitSubSystem(0x%x) ...", f); Caller("SDL_InitSubSystem", __builtin_return_address(0)); }
    int r = real(f);
    if (Active()) L("SDL_InitSubSystem(0x%x) -> %d err=%s", f, r, SErr());
    return r;
}
EXPORT int SDL_VideoInit(const char* d) {
    NEXTFN(F_s, "SDL_VideoInit");
    int r = real(d);
    if (Active()) L("SDL_VideoInit(%s) -> %d err=%s", d ? d : "NULL", r, SErr());
    return r;
}
EXPORT int SDL_GetNumVideoDisplays(void) {
    NEXTFN(F_v, "SDL_GetNumVideoDisplays");
    int r = real(); static int n;
    if (Active() && n++ < 10) { L("SDL_GetNumVideoDisplays() -> %d err=%s", r, SErr()); Caller("SDL_GetNumVideoDisplays", __builtin_return_address(0)); }
    return r;
}
EXPORT int SDL_SetHint(const char* k, const char* v) {
    NEXTFN(F_ss, "SDL_SetHint");
    int r = real(k, v);
    if (Active()) L("SDL_SetHint(%s,%s) -> %d", k ? k : "NULL", v ? v : "NULL", r);
    return r;
}
EXPORT int SDL_SetHintWithPriority(const char* k, const char* v, int p) {
    NEXTFN(F_ssi, "SDL_SetHintWithPriority");
    int r = real(k, v, p);
    if (Active()) L("SDL_SetHintWithPriority(%s,%s,%d) -> %d", k ? k : "NULL", v ? v : "NULL", p, r);
    return r;
}
EXPORT const char* SDL_GetHint(const char* k) {
    static const char* (*real)(const char*); if (!real) real = (const char* (*)(const char*))dlsym(RTLD_NEXT, "SDL_GetHint");
    const char* r = real ? real(k) : NULL;
    if (Active() && k && !t_inside) { char key[64]; snprintf(key, sizeof key, "hint:%s", k); LogEnv("SDL_GetHint", key, r); }
    return r;
}
__attribute__((constructor)) static void Init(void) {
    if (!Active()) return;
    extern char** environ;
    L("sdlspy loaded pid %d", (int)getpid());
    for (char** e = environ; e && *e; ++e)
        if (!strncmp(*e, "SDL_", 4) || !strncmp(*e, "XDG_", 4) || !strncmp(*e, "DISPLAY", 7) || !strncmp(*e, "WAYLAND", 7) ||
            !strncmp(*e, "STEAM_DECK", 10) || !strncmp(*e, "SteamDeck", 9) || !strncmp(*e, "GAMESCOPE", 9) || !strncmp(*e, "STEAM_GAME", 10) ||
            !strncmp(*e, "SteamGame", 9) || !strncmp(*e, "SteamAppId", 10) || !strncmp(*e, "LD_", 3) || !strncmp(*e, "XAUTH", 5))
            L("env %.200s", *e);
}

// Allocation failures: log every NULL from the malloc family (size, errno, caller) in the target.
extern void* __libc_malloc(size_t); extern void* __libc_calloc(size_t, size_t); extern void* __libc_realloc(void*, size_t);
extern void* __libc_memalign(size_t, size_t);
static void AllocFail(const char* fn, size_t a, size_t b, void* ra) {
    if (t_inside || !Active()) return;
    static int n; if (n++ >= 300) return;
    int e = errno; t_inside++;
    Dl_info di; const char* obj = "?"; unsigned long off = 0;
    if (dladdr(ra, &di) && di.dli_fname) { obj = di.dli_fname; off = (unsigned long)((uintptr_t)ra - (uintptr_t)di.dli_fbase); }
    t_inside--;
    L("ALLOCFAIL %s(%zu, %zu) errno=%d caller %s+0x%lx", fn, a, b, e, obj, off);
    errno = e;
}
EXPORT void* malloc(size_t n) { void* p = __libc_malloc(n); if (!p && n) AllocFail("malloc", n, 0, __builtin_return_address(0)); return p; }
EXPORT void* calloc(size_t c, size_t n) { void* p = __libc_calloc(c, n); if (!p && c && n) AllocFail("calloc", c, n, __builtin_return_address(0)); return p; }
EXPORT void* realloc(void* o, size_t n) { void* p = __libc_realloc(o, n); if (!p && n) AllocFail("realloc", n, 0, __builtin_return_address(0)); return p; }
EXPORT void* memalign(size_t al, size_t n) { void* p = __libc_memalign(al, n); if (!p && n) AllocFail("memalign", al, n, __builtin_return_address(0)); return p; }
EXPORT void* aligned_alloc(size_t al, size_t n) { void* p = __libc_memalign(al, n); if (!p && n) AllocFail("aligned_alloc", al, n, __builtin_return_address(0)); return p; }
EXPORT int posix_memalign(void** out, size_t al, size_t n) {
    if (al < sizeof(void*) || (al & (al - 1))) return EINVAL;
    void* p = __libc_memalign(al, n); if (!p && n) { AllocFail("posix_memalign", al, n, __builtin_return_address(0)); return ENOMEM; }
    *out = p; return 0;
}
