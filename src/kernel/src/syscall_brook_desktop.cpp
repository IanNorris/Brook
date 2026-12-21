#include "session_lock.h"
#include "debug_pairing_desktop.h"
#include "intel_bdw_scanout_target.h"
// syscall_brook_desktop.cpp -- Brook desktop syscalls: layer capture, scene graph, debug frame, overlay.
//
// Split from syscall.cpp.
// Adapted from Enkel OS (IanNorris/Enkel, MIT license).

#include "mouse.h"
#include "cursor_timing.h"
#include "kprintf.h"
#include "klog.h"

#include "syscall.h"
#include "desktop_layers_export.h"
#include "../../shared/brook_glass_body.h"
#include "../../shared/brook_desktop_wire.h"
#include "desktop_capture_access.h"
#include "fs_context.h"
#include "mount_namespace.h"
#include "process_fs.h"
#include "string.h"
#include "desktop_present_policy.h"
#include "intel_bdw_scanout.h"
#include "memory/user_mapping.h"
#include "compositor.h"
#include "compositor_scene.h"
#include "wm_chrome_key.h"
#include "user_copy.h"
#include "syscall_internal.h"
#include "syscall_drm.h"
#include "syscall_memory.h"
#include "syscall_handlers.h"
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
#include "rtx_pairing_runtime_kernel.h"
#endif

