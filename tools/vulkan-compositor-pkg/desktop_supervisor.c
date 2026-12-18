#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "desktop_supervisor_restart.h"
#include "gpu_window_source_abi.h"
#include "gpu_output_abi.h"
#if __has_include("brook_notification.h")
#include "brook_notification.h"
#else
#include "../../src/shared/brook_notification.h"
#endif

static void notice_glass_fallback(void) {
    (void)syscall(BROOK_SYS_CLEARWATER_SHELL, (long)BROOK_SHELL_NOTICE_EVENT,
                  (long)BROOK_NOTICE_GLASS_FALLBACK, 0L, 0L, 0L, 0L);
}

static volatile sig_atomic_t stopping=0;
static void stop(int signalNumber){
    stopping=signalNumber;
}
static void sleep_seconds(unsigned seconds){
    struct timespec remaining={(time_t)seconds,0};
    while(!stopping && nanosleep(&remaining,&remaining) && errno==EINTR){}
}
static bool monotonic_ns(uint64_t *ns){
    struct timespec elapsed;
    if(clock_gettime(CLOCK_MONOTONIC,&elapsed))return false;
    *ns=(uint64_t)elapsed.tv_sec*1000000000ull+(uint64_t)elapsed.tv_nsec;
    return true;
}

static void wait_nv_rearm(void){
    bool waiting=false;
    while(!stopping){
        const long ready=syscall(BROOK_SYS_GPU_HANDOFF_CTL,(long)BROOK_GPU_HANDOFF_NV_REARM_READY,
                                 0L,0L,0L,0L,0L);
        if(ready!=0){
            // An older kernel or unavailable query keeps the restart policy's
            // normal backoff. A ready kernel permits a fresh renderer.
            if(waiting && ready>0)fprintf(stderr,"DESKTOP_SUPERVISOR_NV_REARM_READY\n");
            return;
        }
        if(!waiting)fprintf(stderr,"DESKTOP_SUPERVISOR_NV_REARM_WAITING display unavailable\n");
        waiting=true;
        sleep_seconds(1);
    }
}

/* Runtime Glass ICD and large-VA A/B (T36). Both are read before every renderer start, so a
 * renderer restart switches them without rebooting; /tmp is empty after every boot, so the boot
 * default is always the --nv-glass ICD with large VA off.
 * - <dir>/brook-nv-glass-icd: one line, an absolute path to an NVK ICD JSON. If it is readable,
 *   that renderer start uses it instead of --nv-glass's ICD.
 * - <dir>/brook-nv-glass-large-va (or /etc/nv-glass-large-va): NVK_BROOK_LARGE_VA=1 for Glass.
 * <dir> is /tmp; BROOK_SUPERVISOR_NV_MARKER_DIR replaces it for the host test only. */
static const char *nv_marker_dir(void){
    const char *dir=getenv("BROOK_SUPERVISOR_NV_MARKER_DIR");
    return dir && dir[0]=='/' ? dir : "/tmp";
}
static bool nv_marker_present(const char *name){
    char path[512];
    const int n=snprintf(path,sizeof path,"%s/%s",nv_marker_dir(),name);
    return n>0 && (size_t)n<sizeof path && access(path,F_OK)==0;
}
static bool nv_icd_override(char *icd,size_t capacity){
    char path[512];
    const int n=snprintf(path,sizeof path,"%s/brook-nv-glass-icd",nv_marker_dir());
    if(n<=0 || (size_t)n>=sizeof path)return false;
    FILE *file=fopen(path,"r");
    if(!file)return false;
    const bool read=fgets(icd,(int)capacity,file)!=NULL;
    fclose(file);
    if(!read)return false;
    icd[strcspn(icd,"\r\n")]=0;
    const size_t length=strlen(icd);
    if(icd[0]!='/' || length<6 || strcmp(icd+length-5,".json") || access(icd,R_OK)){
        fprintf(stderr,"DESKTOP_SUPERVISOR_NV_ICD_OVERRIDE_IGNORED unreadable or not an absolute .json: %s\n",icd);
        return false;
    }
    return true;
}
/* An override renderer that exits within this many seconds of starting (and was not stopped)
 * disables the override until the supervisor restarts, so a bad ICD can never cost the desktop:
 * the next start uses --nv-glass's ICD again. */
