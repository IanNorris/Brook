#pragma once
#include <stdint.h>
#include "../../shared/desktop_layers_abi.h"
// App-driven present policy for the desktop renderer (BROOK_DESKTOP_POLICY_*
// bits, reported by BROOK_DESKTOP_FOCUS_QUERY). RAM only: set by the
// "desktop present ..." debug commands and reset at boot. Boot default
// (Ian, 19 Nov): app-driven cadence on, direct scanout shadow (counters
// only). Rollback: "desktop present app off" or BROOK_RENDER_APP_PRESENT=0.
namespace brook {
extern uint32_t g_desktopPresentPolicy,g_desktopPresentDeferUs;
inline uint32_t DesktopPresentPolicy(){return __atomic_load_n(&g_desktopPresentPolicy,__ATOMIC_ACQUIRE);}
inline void DesktopPresentPolicySet(uint32_t policy){__atomic_store_n(&g_desktopPresentPolicy,policy,__ATOMIC_RELEASE);}
inline uint32_t DesktopPresentDeferUs(){return __atomic_load_n(&g_desktopPresentDeferUs,__ATOMIC_ACQUIRE);}
inline void DesktopPresentDeferSet(uint32_t us){__atomic_store_n(&g_desktopPresentDeferUs,us,__ATOMIC_RELEASE);}
inline bool DesktopPresentLightEnabled(){return (DesktopPresentPolicy()&BROOK_DESKTOP_POLICY_FULLSCREEN_LIGHT)!=0;}
inline void DesktopPresentLightSet(bool on){
    if(on)__atomic_fetch_or(&g_desktopPresentPolicy,BROOK_DESKTOP_POLICY_FULLSCREEN_LIGHT,__ATOMIC_ACQ_REL);
    else __atomic_fetch_and(&g_desktopPresentPolicy,~BROOK_DESKTOP_POLICY_FULLSCREEN_LIGHT,__ATOMIC_ACQ_REL);
}
// Light present counters (`desktop present light status`): kernel side of the
// fullscreen copy (each copy is synchronous: the syscall returns once the CE
// finished, which also bounds how long the game buffer is held).
// Busy (EAGAIN) is a retry, not a failure: T34 counted 81.6k of them, the
// renderer polling a full head every 1 ms, as "copy_failures".
inline constexpr uint32_t DesktopLightSiblingChecks=8;   // NvGlassSiblingCheck::Count, nv_glass_light.h
inline constexpr uint64_t DesktopLightSlowCopyNs=4000000;   // a copy over 4 ms costs a whole display frame of slack
struct DesktopLightStats {
    uint64_t copies, copyFailures, copyNs, copyMaxNs;   // FULLSCREEN_*_COPY handoffs
    uint64_t siblingPresents, siblingFailures;          // FULLSCREEN_COPY_SIBLING handoffs
    int64_t lastCopyError, lastSiblingError;
    uint64_t copyBusy, siblingBusy, copySlow;
    // Sibling-head checks that did not pass, by NvGlassSiblingCheck: [0] for
    // the copy's check of the other heads, [1] for a sibling present's check
    // of the skipped (copied) head.
    uint64_t siblingCheck[2][DesktopLightSiblingChecks];
};
extern DesktopLightStats g_desktopLightStats;
inline void DesktopLightNoteSiblingCheck(bool siblingPresent,uint32_t check){
    if(check<DesktopLightSiblingChecks)
        __atomic_fetch_add(&g_desktopLightStats.siblingCheck[siblingPresent][check],1,__ATOMIC_RELAXED);
}
inline void DesktopLightNoteCopy(int64_t result,uint64_t ns){
    auto& s=g_desktopLightStats;
    if(result==-11){__atomic_fetch_add(&s.copyBusy,1,__ATOMIC_RELAXED);return;}
    if(result){__atomic_fetch_add(&s.copyFailures,1,__ATOMIC_RELAXED);__atomic_store_n(&s.lastCopyError,result,__ATOMIC_RELAXED);return;}
    __atomic_fetch_add(&s.copies,1,__ATOMIC_RELAXED);__atomic_fetch_add(&s.copyNs,ns,__ATOMIC_RELAXED);
    if(ns>DesktopLightSlowCopyNs)__atomic_fetch_add(&s.copySlow,1,__ATOMIC_RELAXED);
    uint64_t seen=__atomic_load_n(&s.copyMaxNs,__ATOMIC_RELAXED);
    while(ns>seen && !__atomic_compare_exchange_n(&s.copyMaxNs,&seen,ns,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)){}
}
inline void DesktopLightNoteSibling(int64_t result){
    auto& s=g_desktopLightStats;
    if(result==-11)__atomic_fetch_add(&s.siblingBusy,1,__ATOMIC_RELAXED);
    else if(result){__atomic_fetch_add(&s.siblingFailures,1,__ATOMIC_RELAXED);__atomic_store_n(&s.lastSiblingError,result,__ATOMIC_RELAXED);}
    else __atomic_fetch_add(&s.siblingPresents,1,__ATOMIC_RELAXED);
}
}