namespace brook {

WmChromeCaptureStats g_chromeCaptureStats{}; // window.h / wm_chrome_key.h
DesktopCaptureCounters g_desktopCaptureStats{}; // desktop_layers_export.h
uint32_t g_desktopPresentPolicy=BROOK_DESKTOP_POLICY_APP_CADENCE|BROOK_DESKTOP_POLICY_DIRECT_SHADOW,g_desktopPresentDeferUs=0; // desktop_present_policy.h
DesktopLightStats g_desktopLightStats{}; // desktop_present_policy.h
#if (defined(BROOK_BDW_OFFSCREEN_RENDERER) || defined(BROOK_NV_DISPLAY)) && !defined(BROOK_HOST_TEST)
static bool DesktopNvCaptureOwner(Process* proc, uint64_t owner)
{
#if defined(BROOK_NV_DISPLAY)
    return DesktopNvRendererOwnedBy(owner) && DesktopBootRendererAuthorized(proc);
#else
    (void)proc;(void)owner;return false;
#endif
}

static bool DesktopIntelCaptureOwner(Process* proc, uint64_t owner)
{
#if defined(BROOK_BDW_OFFSCREEN_RENDERER)
    return DesktopBootRendererAuthorized(proc) && BdwOffscreenRendererOwnedBy(owner);
#else
    (void)proc;(void)owner;return false;
#endif
}

static bool DesktopIntelRendererEnabled()
{
#if defined(BROOK_BDW_OFFSCREEN_RENDERER)
    return BdwRenderExperimentEnabled();
#else
    return false;
#endif
}

static int64_t CaptureDesktopChrome(uint64_t owner,uint64_t op,uint64_t address,uint64_t size,bool nv)
{
#if !defined(BROOK_BDW_OFFSCREEN_RENDERER)
    (void)nv;
#endif
    const bool glassFrameEdges=CompositorRendererHasGlassFrameEdges(owner);
    auto* wire=static_cast<BrookDesktopLayers*>(kmalloc(sizeof(BrookDesktopLayers)));
    auto* snapshot=static_cast<brook::WmDesktopLayers*>(kmalloc(sizeof(brook::WmDesktopLayers)));
    if(!wire || !snapshot){kfree(wire);kfree(snapshot);return -ENOMEM;}
    int64_t result=-EFAULT;
    const bool keep=op==BROOK_DESKTOP_CHROME_TRACKED_KEEP;
    // Spans (stage 1.4): keyed, writing only the frame strips.
    const bool spans=op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_SPANS;
    const bool keyed=op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_KEYED || spans;
    if(CopyFromUser(wire,address,sizeof(*wire)) && UserBufferWritable(address,sizeof(*wire))){
        const uint64_t heldKey=wire->reserved;
        if(wire->version!=BROOK_DESKTOP_LAYERS_VERSION || (keep?!heldKey:wire->reserved!=0) || !wire->layers[0].window)result=-EINVAL;
        else if(!brook::WmAcquireDesktopLayers(snapshot))result=-95;
        else {
            auto& layer=wire->layers[0];uint32_t index=0;
            while(index<snapshot->count && snapshot->layers[index].window!=layer.window)++index;
            if(index==snapshot->count)result=-ENOENT;
            else {
                brook::WmDesktopChrome chrome{};
                const bool tracked=op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE || keyed || keep;
                int32_t keyMouseX=-1,keyMouseY=-1;
                if(keep)MouseGetPosition(&keyMouseX,&keyMouseY);
                result=brook::WmDesktopChromeCapture(*snapshot,index,&chrome,nullptr,0,keyMouseX,keyMouseY,tracked,false,glassFrameEdges);
                const uint64_t bytes=uint64_t(chrome.width)*chrome.height*4;
                const bool capture=op!=BROOK_DESKTOP_CHROME_QUERY && !keep;
                const auto& source=snapshot->layers[index];
                uint64_t renderedKey=0;
                if(!result && keep){
                    // Unchanged chrome: the caller's buffer already holds these
                    // exact pixels. Anything else (content, size, hover, focus,
                    // title, theme) means recapture.
                    if(wire->count!=1 || layer.incarnation!=source.incarnation || layer.width!=chrome.width ||
                       layer.height!=chrome.height || layer.bytes!=bytes || chrome.key!=heldKey){
                        __atomic_add_fetch(&brook::g_chromeCaptureStats.keepMisses,1,__ATOMIC_RELAXED);result=-116;
                    }else if(!brook::WmDesktopLayersCaptureCurrent(*snapshot))result=-EAGAIN;
                    else {
                        renderedKey=heldKey;
                        __atomic_add_fetch(&brook::g_chromeCaptureStats.keeps,1,__ATOMIC_RELAXED);
                        __atomic_add_fetch(&brook::g_chromeCaptureStats.bytesKept,bytes,__ATOMIC_RELAXED);
                    }
                }
                if(!result && capture && (wire->count!=1 || layer.incarnation!=source.incarnation ||
                   (!tracked && layer.generation!=source.generation) || layer.width!=chrome.width || layer.height!=chrome.height ||
                   layer.clientX!=chrome.x || layer.clientY!=chrome.y || layer.bytes!=bytes))result=-EAGAIN;
                if(!result && capture && bytes && (!layer.pixels || layer.capacity<bytes || layer.pixels>~uint64_t{0}-bytes ||
                   (layer.pixels<address+size && address<layer.pixels+bytes)))result=-EINVAL;
                uint32_t* pixels=nullptr;
                if(!result && capture && bytes){
                    pixels=static_cast<uint32_t*>(kmalloc(bytes));
                    if(!pixels)result=-ENOMEM;
                    else {
                        brook::WmDesktopChrome current{};
                        int32_t mouseX=0,mouseY=0;MouseGetPosition(&mouseX,&mouseY);
                        result=brook::WmDesktopChromeCapture(*snapshot,index,&current,pixels,bytes,mouseX,mouseY,tracked,spans,glassFrameEdges);
                        if(!result && (current.x!=chrome.x || current.y!=chrome.y || current.width!=chrome.width || current.height!=chrome.height))result=-EAGAIN;
                        uint64_t copied=bytes;
                        const uint32_t ix=current.interiorX,iy=current.interiorY,iw=current.interiorW,ih=current.interiorH;
                        if(!result && spans && iw && ih){
                            // Only the strips: the interior of pixels is not
                            // initialised and must never reach the caller.
                            const uint64_t row=uint64_t(chrome.width)*4;copied=0;
                            auto copy=[&](uint64_t offset,uint64_t n){
                                if(!n)return true;copied+=n;
                                return CopyToUser(layer.pixels+offset,reinterpret_cast<uint8_t*>(pixels)+offset,n);
                            };
                            bool ok=copy(0,row*iy) && copy(row*(iy+ih),row*(chrome.height-iy-ih));
                            for(uint32_t y=iy;ok && y<iy+ih;++y)
                                ok=copy(row*y,uint64_t(ix)*4) && copy(row*y+uint64_t(ix+iw)*4,uint64_t(chrome.width-ix-iw)*4);
                            if(!ok)result=-EFAULT;
                        }else if(!result && !CopyToUser(layer.pixels,pixels,bytes))result=-EFAULT;
                        if(!result){
                            renderedKey=current.key;
                            __atomic_add_fetch(&brook::g_chromeCaptureStats.captures,1,__ATOMIC_RELAXED);
                            __atomic_add_fetch(&brook::g_chromeCaptureStats.bytesCopied,copied,__ATOMIC_RELAXED);
                            if(copied<bytes)__atomic_add_fetch(&brook::g_chromeCaptureStats.bytesKept,bytes-copied,__ATOMIC_RELAXED);
                        }
                        if(!result && !(tracked?brook::WmDesktopLayersCaptureCurrent(*snapshot):brook::WmDesktopLayersCurrent(*snapshot)))result=-EAGAIN;
                    }
                }
                kfree(pixels);
#if defined(BROOK_BDW_OFFSCREEN_RENDERER)
                if(!nv && !result && (op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE || keyed || keep))
                    result=brook::BdwOffscreenRegisterChrome(owner,source);
#endif
                if(!result){
                    layer.incarnation=source.incarnation;layer.generation=source.generation;layer.bytes=bytes;
                    layer.width=layer.stride=layer.clientWidth=chrome.width;layer.height=layer.clientHeight=chrome.height;
                    layer.clientX=chrome.x;layer.clientY=chrome.y;layer.upscale=1;layer.flags=0;wire->count=1;
                    // A chrome-less window has no pixels; its key is still
                    // meaningful (0 bytes) so the caller can keep it too.
                    wire->reserved=(keyed||keep)?(renderedKey?renderedKey:chrome.key):0;
                    if(!CopyToUser(address,wire,sizeof(*wire)))result=-EFAULT;
                }
            }
            brook::WmReleaseDesktopLayers(snapshot);
        }
    }
    kfree(snapshot);kfree(wire);return result;
}
static int64_t CaptureDesktopBackdrop(uint64_t owner,uint64_t op,uint64_t address,uint64_t size,bool nv)
{
#if !defined(BROOK_BDW_OFFSCREEN_RENDERER)
    (void)owner;(void)nv;
#endif
    auto* wire=static_cast<BrookDesktopLayers*>(kmalloc(sizeof(BrookDesktopLayers)));
    auto* scratch=static_cast<uint32_t*>(kmalloc(4096));
    if(!wire || !scratch){kfree(wire);kfree(scratch);return -ENOMEM;}
    int64_t result=-EFAULT;
    if(CopyFromUser(wire,address,sizeof(*wire)) && UserBufferWritable(address,sizeof(*wire))){
        brook::CompositorBackdropInfo info{};
        if(wire->version!=BROOK_DESKTOP_LAYERS_VERSION || wire->reserved)result=-EINVAL;
        else if(!brook::CompositorGetBackdropInfo(&info))result=-ENODEV;
        // The scene rule (gpu_scene.h), as the client-layer export: no fixed byte total.
        else if(info.width>brook::GPU_SCENE_MAX_DIMENSION || info.height>brook::GPU_SCENE_MAX_DIMENSION)result=-E2BIG;
        else {
            auto& layer=wire->layers[0];const uint64_t bytes=uint64_t(info.width)*info.height*4;
            const bool capture=op==BROOK_DESKTOP_BACKDROP_CAPTURE ||
                op==BROOK_DESKTOP_BACKDROP_TRACKED_CAPTURE;
            result=0;
#if defined(BROOK_BDW_OFFSCREEN_RENDERER)
            if(!nv && op==BROOK_DESKTOP_BACKDROP_TRACKED_BIND)result=brook::BdwOffscreenRegisterBackdrop(owner,info);
#endif
            if(capture && (wire->count!=1 || layer.incarnation!=info.display || layer.generation!=info.generation ||
               layer.width!=info.width || layer.height!=info.height || layer.stride!=info.width || layer.bytes!=bytes))result=-EAGAIN;
            else if(capture && (!layer.pixels || layer.capacity<bytes || layer.pixels>~uint64_t{0}-bytes ||
                    (layer.pixels<address+size && address<layer.pixels+bytes)))result=-EINVAL;
            if(!result && capture){
                for(uint32_t y=0;y<info.height && !result;++y)for(uint32_t x=0;x<info.width;){
                    const uint32_t count=info.width-x<1024?info.width-x:1024;
                    if(!brook::CompositorReadBackdropSpan(info,y,x,count,scratch)){result=-EAGAIN;break;}
                    if(!CopyToUser(layer.pixels+(uint64_t(y)*info.width+x)*4,scratch,uint64_t(count)*4)){result=-EFAULT;break;}
                    x+=count;
                }
                brook::CompositorBackdropInfo after{};
                if(!result && (!brook::CompositorGetBackdropInfo(&after) || after.display!=info.display ||
                   after.generation!=info.generation || after.width!=info.width || after.height!=info.height))result=-EAGAIN;
#if defined(BROOK_BDW_OFFSCREEN_RENDERER)
                if(!nv && !result && op==BROOK_DESKTOP_BACKDROP_TRACKED_CAPTURE)
                    result=brook::BdwOffscreenRegisterBackdrop(owner,info);
#endif
            }
            if(!result){
                layer.incarnation=info.display;layer.generation=info.generation;layer.bytes=bytes;
                layer.width=layer.stride=layer.clientWidth=info.width;layer.height=layer.clientHeight=info.height;
                layer.window=0;layer.clientX=layer.clientY=0;layer.upscale=1;layer.flags=0;wire->count=1;
                if(!CopyToUser(address,wire,sizeof(*wire)))result=-EFAULT;
            }
        }
    }
    kfree(scratch);kfree(wire);return result;
}
#endif
int64_t sys_brook_desktop_layers(uint64_t op,uint64_t address,uint64_t size,uint64_t a,uint64_t b,uint64_t c)
{
    if (brook::SessionLocked()) return -13;
#if (defined(BROOK_BDW_OFFSCREEN_RENDERER) || defined(BROOK_NV_DISPLAY)) && !defined(BROOK_HOST_TEST)
    auto* proc=ProcessCurrent();if(!proc)return -ESRCH;
    KernelOperationGuard operation(proc);
    const uint64_t owner=proc->leaderIncarnation?proc->leaderIncarnation:proc->incarnation;
    const bool nv=DesktopNvCaptureOwner(proc,owner);
    const bool chrome=op==BROOK_DESKTOP_CHROME_QUERY || op==BROOK_DESKTOP_CHROME_CAPTURE ||
        op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE || op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_KEYED ||
        op==BROOK_DESKTOP_CHROME_TRACKED_KEEP || op==BROOK_DESKTOP_CHROME_TRACKED_CAPTURE_SPANS;
    if(!nv && !DesktopIntelRendererEnabled()){
#if defined(BROOK_NV_DISPLAY)
        if (chrome && CursorTimingMode()) {
            const auto timing=CursorTimingBeginStall();
            static uint64_t lastDenial;
            if (timing.generation && CursorTimingTakeMarker(lastDenial,timing.ns))
                KPrintf("desktop-denial: stage=chrome_owner head=-1 generation=%u t_ns=%lu op=%lu "
                        "owner_match=%u boot_renderer=%u errno=19\n",timing.generation,timing.ns,op,
                        unsigned(DesktopNvRendererOwnedBy(owner)),unsigned(DesktopBootRendererAuthorized(proc)));
        }
#endif
        return -ENODEV;
    }
    if(!nv && DesktopLayerContentOperation(op) && !DesktopIntelCaptureOwner(proc,owner))return -EPERM;
    if(op==BROOK_DESKTOP_SNOW_LIFECYCLE){
        if(address || size || !a || a>WM_MAX_WINDOWS || !b || c) return -EINVAL;
        if(!nv && !DesktopIntelCaptureOwner(proc,owner)) return -EPERM;
        return brook::WmDesktopSnowLifecycle(static_cast<uint32_t>(a),b);
    }
    if(op==BROOK_DESKTOP_FOCUS_QUERY){
        if((size!=sizeof(BrookDesktopFocus) && size!=BROOK_DESKTOP_FOCUS_V1_SIZE) || a || b || c || !address ||
           address>~uint64_t{0}-size)return -EINVAL;
        BrookDesktopFocus focus{};
        focus.version=size==sizeof(BrookDesktopFocus)?BROOK_DESKTOP_FOCUS_VERSION_POINTER:BROOK_DESKTOP_FOCUS_VERSION;
        (void)brook::WmSnapshotFocus(&focus.window,&focus.incarnation,&focus.state);
        focus.policy=brook::DesktopPresentPolicy();focus.deferUs=brook::DesktopPresentDeferUs();
        if(size==sizeof(BrookDesktopFocus)){
            MouseGetPosition(&focus.pointerX,&focus.pointerY);
            focus.shell=(brook::WmLauncherVisible()?BROOK_DESKTOP_SHELL_LAUNCHER:0u)|(brook::WmVolumePopupVisible()?BROOK_DESKTOP_SHELL_VOLUME:0u);
        }
        return CopyToUser(address,&focus,size)?0:-EFAULT;
    }
    if(op==BROOK_DESKTOP_RENDERER_CAPS){
        // Stage 1.5: the renderer's backdrop-blur capability, used while it
        // holds the present lease (owner as in the capture ops).
        if(address || size || a!=BROOK_DESKTOP_CAPS_VERSION || b>0xffffffffULL || c)return -EINVAL;
        // The renderer prints the same marker at start (scripts/check_wire_schema.py).
        static bool wireLogged=false;
        if(!__atomic_exchange_n(&wireLogged,true,__ATOMIC_RELAXED))KLog("desktop: %s",BROOK_DESKTOP_WIRE_MARKER);
        if ((b & (BROOK_DESKTOP_CAP_GLASS_CLIENT_BODY | BROOK_DESKTOP_CAP_SNOW)) &&
            !nv && !DesktopIntelCaptureOwner(proc,owner))
            return -EPERM;
        const int64_t accepted=CompositorSetRendererCapabilities(proc->leaderIncarnation?proc->leaderIncarnation:proc->incarnation,
                                                                 static_cast<uint32_t>(b));
#if defined(BROOK_GENERIC_DELL_GLASS)
        // The renderer reports only on change; the Dell bridge log carries KLog, not serial.
        KLog("glass: renderer caps pid=%u requested=0x%lx accepted=%ld capture_owner=%u",
             proc->pid,b,accepted,unsigned(!nv && DesktopIntelCaptureOwner(proc,owner)));
#endif
        return accepted;
    }
    if(op==BROOK_DESKTOP_CLIENT_FRAME){
        if(address || size || !a || a>BROOK_DESKTOP_LAYER_LIMIT || !b || !c)return -EINVAL;
        brook::WmNoteClientFrame(b,c);return 0;
    }
    if (op == BROOK_DESKTOP_BODIES_QUERY || op == BROOK_DESKTOP_BODIES_APPLIED) {
        if (!address || address > ~uint64_t{0} - size || size != sizeof(BrookDesktopBodies) ||
            a || b || c) return -EINVAL;
        const bool applied = op == BROOK_DESKTOP_BODIES_APPLIED;
        const uint64_t token = brook::CompositorBodyRendererToken(owner, applied);
        if (applied && !token) return -ENODEV;
        auto* wire = static_cast<BrookDesktopBodies*>(kmalloc(sizeof(BrookDesktopBodies)));
        if (!wire) return -ENOMEM;
        int64_t result = -EFAULT;
        if (CopyFromUser(wire, address, sizeof(*wire))) {
            if (wire->version != BROOK_DESKTOP_BODIES_VERSION ||
                (!applied && (wire->count || wire->admitted || wire->tint || wire->radius || wire->opacity))) result = -EINVAL;
            else if (applied) result = brook::WmDesktopBodiesApplied(*wire, token);
            else {
                __builtin_memset(wire->bodies, 0, sizeof(wire->bodies));
                result = brook::WmDesktopBodiesQuery(*wire);
                if (!result && !CopyToUser(address, wire, sizeof(*wire))) result = -EFAULT;
            }
        }
        kfree(wire);
        return result;
    }
    if(op==BROOK_DESKTOP_SURFACES_QUERY){
        if(size!=sizeof(BrookDesktopSurfaces) || a || b || c || !address || address>~uint64_t{0}-size)return -EINVAL;
        auto* wire=static_cast<BrookDesktopSurfaces*>(kmalloc(sizeof(BrookDesktopSurfaces)));
        if(!wire)return -ENOMEM;
        int64_t result=-EFAULT;
        if(CopyFromUser(wire,address,sizeof(*wire))){
            if((wire->version!=BROOK_DESKTOP_SURFACES_VERSION && wire->version!=BROOK_DESKTOP_SURFACES_VERSION_LOAD) ||
               wire->reserved)result=-EINVAL;
            else {
                const uint32_t version=wire->version;__builtin_memset(wire,0,sizeof(*wire));wire->version=version;
                wire->count=brook::WmDesktopSurfaceRecords(wire->surfaces,BROOK_DESKTOP_LAYER_LIMIT);
                if(version==BROOK_DESKTOP_SURFACES_VERSION_LOAD)wire->reserved=brook::WmDesktopLoadWord();
                result=CopyToUser(address,wire,sizeof(*wire))?0:-EFAULT;
            }
        }
        kfree(wire);return result;
    }
    if(chrome && size==sizeof(BrookDesktopLayers) && !a && !b && !c && address<=~uint64_t{0}-size) {
        const auto timing=nv?CursorTimingBeginStall():CursorStallStart{};
        const auto result=CaptureDesktopChrome(owner,op,address,size,nv);
        // This API covers a desktop window and cannot name a display head.
        if (timing.generation) CursorTimingEndStall(timing,CursorStallStage::ChromeCapture,-1,op,result);
        return result;
    }
    if((op==BROOK_DESKTOP_BACKDROP_QUERY || op==BROOK_DESKTOP_BACKDROP_CAPTURE ||
        op==BROOK_DESKTOP_BACKDROP_TRACKED_CAPTURE || op==BROOK_DESKTOP_BACKDROP_TRACKED_BIND) &&
       size==sizeof(BrookDesktopLayers) && !a && !b && !c && address<=~uint64_t{0}-size)
        return CaptureDesktopBackdrop(owner,op,address,size,nv);
    const bool keepOp=op==BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_KEEP;
    // c: BROOK_DESKTOP_LAYERS_CULL_OCCLUDED with the keep op only.
    const bool cull=keepOp && c==BROOK_DESKTOP_LAYERS_CULL_OCCLUDED;
    const bool tracked=op==BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED || op==BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_SELECTIVE || keepOp;
    const bool sceneQuery = op == BROOK_DESKTOP_LAYERS_QUERY_SCENE;
    if((!sceneQuery && op!=BROOK_DESKTOP_LAYERS_QUERY && op!=BROOK_DESKTOP_LAYERS_CAPTURE && !tracked) ||
       size!=sizeof(BrookDesktopLayers) || (op!=BROOK_DESKTOP_LAYERS_CAPTURE_TRACKED_SELECTIVE && !keepOp && a) ||
       a>0xffffffffULL || (!keepOp && b) || b>0xffffffffULL || (c && !cull) || address>~uint64_t{0}-size)return -EINVAL;
    const bool capture=!sceneQuery && op!=BROOK_DESKTOP_LAYERS_QUERY;
    auto* wire=static_cast<BrookDesktopLayers*>(kmalloc(sizeof(BrookDesktopLayers)));
    auto* layers=static_cast<brook::WmDesktopLayers*>(kmalloc(sizeof(brook::WmDesktopLayers)));
    uint64_t scratchBytes=65536;
    auto* scratch=capture?static_cast<uint8_t*>(kmalloc(scratchBytes)):nullptr;
    if(capture && !scratch){scratchBytes=4096;scratch=static_cast<uint8_t*>(kmalloc(scratchBytes));}
    if(!wire || !layers || (capture && !scratch)){
        kfree(wire);kfree(layers);kfree(scratch);return -ENOMEM;
    }
    int64_t result=-EFAULT;
    if(CopyFromUser(wire,address,sizeof(*wire)) && UserBufferWritable(address,sizeof(*wire))){
        // A window's owner rewrites its VFB in place. Enter as a reader so the owner waits, and
        // wait here (bounded) for a rewrite already under way: a copy taken across one is torn.
        brook::WmCaptureReaders readers{};
        bool acquired=false,reading=false,writerBusy=false;
        for(unsigned attempt=0;;++attempt){
            acquired=brook::WmAcquireDesktopLayers(layers);
            if(!acquired || !capture)break;
            reading=brook::WmCaptureReadersEnter(*layers,&readers);
            if(reading)break;
            brook::WmReleaseDesktopLayers(layers);acquired=false;
            if(attempt==brook::DesktopCaptureWriterWaitMs){writerBusy=true;break;}
            SchedulerSleepMs(1);
        }
        if(writerBusy){
            __atomic_add_fetch(&brook::g_desktopCaptureStats.writerBusy,1,__ATOMIC_RELAXED);result=-EAGAIN;
        }else if(!acquired)result=-95;
        else {
            // Legacy renderers still see an opaque body while the toolkit
            // restores its theme after losing the newer renderer's lease.
            const bool flattenBodies = !brook::CompositorBodyRendererToken(owner, false) &&
                (layers->bodyScene & BROOK_DESKTOP_BODY_PRESENT);
            const uint32_t bodyTint = flattenBodies ? brook::WmCurrentPalette().launcher | 0xff000000u : 0;
            auto sink=[&](const brook::WmDesktopLayer& layer,uint64_t offset,uint64_t destination,uint64_t bytes){
                // Never let pixel output overwrite the request/metadata.
                if(destination<address+size && address<destination+bytes)return false;
                // Straight from the VFB pages to the caller unless the caret has to be drawn in.
                const bool flatten = flattenBodies && layer.glassBodyFlags && !layer.legacyOpaque;
                if(!flatten && (!layer.caretWidth || !layer.caretHeight)){
                    for(uint64_t done=0;done<bytes;){
                        const uint64_t at=offset+done,inPage=at&4095,n=4096-inPage<bytes-done?4096-inPage:bytes-done;
                        const auto* page=static_cast<const uint8_t*>(brook::UserMappingBufferPage(layer.backing,at/4096));
                        if(!page || !CopyToUser(destination+done,page+inPage,n))return false;
                        done+=n;
                    }
                    return true;
                }
                if(!brook::UserMappingBufferRead(layer.backing,offset,scratch,bytes))return false;
                if (flatten) {
                    auto* pixels = reinterpret_cast<uint32_t*>(scratch);
                    for (uint64_t i = 0; i < bytes / sizeof(uint32_t); ++i)
                        pixels[i] = brook_glass_body_opaque_pixel(pixels[i], bodyTint);
                }
                brook::DesktopInvertCaret(layer,offset,scratch,bytes);
                return CopyToUser(destination,scratch,bytes);
            };
            brook::DesktopCaptureCounters tally{};
            brook::DesktopLayerExportOptions options{};options.cullOccluded=cull;
            brook::CompositorBackdropInfo output{};
            if(brook::CompositorGetBackdropInfo(&output))options.copyLimit=brook::DesktopLayerCopyLimit(output.width,output.height);
            result=brook::ExportDesktopLayers(*layers,*wire,capture,sink,
                [tracked](const brook::WmDesktopLayers& current){
                    return tracked
                        ?brook::WmDesktopLayersCaptureCurrent(current)
                        :brook::WmDesktopLayersCurrent(current);
                },scratchBytes,static_cast<uint32_t>(a),static_cast<uint32_t>(b),&tally,options);
            if(!result && tally.calls){auto& g=brook::g_desktopCaptureStats;
                __atomic_add_fetch(&g.calls,tally.calls,__ATOMIC_RELAXED);__atomic_add_fetch(&g.keeps,tally.keeps,__ATOMIC_RELAXED);
                __atomic_add_fetch(&g.keepMisses,tally.keepMisses,__ATOMIC_RELAXED);__atomic_add_fetch(&g.captures,tally.captures,__ATOMIC_RELAXED);
                __atomic_add_fetch(&g.bytesCopied,tally.bytesCopied,__ATOMIC_RELAXED);__atomic_add_fetch(&g.bytesKept,tally.bytesKept,__ATOMIC_RELAXED);
                __atomic_add_fetch(&g.occluded,tally.occluded,__ATOMIC_RELAXED);__atomic_add_fetch(&g.bytesOccluded,tally.bytesOccluded,__ATOMIC_RELAXED);}
            // A rewrite began while the pixels were being copied: they may mix two frames.
            if(reading && !brook::WmCaptureReadersLeave(*layers,readers) && !result){
                __atomic_add_fetch(&brook::g_desktopCaptureStats.writerRaced,1,__ATOMIC_RELAXED);result=-EAGAIN;
            }
            bool adopted=false;
#if defined(BROOK_BDW_OFFSCREEN_RENDERER)
            if(!nv && !result && tracked){
                result=brook::BdwOffscreenRegisterScene(owner,layers,&wire->reserved);adopted=!result;
            }
#endif
            if (!result && sceneQuery) wire->reserved = layers->bodyScene;
            if(!result && !CopyToUser(address,wire,sizeof(*wire)))result=-EFAULT;
            if(!adopted)brook::WmReleaseDesktopLayers(layers);
            else layers=nullptr;
        }
    }
    kfree(scratch);kfree(layers);kfree(wire);return result;
#else
    (void)op;(void)address;(void)size;(void)a;(void)b;(void)c;return -ENODEV;
#endif
}

// 0xB06/0xB07: capability-based retained scenes. See gpu_scene_abi.h.
int64_t sys_brook_scene_create(uint64_t window,uint64_t abi,uint64_t flags,
                               uint64_t a,uint64_t b,uint64_t c)
{
    auto* proc=ProcessCurrent();if (!proc) return -ESRCH;
    KernelOperationGuard operation(proc);
    if (!window || window>WM_MAX_WINDOWS || abi!=SCENE_ABI_VERSION || flags || a || b || c) return -EINVAL;
    int error=0;auto* handle=SceneCreate(proc,static_cast<uint32_t>(window),&error);
    if (!handle) return error;
    FdEntry owned{};owned.type=FdType::CompositorScene;owned.handle=handle;owned.fdFlags=1;
    SceneHandleRef(handle); // FD publication owns a reference independently of this call.
    const int fd=FdPublishNew(proc,owned,0);
    if (fd<0) { SceneHandleUnref(handle);SceneHandleUnref(handle);return fd; }
    const bool activated=SceneActivate(handle);
    if (!activated) {
        // The published slot may already have been closed/reused by a sibling.
        // Retain the constructor handle while comparing, then pin the exact
        // slot so rollback cannot close an unrelated replacement descriptor.
        FdRef published(proc,fd);
        if (published && published->type==FdType::CompositorScene && published->handle==handle)
            CloseProcessFd(proc,fd);
        SceneHandleUnref(handle);return -116;
    }
    SceneHandleUnref(handle);
    return fd;
}
int64_t sys_brook_scene_ctl(uint64_t fd,uint64_t op,uint64_t arg,uint64_t size,
                            uint64_t flags,uint64_t reserved)
{
    auto* proc=ProcessCurrent();if (!proc) return -ESRCH;
    KernelOperationGuard operation(proc);
    if (fd>=MAX_FDS) return -EBADF;
    if (flags || reserved) return -EINVAL;
    FdRef ref(proc,static_cast<int>(fd));
    if (!ref || ref->type!=FdType::CompositorScene || !ref->handle) return -EBADF;
    auto* handle=static_cast<SceneHandle*>(ref->handle);
    if (op==SCENE_CTL_STATS) {
        if (size!=sizeof(SceneStatsDesc)) return -EINVAL;
        SceneStatsDesc stats{};SceneGetStats(handle,stats);
        return CopyToUser(arg,&stats,sizeof(stats))?0:-EFAULT;
    }
    if (op==SCENE_CTL_RELEASE) {
        if (size) return -EINVAL;
        return SceneRelease(handle,arg);
    }
    if (op==SCENE_CTL_UPLOAD) {
        if (size!=sizeof(SceneUploadDesc)) return -EINVAL;
        SceneUploadDesc desc{};if (!CopyFromUser(&desc,arg,sizeof(desc))) return -EFAULT;
        return SceneUpload(proc,handle,desc);
    }
    if (op==SCENE_CTL_CAPTURE) {
        if (size!=sizeof(SceneCaptureDesc)) return -EINVAL;
        SceneCaptureDesc desc{};if (!CopyFromUser(&desc,arg,sizeof(desc))) return -EFAULT;
        if (desc.reserved) return -EINVAL;
        FdRef drm(proc,desc.drmFd);
        if (!drm || drm->type!=FdType::DevDri || !drm->handle) return -EBADF;
        MappingBackingGuard lease;
        int32_t producer;uint32_t resource,format;
        {
            auto* context=static_cast<DrmCtx*>(drm->handle);DrmMappingGuard guard(context);
            auto* gem=DrmGemGet(context,desc.gem);
            if (!gem || gem->resource->owner->config.capsetId==4 || gem->resource->target!=2 || !GpuCaptureFormatSupported(gem->resource->format) ||
                desc.width>gem->resource->width || desc.height>gem->resource->height) return -EINVAL;
            auto* image=gem->resource;MappingBackingRef(image->lifetime);lease.value=image->lifetime;
            producer=image->owner->ctxId;resource=image->gres;format=image->format;
        }
        return SceneCapture(proc,handle,desc,lease.value,producer,resource,format);
    }
    if (op==SCENE_CTL_CAPTURE_DMABUF) {
        if(size!=sizeof(SceneDmabufCaptureDesc))return -EINVAL;
        SceneDmabufCaptureDesc desc{};if(!CopyFromUser(&desc,arg,sizeof(desc)))return -EFAULT;
        const BrookDmabufLayout layout{desc.width,desc.height,desc.fourcc,desc.stride,desc.offset,desc.flags,desc.modifier};
        FdRef drm(proc,desc.drmFd);
        if(!drm || drm->type!=FdType::DevDri || !drm->handle)return -EBADF;
        MappingBackingGuard lease;DrmResource* image=nullptr;
        {
            auto* context=static_cast<DrmCtx*>(drm->handle);DrmMappingGuard guard(context);
            auto* gem=DrmGemGet(context,desc.gem);if(!gem)return -EINVAL;
            image=gem->resource;
            if(!__atomic_load_n(&image->everExported,__ATOMIC_ACQUIRE))return -EINVAL;
            const bool venus=image->owner->config.capsetId==4;
            if(BrookDmabufValidate(&layout,image->size,!venus)!=BROOK_DMABUF_LAYOUT_OK)return -EINVAL;
            if(!venus && (image->target!=2 || desc.width!=image->width || desc.height!=image->height ||
               desc.stride!=image->stride || desc.offset ||
               !GpuCaptureViewSupported(image->format,desc.fourcc==BROOK_DMABUF_ARGB8888?1u:2u))) {
                SerialPrintf("drm: rejected image view: target=%u backing=%ux%u stride=%u format=%u view=%ux%u stride=%u fourcc=%x offset=%u\n",
                             image->target,image->width,image->height,image->stride,image->format,
                             desc.width,desc.height,desc.stride,desc.fourcc,desc.offset);
                return -EINVAL;
            }
            if(venus && (!image->hostBlob || !(image->blobFlags&2u)))return -EINVAL;
            MappingBackingRef(image->lifetime);lease.value=image->lifetime;
        }
        const bool venus=image->owner->config.capsetId==4;
        if(venus) {
            // Only the current frame's imported WRITE fence is evidence of
            // Venus queue completion. A prior capture or ring0 ack is not.
            KMutexLock(&image->reservationLock);
            const bool admitted=image->reservation.BeginCapture();
            KMutexUnlock(&image->reservationLock);
            if(!admitted)return -11; // EAGAIN, producer synchronization absent
        }
        const SceneCaptureDesc capture{desc.drmFd,desc.gem,desc.width,desc.height,
                                      desc.fourcc==BROOK_DMABUF_ARGB8888?1u:2u,0};
        // VirGL BGRA/BGRX values, distinct from the scene's alpha policy.
        const uint32_t format=venus?(desc.fourcc==BROOK_DMABUF_ARGB8888?1u:2u):image->format;
        return SceneCapture(proc,handle,capture,lease.value,image->owner->ctxId,image->gres,format,
                            venus?&layout:nullptr,venus?SceneCaptureSync{image,DrmCaptureComplete}:SceneCaptureSync{});
    }
    if (op==SCENE_CTL_CLONE) {
        if (size!=sizeof(SceneCloneDesc)) return -EINVAL;
        SceneCloneDesc desc{};if (!CopyFromUser(&desc,arg,sizeof(desc))) return -EFAULT;
        if (desc.reserved) return -EINVAL;
        if (desc.sourceFd<0 || static_cast<uint32_t>(desc.sourceFd)>=MAX_FDS) return -EBADF;
        FdRef source(proc,desc.sourceFd);
        if (!source || source->type!=FdType::CompositorScene || !source->handle) return -EBADF;
        return SceneClone(proc,handle,static_cast<SceneHandle*>(source->handle),desc.version);
    }
    if (op==SCENE_CTL_PRESENT) {
        if (size!=sizeof(ScenePresentDesc)) return -EINVAL;
        ScenePresentDesc desc{};if (!CopyFromUser(&desc,arg,sizeof(desc))) return -EFAULT;
        if (desc.reserved || desc.count>GPU_SCENE_MAX_LAYERS) return -EINVAL;
        auto* layers=static_cast<SceneLayerDesc*>(kmalloc(sizeof(SceneLayerDesc)*GPU_SCENE_MAX_LAYERS));
        if (!layers) return -ENOMEM;
        if (desc.count && !CopyFromUser(layers,desc.layers,sizeof(SceneLayerDesc)*desc.count)) {
            kfree(layers);return -EFAULT;
        }
        const int64_t result=ScenePresent(proc,handle,desc,layers);kfree(layers);return result;
    }
    return -EINVAL;
}

// Root-only completed-frame copy. The compositor lock never spans user memory
// faults, network I/O or filesystem I/O. Process incarnation prevents PID reuse
// from inheriting another process's capture; abandoned leases expire boundedly.
#if defined(BROOK_RTX_PAIRING_RUNTIME) && !defined(BROOK_RTX_PAIRING_INERT_FIXTURE)
// Settings: public pairing status, and a queued request for the protected
// local consent panel. Only physical input on that panel can start a worker.
int64_t sys_brook_debug_pairing_ui(uint64_t op,uint64_t buffer,uint64_t bytes,
                                   uint64_t unused0,uint64_t unused1,uint64_t unused2)
{
    if(unused0 || unused1 || unused2 || !buffer)return -EINVAL;
    if(op==BROOK_DEBUG_PAIRING_QUERY && bytes==sizeof(BrookDebugPairingUiStatus)) {
        const auto status=brook::RtxPairingRuntimeStatus();
        return CopyToUser(buffer,&status,sizeof(status))?0:-EFAULT;
    }
    if(op==BROOK_DEBUG_PAIRING_OPEN && bytes==sizeof(BrookDebugPairingUiRequest)) {
        BrookDebugPairingUiRequest request{};
        if(!CopyFromUser(&request,buffer,sizeof(request)))return -EFAULT;
        return brook::RtxPairingRuntimeOpen(request);
    }
    return -EINVAL;
}
#elif !defined(BROOK_RTX_PAIRING_RUNTIME)
// Generic (Dell) pairing desktop. Queries public fingerprints and queues a protected local confirmation.
// Only the native modal can approve the requested action.
int64_t sys_brook_debug_pairing_ui(uint64_t op, uint64_t buffer, uint64_t bytes,
                                    uint64_t unused0,uint64_t unused1,uint64_t unused2)
{
    if (unused0 || unused1 || unused2 || !buffer) return -EINVAL;
    if (op == BROOK_DEBUG_PAIRING_QUERY && bytes == sizeof(BrookDebugPairingUiStatus)) {
        const auto status=brook::DebugPairingUiStatus();
        return CopyToUser(buffer,&status,sizeof(status)) ? 0 : -EFAULT;
    }
    if (op == BROOK_DEBUG_PAIRING_OPEN && bytes == sizeof(BrookDebugPairingUiRequest)) {
        BrookDebugPairingUiRequest request{};
        if (!CopyFromUser(&request,buffer,sizeof(request))) return -EFAULT;
        return brook::DebugPairingOpen(request);
    }
    return -EINVAL;
}
#endif

int64_t sys_brook_debug_frame(uint64_t op,uint64_t token,uint64_t destination,uint64_t length,uint64_t offset,uint64_t reserved)
{
    auto* proc=ProcessCurrent();if(!proc)return -ESRCH;
    if(proc->euid!=0 || proc->userNamespace)return -EPERM;
    KernelOperationGuard operation(proc);
    if(reserved || token>0xffffffffULL)return -EINVAL;
    const uint64_t owner=proc->incarnation;
    if(op==0){
        if(token||destination||length||offset)return -EINVAL;
        const auto frame=CompositorRequestDebugFrame(owner);
        if(frame.state==DebugFrameState::Busy)return -16; // EBUSY
        return frame.token?int64_t(frame.token):-EIO;
    }
    if(op==1){
        if(offset || length!=sizeof(BrookDebugFrameInfo))return -EINVAL;
        const auto frame=CompositorDebugFrameStatus(uint32_t(token),owner);
        if(frame.state==DebugFrameState::Expired)return -116; // ESTALE
        BrookDebugFrameInfo info{frame.token,uint32_t(frame.state),frame.width,frame.height,frame.stride,
            BROOK_DEBUG_FRAME_BGRA8,uint64_t(frame.width)*frame.height*4,frame.tick,frame.epoch};
        return CopyToUser(destination,&info,sizeof(info))?0:-EFAULT;
    }
    if(op==4){
        if(offset || length!=sizeof(BrookDebugFrameInfoV2))return -EINVAL;
        const auto frame=CompositorDebugFrameStatus(uint32_t(token),owner);
        if(frame.state==DebugFrameState::Expired)return -116;
        BrookDebugFrameInfoV2 info{{frame.token,uint32_t(frame.state),frame.width,frame.height,frame.stride,
            BROOK_DEBUG_FRAME_BGRA8,uint64_t(frame.width)*frame.height*4,frame.tick,frame.epoch},frame.source,0};
        return CopyToUser(destination,&info,sizeof(info))?0:-EFAULT;
    }
    if(op==5){
        if(offset || length!=sizeof(BrookDebugFrameInfoV3))return -EINVAL;
        const auto frame=CompositorDebugFrameStatus(uint32_t(token),owner);
        if(frame.state==DebugFrameState::Expired)return -116;
        BrookDebugFrameInfoV3 info{{{frame.token,uint32_t(frame.state),frame.width,frame.height,frame.stride,
            BROOK_DEBUG_FRAME_BGRA8,uint64_t(frame.width)*frame.height*4,frame.tick,frame.epoch},frame.source,0},frame.presentationMode,0};
        return CopyToUser(destination,&info,sizeof(info))?0:-EFAULT;
    }
    if(op==BROOK_DEBUG_FRAME_REQUEST){
        if(token||offset||length!=sizeof(BrookDebugFrameRequest))return -EINVAL;
        BrookDebugFrameRequest request{};
        if(!CopyFromUser(&request,destination,sizeof(request)))return -EFAULT;
        constexpr uint32_t known = BROOK_DEBUG_FRAME_FLAG_CURSOR | BROOK_DEBUG_FRAME_FLAG_WINDOW_BUFFER |
                                   BROOK_DEBUG_FRAME_FLAG_WINDOW_CROP;
        const bool window = (request.flags & (BROOK_DEBUG_FRAME_FLAG_WINDOW_BUFFER | BROOK_DEBUG_FRAME_FLAG_WINDOW_CROP)) != 0;
        if (request.flags & BROOK_DEBUG_FRAME_FLAG_HEAD) {
            if (request.flags != BROOK_DEBUG_FRAME_FLAG_HEAD || request.window_id >= BROOK_DEBUG_FRAME_HEADS ||
                request.window_incarnation) return -EINVAL;
        } else if ((request.flags & ~known) ||
            ((request.flags & BROOK_DEBUG_FRAME_FLAG_WINDOW_BUFFER) && request.flags != BROOK_DEBUG_FRAME_FLAG_WINDOW_BUFFER) ||
            (window ? (!request.window_id || !request.window_incarnation) : (request.window_id || request.window_incarnation)))
            return -EINVAL;
        int error=0;
        const auto frame=CompositorRequestDebugFrameOptions(owner,request.flags,request.window_id,request.window_incarnation,&error);
        if(frame.state==DebugFrameState::Busy)return -16; // EBUSY
        if(error)return error;
        return frame.token?int64_t(frame.token):-EIO;
    }
    if(op==BROOK_DEBUG_FRAME_INFO_V4){
        if(offset || length!=sizeof(BrookDebugFrameInfoV4))return -EINVAL;
        const auto frame=CompositorDebugFrameStatus(uint32_t(token),owner);
        if(frame.state==DebugFrameState::Expired)return -116;
        BrookDebugFrameInfoV4 info{{{{frame.token,uint32_t(frame.state),frame.width,frame.height,frame.stride,
            BROOK_DEBUG_FRAME_BGRA8,uint64_t(frame.width)*frame.height*4,frame.tick,frame.epoch},frame.source,0},frame.presentationMode,frame.head},
            frame.plane,frame.planeSurface,frame.planeControl,frame.planeStride,frame.infoFlags,frame.windowId,
            frame.windowScale?frame.windowScale:1,frame.copyUs};
        return CopyToUser(destination,&info,sizeof(info))?0:-EFAULT;
    }
    if(op==2){
        if(!length || length>BROOK_DEBUG_FRAME_CHUNK)return -EINVAL;
        void* staged=kmalloc(uint32_t(length));if(!staged)return -ENOMEM;
        int64_t result=CompositorReadDebugFrame(uint32_t(token),owner,offset,staged,uint32_t(length));
        if(result>0 && !CopyToUser(destination,staged,uint32_t(result)))result=-EFAULT;
        kfree(staged);return result;
    }
    if(op==3){
        if(destination||length||offset)return -EINVAL;
        return CompositorReleaseDebugFrame(uint32_t(token),owner)?0:-116; // ESTALE
    }
    return -EINVAL;
}

// Experimental renderer overlay uses the immutable compositor-thread frame
// lease; it shares the single capture slot with root debug screenshots.
int64_t sys_brook_desktop_overlay(uint64_t op,uint64_t token,uint64_t destination,uint64_t length,uint64_t offset,uint64_t reserved)
{
    if (brook::SessionLocked()) return -13;
#if (defined(BROOK_BDW_OFFSCREEN_RENDERER) || defined(BROOK_NV_DISPLAY)) && !defined(BROOK_HOST_TEST)
    auto* proc=ProcessCurrent();if(!proc)return -ESRCH;
    KernelOperationGuard operation(proc);
    const uint64_t owner=proc->leaderIncarnation?proc->leaderIncarnation:proc->incarnation;
    const bool nv=DesktopNvCaptureOwner(proc,owner);
    if(!nv && !DesktopIntelRendererEnabled())return -ENODEV;
    // An old overlay lease can retain the private sheet even after it closes.
    // Keep this restriction armed for the boot once any pairing code is drawn.
    const bool trustedOverlay = nv || DesktopIntelCaptureOwner(proc,owner);
    if (WmPairingPrivacyArmed() && !trustedOverlay)
        return -13; // EACCES
    if(token>0xffffffffULL || (reserved &&
       (op!=BROOK_DESKTOP_OVERLAY_CURSOR ||
        (reserved!=BROOK_DESKTOP_CURSOR_PLANE_V1 && reserved!=BROOK_DESKTOP_CURSOR_PLANE_V2 &&
         reserved!=BROOK_DESKTOP_CURSOR_PLANE_V3))))return -EINVAL;
    if(op==0){
        if(token || destination || length || (offset & ~uint64_t(BROOK_DESKTOP_OVERLAY_NO_CURSOR)))return -EINVAL;
        const auto frame=CompositorRequestDebugFrame(owner,true,!(offset&BROOK_DESKTOP_OVERLAY_NO_CURSOR));
        if(frame.state==DebugFrameState::Busy)return -16;
        return frame.token?int64_t(frame.token):-EIO;
    }
    if(op==1){
        if(offset || length!=sizeof(BrookDebugFrameInfo))return -EINVAL;
        const auto frame=CompositorDebugFrameStatus(uint32_t(token),owner);
        if(frame.state==DebugFrameState::Expired)return -116;
        BrookDebugFrameInfo info{frame.token,uint32_t(frame.state),frame.width,frame.height,frame.stride,
            BROOK_DEBUG_FRAME_BGRA8,uint64_t(frame.width)*frame.height*4,frame.tick,frame.epoch};
        return CopyToUser(destination,&info,sizeof(info))?0:-EFAULT;
    }
    if(op==2){
        if(!length || length>BROOK_DEBUG_FRAME_CHUNK)return -EINVAL;
        void* staged=kmalloc(uint32_t(length));if(!staged)return -ENOMEM;
        int64_t result=CompositorReadDebugFrame(uint32_t(token),owner,offset,staged,uint32_t(length),trustedOverlay);
        if(result>0 && !CopyToUser(destination,staged,uint32_t(result)))result=-EFAULT;
        kfree(staged);return result;
    }
    if(op==3){
        if(destination || length || offset)return -EINVAL;
        return CompositorReleaseDebugFrame(uint32_t(token),owner)?0:-116;
    }
    if(op==4){
        if(offset || length!=sizeof(BrookDesktopOverlayBands))return -EINVAL;
        DesktopOverlayBands bands{};const int result=CompositorOverlayBands(uint32_t(token),owner,bands);
        if(result)return result;
        BrookDesktopOverlayBands info{};info.count=bands.count;
        for(uint32_t i=0;i<bands.count;++i)info.bands[i]={bands.bands[i].x,bands.bands[i].y,bands.bands[i].width,bands.bands[i].height};
        return CopyToUser(destination,&info,sizeof(info))?0:-EFAULT;
    }
    if(op==BROOK_DESKTOP_OVERLAY_BANDS_V2){
        if(offset || length!=sizeof(BrookDesktopOverlayBandsV2))return -EINVAL;
        DesktopOverlayBands bands{};const int result=CompositorOverlayBands(uint32_t(token),owner,bands);
        if(result)return result;
        BrookDesktopOverlayBandsV2 info{};info.bands.count=bands.count;info.opaque=bands.opaque;
        for(uint32_t i=0;i<bands.count;++i){
            info.bands.bands[i]={bands.bands[i].x,bands.bands[i].y,bands.bands[i].width,bands.bands[i].height};
            info.keys[i]=bands.keys[i];
        }
        return CopyToUser(destination,&info,sizeof(info))?0:-EFAULT;
    }
    if(op==BROOK_DESKTOP_OVERLAY_SURFACES){
        if(offset || (length!=sizeof(BrookDesktopOverlaySurfaces) &&
                      length!=sizeof(BrookDesktopOverlaySurfacesLegacy)))return -EINVAL;
        BrookDesktopOverlaySurfaces info{};const int result=CompositorOverlaySurfaces(uint32_t(token),owner,info);
        if(result)return result;
        if(length==sizeof(BrookDesktopOverlaySurfacesLegacy) && info.count>BROOK_DESKTOP_OVERLAY_LEGACY_SURFACES)
            return -75; // EOVERFLOW: legacy renderer uses the complete raster bands
        return CopyToUser(destination,&info,length)?0:-EFAULT;
    }
    if(op==BROOK_DESKTOP_OVERLAY_GENERATION){
        if(token || destination || length || offset)return -EINVAL;
        return int64_t(CompositorOverlayGeneration()&0x7fffffffffffffffULL);
    }
    if(op==BROOK_DESKTOP_OVERLAY_WAIT){
        if(length!=sizeof(BrookDesktopOverlayInfo) || offset>BROOK_DESKTOP_OVERLAY_WAIT_MAX_MS)return -EINVAL;
        DebugFrameSnapshot frame{};
        if(CompositorWaitDebugFrame(uint32_t(token),owner,uint32_t(offset),frame))return -116;
        BrookDesktopOverlayInfo info{};
        info.frame={frame.token,uint32_t(frame.state),frame.width,frame.height,frame.stride,
            BROOK_DEBUG_FRAME_BGRA8,uint64_t(frame.width)*frame.height*4,frame.tick,frame.epoch};
        info.generation=frame.state==DebugFrameState::Ready?frame.overlayGeneration:0;
        return CopyToUser(destination,&info,sizeof(info))?0:-EFAULT;
    }
    if(op==BROOK_DESKTOP_OVERLAY_CURSOR_PRESENTED){
        if(token || destination || length || !offset)return -EINVAL;
        brook::BdwCursorRendererPresented(owner,offset);
        return 0;
    }
    if(op==BROOK_DESKTOP_OVERLAY_CURSOR){
        if(token || (length!=sizeof(BrookDesktopOverlayCursor) && length!=sizeof(BrookDesktopOverlayCursorLarge) &&
                     length!=sizeof(BrookDesktopOverlayCursorFrame)))
            return -EINVAL;
        const auto deliver=[&](auto* cursor) -> int64_t {
            CursorMotionBatch timing{};
            CompositorOverlayCursor(*cursor,offset,nv && CursorTimingMode()?&timing:nullptr);
            bool suppress=false;
            const uint64_t epoch=nv?0:brook::BdwCursorRendererQuery(owner,reserved==BROOK_DESKTOP_CURSOR_PLANE_V3,suppress);
            if(suppress)cursor->visible=0;
            const uint64_t bytes=cursor->serial==offset?offsetof(BrookDesktopOverlayCursor,pixels):sizeof(*cursor);
            const bool copied = CopyToUser(destination,cursor,bytes);
            if (timing.motions) CursorTimingDelivered(timing, copied && cursor->visible);
            return copied?int64_t(epoch):-EFAULT;
        };
        static_assert(offsetof(BrookDesktopOverlayCursor,pixels)==offsetof(BrookDesktopOverlayCursorLarge,pixels));
        static_assert(offsetof(BrookDesktopOverlayCursor,pixels)==offsetof(BrookDesktopOverlayCursorFrame,pixels));
        void* cursor=kmalloc(length);
        if(!cursor)return -ENOMEM;
        const int64_t result=length==sizeof(BrookDesktopOverlayCursorFrame)
            ?deliver(static_cast<BrookDesktopOverlayCursorFrame*>(cursor))
            :length==sizeof(BrookDesktopOverlayCursorLarge)
            ?deliver(static_cast<BrookDesktopOverlayCursorLarge*>(cursor))
            :deliver(static_cast<BrookDesktopOverlayCursor*>(cursor));
        kfree(cursor);
        return result;
    }
    if(op==BROOK_DESKTOP_OVERLAY_READ_BAND){
        DesktopOverlayBands bands{};int result=CompositorOverlayBands(uint32_t(token),owner,bands);
        if(result)return result;
        if(offset>=bands.count)return -EINVAL;
        const auto frame=CompositorDebugFrameStatus(uint32_t(token),owner);
        if(frame.state!=DebugFrameState::Ready)return -116;
        const auto& band=bands.bands[offset];const uint64_t bytes=uint64_t(band.width)*band.height*4;
        if(!destination || !bytes || bytes!=length || bytes>64ull*1024*1024 || destination>~uint64_t{0}-bytes)return -EINVAL;
        if(!UserBufferWritable(destination,bytes))return -EFAULT;
        auto* scratch=static_cast<uint8_t*>(kmalloc(4096));if(!scratch)return -ENOMEM;
        int64_t failure=-EFAULT;
        const bool copied=DesktopOverlayPackedRead(band,frame.width,frame.height,4096,
            [&](uint64_t from,uint64_t to,uint32_t n){
                const int64_t read=CompositorReadDebugFrame(uint32_t(token),owner,from,scratch,n);
                if(read!=n){failure=read<0?read:-EIO;return false;}
                if(!CopyToUser(destination+to,scratch,n)){failure=-EFAULT;return false;}
                return true;
            });
        kfree(scratch);return copied?int64_t(bytes):failure;
    }
    return -EINVAL;
#else
    (void)op;(void)token;(void)destination;(void)length;(void)offset;(void)reserved;return -ENODEV;
#endif
}

} // namespace brook