enum { NvIcdOverrideTrialSeconds = 10 };

int main(int argc,char **argv){
    int partial=0,asyncPartial=0,traceSource=0,pipeline=0,nvNoBlur=0;
    const char *socketPath=NULL,*renderer=NULL,*nvIcd=NULL;
    for(int i=1;i<argc;++i){
        if(!strcmp(argv[i],"--partial") && !partial && !asyncPartial)partial=1;
        else if(!strcmp(argv[i],"--async-partial") && !partial && !asyncPartial)asyncPartial=1;
        else if(!strcmp(argv[i],"--trace-gpu-source") && !traceSource)traceSource=1;
        else if(!strcmp(argv[i],"--pipeline") && !pipeline)pipeline=1;
        else if(!strcmp(argv[i],"--gpu-source") && !socketPath && i+1<argc)socketPath=argv[++i];
        else if(!strcmp(argv[i],"--nv-glass") && !nvIcd && i+1<argc)nvIcd=argv[++i];
        else if(!strcmp(argv[i],"--nv-glass-no-blur") && !nvNoBlur)nvNoBlur=1;
        else if(!renderer && argv[i][0]!='-')renderer=argv[i];
        else return 2;
    }
    if(!renderer || renderer[0]!='/' || (socketPath && socketPath[0]!='/') || (traceSource && !socketPath) ||
       (pipeline && !asyncPartial) || (nvNoBlur && !nvIcd) || (nvIcd && (nvIcd[0]!='/' || partial || asyncPartial || socketPath))){
        fprintf(stderr,"usage: brook-desktop-supervisor [--partial | --async-partial [--pipeline]] [--gpu-source /socket] [--trace-gpu-source] [--nv-glass /nvk-icd.json [--nv-glass-no-blur]] /absolute/path/to/brook-desktop-renderer\n");return 2;
    }
    /* Boot feature nv-glass-blur (shell environment): transparency is on by default on
     * GPU machines (Ian, 2 Dec); "off" is the opaque A/B control. */
    {const char *featureBlur=getenv("BROOK_NV_GLASS_BLUR");if(nvIcd && featureBlur && !strcmp(featureBlur,"0"))nvNoBlur=1;}
    /* Boot feature glass-rain (shell environment, default on): "0" turns the load-driven rain
     * off in the renderer (BROOK_RENDER_RAIN=0); otherwise the renderer's default applies. */
    {const char *featureRain=getenv("BROOK_GLASS_RAIN");
     if(featureRain && !strcmp(featureRain,"0") && setenv("BROOK_RENDER_RAIN","0",1))return 1;}
    /* Boot feature glass-snow (shell environment) is a kill switch (9 Dec, Ian D1/D3): Snow is
     * chosen live in Settings and the renderer builds its pipelines on first use. "1"/"0" are
     * explicit; unset or empty follows the image default: on for the NVIDIA Glass compositor
     * only, so the Intel lite tier stays off unless asked for. */
    {const char *featureSnow=getenv("BROOK_GLASS_SNOW");
     const int snow=featureSnow && *featureSnow?!strcmp(featureSnow,"1"):nvIcd!=NULL;
     if(setenv("BROOK_RENDER_SNOW",snow?"1":"0",1))return 1;}
    if(nvIcd){
        if(access(nvIcd,R_OK)!=0){
            fprintf(stderr,"DESKTOP_SUPERVISOR_NV_FALLBACK ICD unavailable: %s\n",nvIcd);
            notice_glass_fallback();
            return 0;
        }
        if(setenv("VK_DRIVER_FILES",nvIcd,1) || setenv("BROOK_RENDER_NV_GLASS","1",1) ||
           setenv("BROOK_RENDER_BLUR",nvNoBlur?"0":"1",nvNoBlur) || setenv("BROOK_RENDER_PIPELINE","1",1) ||
           unsetenv("BROOK_RENDER_PARTIAL") || unsetenv("BROOK_RENDER_ASYNC_PARTIAL") ||
           unsetenv("BROOK_DESKTOP_GPU_SOCKET"))return 1;
        /* Large GPU pages for Glass (18 Dec page audit): with stock NVK every Glass VA is only
         * 4-8 KiB aligned, so its 66 MB canvas and imported 33 MB outputs land on 4 KiB leaves
         * although the kernel places them 2 MiB aligned. Brook's prefer-large-va NVK patch aligns
         * those VAs to 2 MiB / 64 KiB when NVK_BROOK_LARGE_VA=1. The marker, or the shell's own
         * NVK_BROOK_LARGE_VA, opts in; it does nothing on an ICD without the patch. */
        /* Evaluated per renderer start in the loop below (with the /tmp runtime marker). */
        const char *fullscreenCopy=getenv("BROOK_NV_FULLSCREEN_COPY");
        const char *xwaylandDri3=getenv("BROOK_XWAYLAND_DRI3");
        if(access("/etc/waylandd-nv-glass-source",F_OK)==0 ||
           (fullscreenCopy && !strcmp(fullscreenCopy,"1")) ||
           (xwaylandDri3 && !strcmp(xwaylandDri3,"1"))){
            if(setenv("BROOK_DESKTOP_GPU_SOCKET",BROOK_GPU_WINDOW_NV_SOCKET,1) ||
               setenv("BROOK_RENDER_SELECTIVE_CAPTURE","1",1) ||
               setenv("BROOK_RENDER_GPU_SOURCE_TRACE","1",1))return 1;
        }
    }
#ifdef BROOK_SUPERVISOR_DIAGNOSTIC_REUSE_BACKDROP
    if(setenv("BROOK_RENDER_REUSE_TILE_BACKDROP","1",1))return 1;
#endif
#ifdef BROOK_SUPERVISOR_DIAGNOSTIC_BARE
    if(setenv("BROOK_RENDER_BARE","1",1))return 1;
#endif
    if(partial && setenv("BROOK_RENDER_PARTIAL","1",1))return 1;
    if(asyncPartial && (setenv("BROOK_RENDER_ASYNC_PARTIAL","1",1) ||
       setenv("BROOK_RENDER_BUFFER_COUNT","2",1) ||
       setenv("BROOK_RENDER_ASYNC_PARTIAL_GRACE","1",0)))return 1;
    /* Two frames in flight (desktop_pipeline.h). Now the renderer's default;
     * kept as an explicit, harmless request. An explicit environment value,
     * including BROOK_RENDER_PIPELINE=1, wins. */
    if(pipeline && setenv("BROOK_RENDER_PIPELINE","2",0))return 1;
    /* Opt-in Glass backdrop blur without rebuilding the image: the marker
     * /nix/var/brook/render-blur (persistent ext2; /etc is rebuilt from the
     * initrd each boot) or /etc/brook-render-blur enables it; an explicit
     * environment value wins. */
    if((access("/nix/var/brook/render-blur",F_OK)==0 || access("/etc/brook-render-blur",F_OK)==0) &&
       setenv("BROOK_RENDER_BLUR","1",0))return 1;
#ifdef BROOK_SUPERVISOR_SERIAL
    if(!asyncPartial || setenv("BROOK_RENDER_ASYNC_PARTIAL_SERIAL","1",1))return 1;
#endif
    if(socketPath && (setenv("BROOK_DESKTOP_GPU_SOCKET",socketPath,1) || setenv("BROOK_RENDER_SELECTIVE_CAPTURE","1",1)))return 1;
    if(traceSource && setenv("BROOK_RENDER_GPU_SOURCE_TRACE","1",1))return 1;
#ifdef BROOK_SUPERVISOR_TEST_LATE_FENCE
    if(setenv("BROOK_RENDER_TEST_LATE_FENCE","1",1))return 1;
#endif
#ifdef BROOK_SUPERVISOR_TEST_BLOCKED_FENCE
    if(setenv("BROOK_RENDER_TEST_BLOCKED_FENCE","/tmp/brook-desktop-blocked-fixture-once",1))return 1;
#endif
#ifdef BROOK_SUPERVISOR_TEST_CHROME_SPANS
    if(setenv("BROOK_RENDER_CHROME_SPANS","1",1))return 1;
#endif
#ifdef BROOK_SUPERVISOR_TEST_GPU_SOURCE
    if(setenv("BROOK_DESKTOP_GPU_SOCKET","/tmp/brook-gpu-source-test.sock",1) || setenv("BROOK_RENDER_PROGRESS","1",1) ||
       setenv("BROOK_RENDER_GPU_SOURCE_TRACE","1",1))return 1;
#endif
#ifdef BROOK_SUPERVISOR_TEST_SELECTIVE_CAPTURE
    if(setenv("BROOK_DESKTOP_GPU_SOCKET","/tmp/brook-gpu-source-test.sock",1) || setenv("BROOK_RENDER_PROGRESS","1",1) ||
       setenv("BROOK_RENDER_GPU_SOURCE_TRACE","1",1) || setenv("BROOK_RENDER_SELECTIVE_CAPTURE","1",1))return 1;
#endif
#ifdef BROOK_SUPERVISOR_TEST_SELECTIVE_TIMING
    if(setenv("BROOK_DESKTOP_GPU_SOCKET","/tmp/brook-gpu-source-test.sock",1) || setenv("BROOK_RENDER_PROGRESS","1",1) ||
       setenv("BROOK_RENDER_SELECTIVE_CAPTURE","1",1) || setenv("BROOK_RENDER_TIMING_AGGREGATE","1",1))return 1;
#endif
    struct sigaction action={0};action.sa_handler=stop;sigemptyset(&action.sa_mask);
    if(sigaction(SIGTERM,&action,NULL) || sigaction(SIGINT,&action,NULL))return 1;
    struct DesktopRestartPolicy restart={.retry_s=1};
    unsigned noVulkanExits=0;
    // The shell's own NVK_BROOK_LARGE_VA always wins over the markers.
    const bool shellLargeVa=getenv("NVK_BROOK_LARGE_VA")!=NULL;
    bool icdOverrideFailed=false;
    char announced[512]="";
    while(!stopping){
        char overrideIcd[512];
        const bool overridden=nvIcd && !icdOverrideFailed && nv_icd_override(overrideIcd,sizeof overrideIcd);
        if(nvIcd){
            const bool largeVa=!shellLargeVa &&
                (access("/etc/nv-glass-large-va",F_OK)==0 || nv_marker_present("brook-nv-glass-large-va"));
            if(setenv("VK_DRIVER_FILES",overridden?overrideIcd:nvIcd,1))return 1;
            if(!shellLargeVa && (largeVa ? setenv("NVK_BROOK_LARGE_VA","1",1) : unsetenv("NVK_BROOK_LARGE_VA")))return 1;
            char choice[512];
            const char *va=getenv("NVK_BROOK_LARGE_VA");
            snprintf(choice,sizeof choice,"icd=%s large_va=%s",overridden?overrideIcd:nvIcd,va?va:"unset");
            if(strcmp(choice,announced)){
                fprintf(stderr,"DESKTOP_SUPERVISOR_NV_ICD %s%s\n",choice,overridden?" (override)":"");
                snprintf(announced,sizeof announced,"%s",choice);
            }
        }
        uint64_t started_ns=0,finished_ns=0;
        const bool started_ok=monotonic_ns(&started_ns);
        // Block termination across fork and publication, so the parent cannot
        // lose a stop request between creating and recording the child.
        sigset_t blocked,previous;sigemptyset(&blocked);sigaddset(&blocked,SIGTERM);sigaddset(&blocked,SIGINT);
        if(sigprocmask(SIG_BLOCK,&blocked,&previous))return 1;
        pid_t pid=fork();
        const int forkError=errno;
        if(!pid){
            struct sigaction reset={0};reset.sa_handler=SIG_DFL;sigemptyset(&reset.sa_mask);
            (void)sigaction(SIGTERM,&reset,NULL);(void)sigaction(SIGINT,&reset,NULL);
            (void)sigprocmask(SIG_SETMASK,&previous,NULL);
            execl(renderer,renderer,"--watch",(char*)NULL);_exit(127);
        }
        (void)sigprocmask(SIG_SETMASK,&previous,NULL);
        int status=-1;
        if(pid<0){fprintf(stderr,"DESKTOP_SUPERVISOR_FORK_FAILED errno=%d\n",forkError);}
        else{
            pid_t done;
            if(stopping)(void)kill(pid,SIGTERM);
            do {done=waitpid(pid,&status,0);if(done<0 && errno==EINTR && stopping)(void)kill(pid,SIGTERM);}
            while(done<0 && errno==EINTR);
            if(done<0){fprintf(stderr,"DESKTOP_SUPERVISOR_WAIT_FAILED errno=%d\n",errno);return 1;}
        }
        if(stopping)break;
        if(overridden && pid>0){
            uint64_t now_ns=0;
            const bool quick=!monotonic_ns(&now_ns) || !started_ok || now_ns<started_ns ||
                             now_ns-started_ns<(uint64_t)NvIcdOverrideTrialSeconds*1000000000ull;
            if(quick){
                // Never let a trial ICD reach the fallback or give-up paths below.
                fprintf(stderr,"DESKTOP_SUPERVISOR_NV_ICD_OVERRIDE_FAILED status=%d icd=%s; using %s until restart\n",
                        status,overrideIcd,nvIcd);
                icdOverrideFailed=true;
                sleep_seconds(1);
                continue;
            }
        }
        if(nvIcd && pid>0 && WIFEXITED(status) && WEXITSTATUS(status)==DESKTOP_NV_UNSUPPORTED){
            // Renderer rejected a permanent configuration, including dual-head.
            fprintf(stderr,"DESKTOP_SUPERVISOR_NV_FALLBACK renderer declined this configuration\n");
            notice_glass_fallback();
            return 0;
        }
        if(pid>0 && desktop_no_vulkan_give_up(&noVulkanExits,status)){
            fprintf(stderr,"DESKTOP_SUPERVISOR_GIVE_UP no usable Vulkan device in %u consecutive renderer starts; "
                    "not restarting (the software desktop stays)\n",noVulkanExits);
            return 0;
        }
        const bool finished_ok=monotonic_ns(&finished_ns);
        const uint64_t runtime_ns=pid>0 && started_ok && finished_ok && finished_ns>=started_ns?
            finished_ns-started_ns:0;
        const unsigned delay=desktop_restart_delay(&restart,status,finished_ok,finished_ns,runtime_ns);
        const bool nvRearm=nvIcd && pid>0 && WIFEXITED(status) &&
                           (WEXITSTATUS(status)==DESKTOP_NV_RETRY || WEXITSTATUS(status)==DESKTOP_NV_COOLDOWN);
        if(nvRearm)
            fprintf(stderr,"DESKTOP_SUPERVISOR_NV_REARM retry_s=%u\n",delay);
        if(pid>0)fprintf(stderr,"DESKTOP_SUPERVISOR_EXIT status=%d retry_s=%u\n",status,delay);
        sleep_seconds(delay);
        if(nvRearm)wait_nv_rearm();
    }
    return 0;
}
