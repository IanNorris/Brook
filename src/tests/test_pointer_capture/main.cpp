#include <cstdio>
#include <cstdlib>
#include "../../kernel/src/window.cpp"
namespace brook { void NvLayerDetach(uint32_t, uint64_t) {} }   // zero-copy step 2 layer table (nv_layer.cpp) is not linked here
#include "../../kernel/src/chrome_raster.cpp"
#include "../../kernel/src/chrome_frame.cpp"
#include "../../kernel/src/chrome_shell.cpp"

// Real window lifecycle, input rings and capture entry points. No renderer or
// device is mocked into claiming physical capture; that remains a VM gate.
namespace {
unsigned lockDepth=0;
uint64_t sequence=10,drops=0,managedPrimary=0;
int32_t mouseX=100,mouseY=100;
uint8_t mouseButtons=0;
#define CHECK(x) do { if(!(x)) { std::fprintf(stderr,"POINTER_CAPTURE %d: %s\n",__LINE__,#x);std::abort(); } } while(0)
}
namespace brook {
extern "C" void SerialPuts(const char*) {}
extern "C" void SerialPrintf(const char*,...) {}
void KMutexLock(KMutex*) { CHECK(lockDepth++==0); }
void KMutexUnlock(KMutex*) { CHECK(lockDepth--==1); }
extern "C" void CompositorWake() {}
void CompositorMarkDirty() {}
uint64_t CompositorSceneRevision() { return 1; }
void CompositorMarkSceneChanged() { CompositorMarkDirty(); }
// The dock's work-area reflow is reachable from window destruction.
extern "C" void CompositorGetPhysDims(uint32_t* w,uint32_t* h) { if(w)*w=1024;if(h)*h=768; }
// Multi-output D0: the framebuffer is the one output.
void CompositorGetOutputs(OutputLayout& out) {
    out=OutputLayout{};uint32_t w=0,h=0;CompositorGetPhysDims(&w,&h);
    if(!w||!h)return;
    out.count=1;out.outputs[0].connected=out.outputs[0].enabled=true;out.outputs[0].w=w;out.outputs[0].h=h;
}
bool CompositorGetOutputRect(uint32_t index,OutputRect* rect) {
    OutputLayout l;CompositorGetOutputs(l);if(!l.enabled(index))return false;if(rect)*rect=l.rect(index);return true;
}
OutputRect CompositorPrimaryOutputRect() { OutputLayout l;CompositorGetOutputs(l);return l.rect(0); }
bool DisplayIdleSet(uint32_t) { return true; }
TerminalResizeResult TerminalResizeForProcess(uint16_t,uint64_t,uint32_t,uint32_t) { return TerminalResizeResult::NotOwned; }
extern "C" void MouseGetPosition(int32_t* x,int32_t* y) { *x=mouseX;*y=mouseY; }
extern "C" void MouseSetPosition(int32_t x,int32_t y) { mouseX=x;mouseY=y; }
extern "C" uint8_t MouseGetButtons() { return mouseButtons; }
extern "C" uint64_t InputNextSequence(bool dropped) { if(dropped)++drops;return ++sequence; }
uint64_t InputLatestSequence() { return sequence; }
uint64_t InputDroppedEvents() { return drops; }
bool InputManagedPrimaryHeld(uint64_t press) { return press && managedPrimary==press; }
Process* ProcessCurrent() { return nullptr; }
int64_t UserMappingRemoveBacking(Process*,AddressSpaceState*,MappingBacking*) { std::abort(); }
void MappingBackingUnref(MappingBacking* p) { CHECK(!p); }
void AddressSpaceUnref(AddressSpaceState* p) { CHECK(!p); }
void CompositorRetireVfb(CompositorVfbAllocation* p) { CHECK(!p); }
}
extern "C" void KernelPanic(const char*,...) { std::abort(); }

int main() {
    using namespace brook;
    auto* owner=static_cast<Process*>(std::calloc(1,sizeof(Process)));
    auto* stranger=static_cast<Process*>(std::calloc(1,sizeof(Process)));
    CHECK(owner && stranger);owner->pid=7;stranger->pid=8;
    g_wmActive=true;
    uint32_t pixel=0;
    int slot=WmCreateWindow(owner,0,0,640,480,"Capture",1,true);
    CHECK(slot>=0);auto* w=&g_windows[slot];const uint32_t id=w->wmId;
    CHECK(WmPointerCapture(owner,id,1,0)==-11); // Not mapped.
    w->vfb=&pixel;
    CHECK(WmPointerCapture(stranger,id,1,0)==-2);
    CHECK(WmPointerCapture(owner,id,1,1)==-22);
    CHECK(WmPointerCapture(owner,id,3,0)==0);
    CHECK(WmPointerCapture(owner,id,4,0)==0 && WmPointerCapture(owner,id,4,1)==-22);
    CHECK(WmPointerCapture(owner,id,5,0)==-22);
    CHECK(WmPointerCapture(owner,id,1,0)==-11); // Pointer not over its content yet.
    WmPointerSetHover(slot);
    int64_t lease=WmPointerCapture(owner,id,1,0);
    CHECK(lease>0 && WmPointerCaptureActive());
    CHECK(WmPointerCapture(owner,id,0,lease)==lease);
    CHECK(WmPointerCapture(owner,id,2,lease+1)==-116 && WmPointerCaptureActive());
    Window::WmInputEvent queue[256]{};
    WmInputPop(w,queue,256); // Initial focus event.
    InputEvent event{};event.type=InputEventType::MouseRelativeMove;
    event.deltaX=1000;event.deltaY=-800;event.sequence=sequence;
    CHECK(WmRouteCapturedPointer(event) && WmInputPop(w,queue,256)==0); // Before grant.
    event.sequence=++sequence;
    CHECK(WmRouteCapturedPointer(event));
    event.type=InputEventType::MouseButtonDown;event.scanCode=0;event.sequence=++sequence;
    CHECK(WmRouteCapturedPointer(event));
    event.type=InputEventType::MouseRelativeMove;event.deltaX=-123;event.deltaY=321;event.sequence=++sequence;
    CHECK(WmRouteCapturedPointer(event));
    CHECK(WmInputPop(w,queue,256)==3);
    CHECK(queue[0].type==6 && queue[0].x==1000 && queue[0].y==-800);
    CHECK(queue[1].type==3 && queue[2].type==6 && queue[2].x==-123 && queue[2].y==321);
    for(unsigned i=0;i<3;++i)CHECK(queue[i].reserved==lease);
    event.deltaX=1000000;event.deltaY=-999999;event.sequence=++sequence;
    CHECK(WmRouteCapturedPointer(event));
    unsigned count=WmInputPop(w,queue,256);CHECK(count>1);
    int64_t x=0,y=0;
    for(unsigned i=0;i<count;++i) { CHECK(queue[i].type==6 && queue[i].reserved==lease);x+=queue[i].x;y+=queue[i].y; }
    CHECK(x==1000000 && y==-999999); // No int16 wrapping or last-position overwrite.
    event.type=InputEventType::MouseMove;event.sequence=++sequence;
    CHECK(WmRouteCapturedPointer(event) && !WmInputPop(w,queue,256)); // Absolute motion suppressed.
    w->fineScroll=true;
    InputEvent scroll{};
    scroll.type=InputEventType::MouseScroll;
    scroll.scrollFlags=BROOK_WM_SCROLL_FINGER;
    scroll.deltaY=42;
    scroll.sequence=++sequence;
    CHECK(WmRouteCapturedPointer(scroll) && !WmInputPop(w,queue,256));
    scroll.scrollFlags|=BROOK_WM_SCROLL_END;
    scroll.deltaY=0;
    scroll.sequence=++sequence;
    CHECK(WmRouteCapturedPointer(scroll) && !WmInputPop(w,queue,256));
    scroll.scrollFlags=BROOK_WM_SCROLL_FINGER;
    scroll.scanCode=1;
    scroll.deltaY=42;
    scroll.sequence=++sequence;
    CHECK(WmRouteCapturedPointer(scroll) && WmInputPop(w,queue,256)==1);
    CHECK(queue[0].scanCode==1 && queue[0].modifiers==0 && queue[0].reserved==lease);
    // Already-published capture-era events must not hit the next window;
    // a button held across revocation remains quarantined through physical up.
    InputEvent queuedMove{};queuedMove.type=InputEventType::MouseRelativeMove;
    queuedMove.deltaX=44;queuedMove.sequence=++sequence;
    InputEvent queuedUp{};queuedUp.type=InputEventType::MouseButtonUp;
    queuedUp.sequence=++sequence;mouseButtons=1;
    mouseX=1919;mouseY=1079;
    CHECK(WmPointerCapture(owner,id,2,lease)==0 && !WmPointerCaptureActive());
    CHECK(mouseX==100 && mouseY==100);
    CHECK(WmPointerSuppressedButtons()==1);
    CHECK(WmRouteCapturedPointer(queuedMove) && WmRouteCapturedPointer(queuedUp));
    CHECK(!WmInputPop(w,queue,256));
    CHECK(WmPointerCapture(owner,id,1,0)==-11);
    InputEvent held{};held.type=InputEventType::MouseButtonDown;held.sequence=++sequence;
    CHECK(WmRouteCapturedPointer(held));
    held.type=InputEventType::MouseButtonUp;held.sequence=++sequence;mouseButtons=0;
    CHECK(WmRouteCapturedPointer(held) && !WmPointerSuppressedButtons());

    // Physical Up can precede draining its event. Refresh must not let that
    // unmatched release reach a new client, even when published after cutoff.
    lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);mouseButtons=1;
    CHECK(WmPointerCapture(owner,id,2,lease)==0);
    held.type=InputEventType::MouseButtonUp;held.sequence=++sequence;mouseButtons=0;
    WmPointerCaptureRefresh();CHECK(!WmPointerSuppressedButtons());
    CHECK(WmRouteCapturedPointer(held));
    held.sequence=++sequence;CHECK(WmRouteCapturedPointer(held)); // Delayed publication.
    const auto rearm=WmPointerCapture(owner,id,3,0);
    held.type=InputEventType::MouseButtonDown;held.sequence=++sequence;
    CHECK(!WmRouteCapturedPointer(held));
    // A raw press (taskbar, launcher, chrome) is not engagement; only WM
    // delivery to this window's client area is.
    CHECK(WmPointerCapture(owner,id,3,0)==rearm);
    WmPointerEngage(slot);CHECK(WmPointerCapture(owner,id,3,0)==rearm+1);
    held.type=InputEventType::MouseButtonUp;held.sequence=++sequence;
    CHECK(!WmRouteCapturedPointer(held)); // New pair remains intact.
    CHECK(WmPointerCapture(owner,id,3,0)==rearm+1);
    // A genuinely dropped Up also permits reacquisition; its tombstone must
    // not eat the release belonging to the next, fresh press.
    lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);mouseButtons=1;
    CHECK(WmPointerCapture(owner,id,2,lease)==0);mouseButtons=0;
    WmPointerCaptureRefresh();CHECK(!WmPointerSuppressedButtons());
    held.type=InputEventType::MouseButtonDown;held.sequence=++sequence;
    CHECK(!WmRouteCapturedPointer(held));
    held.type=InputEventType::MouseButtonUp;held.sequence=++sequence;
    CHECK(!WmRouteCapturedPointer(held));

    const auto first=lease;lease=WmPointerCapture(owner,id,1,0);CHECK(lease>first);
    CHECK(!WmPointerCapture(owner,id,0,first));
    CHECK(WmPointerCapture(owner,id,2,first)==-116 && WmPointerCaptureActive());
    const int other=WmCreateWindow(owner,20,20,320,240,"Other",1,true);
    CHECK(other>=0 && !WmPointerCaptureActive() && !WmPointerCapture(owner,id,0,0));
    CHECK(WmPointerCapture(owner,id,1,0)==-11);
    // Focus loss was a WM revoke: refocusing alone does not re-engage.
    WmSetFocus(slot);CHECK(WmPointerCapture(owner,id,1,0)==-11);
    WmPointerEngage(slot);lease=WmPointerCapture(owner,id,1,0);CHECK(lease>first);
    WmMinimizeWindow(slot);CHECK(!WmPointerCaptureActive());
    WmRestoreWindow(slot);CHECK(WmPointerCapture(owner,id,1,0)==-11);
    WmPointerEngage(slot);lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);
    WmDestroyWindowById(owner,id);CHECK(!WmPointerCaptureActive());
    slot=WmCreateWindow(owner,0,0,640,480,"Reused",1,true);w=&g_windows[slot];
    CHECK(w->wmId==id);w->vfb=&pixel;
    CHECK(!w->pointerDisengaged && WmPointerCapture(owner,id,3,0)==0);
    CHECK(WmPointerCapture(owner,id,1,0)==-11); // Hover named the dead incarnation.
    WmPointerSetHover(slot);
    const auto fresh=WmPointerCapture(owner,id,1,0);CHECK(fresh>lease);
    CHECK(WmPointerCapture(owner,id,2,lease)==-116 && WmPointerCaptureActive());
    WmInputPop(w,queue,256);
    event={};event.type=InputEventType::MouseButtonDown;
    for(unsigned i=0;i<255;++i)CHECK(WmInputPush(w,event,0,0));
    event.type=InputEventType::MouseRelativeMove;event.deltaX=1;event.sequence=++sequence;
    CHECK(WmRouteCapturedPointer(event) && !WmPointerCaptureActive()); // Queue loss revokes.
    CHECK(WmInputPop(w,queue,256)==255);
    WmPointerEngage(slot);lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);
    InputDevice device{};
    event.type=InputEventType::MouseRelativeMove;event.deltaX=123;event.deltaY=-45;
    for(unsigned i=0;i<INPUT_RING_SIZE;++i)InputDevicePush(&device,event);
    CHECK(drops==1);WmPointerCaptureRefresh();CHECK(!WmPointerCaptureActive());
    uint64_t last=0;count=0;
    while(InputDevicePop(&device,&event)) {
        CHECK(event.sequence>last && event.deltaX==123 && event.deltaY==-45);
        last=event.sequence;++count;
    }
    CHECK(count==INPUT_RING_SIZE-1);
    WmPointerEngage(slot);lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);
    event={};event.type=InputEventType::KeyPress;event.scanCode=1;
    CHECK(!WmRouteCapturedPointer(event)); // Ordinary Escape remains app input.
    event.modifiers=INPUT_MOD_CTRL|INPUT_MOD_ALT;
    CHECK(WmRouteCapturedPointer(event) && !WmPointerCaptureActive());
    CHECK(WmRouteCapturedPointer(event)); // Key-repeat Escape is quarantined too.
    event.type=InputEventType::KeyRelease;CHECK(WmRouteCapturedPointer(event));
    CHECK(!WmRouteCapturedPointer(event));
    // Super-key release: the provider's lease query fails, the pointer returns
    // to its anchor, and re-locking needs a fresh physical click in content.
    CHECK(WmPointerCapture(owner,id,1,0)==-11); // Ctrl+Alt+Esc disengaged it.
    WmPointerEngage(slot);
    mouseX=100;mouseY=100;lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);
    mouseX=5;mouseY=6;
    const auto beforeUser=WmPointerCapture(owner,id,3,0);
    CHECK(WmPointerCaptureReleaseByUser() && !WmPointerCaptureActive());
    CHECK(!WmPointerCaptureReleaseByUser()); // Idempotent when nothing is captured.
    CHECK(!WmPointerCapture(owner,id,0,lease) && WmPointerCapture(owner,id,2,lease)==-116);
    CHECK(mouseX==100 && mouseY==100 && WmPointerCapture(owner,id,3,0)==beforeUser);
    CHECK(w->pointerDisengaged);
    // Ian's Dell report: Super, the launcher opens, the pointer crosses the
    // taskbar and clicks there; the still-focused game must not re-lock.
    g_launcherOpen=true;WmPointerSetHover(-1);
    held.type=InputEventType::MouseButtonDown;held.scanCode=0;held.sequence=++sequence;
    CHECK(!WmRouteCapturedPointer(held) && WmPointerCapture(owner,id,3,0)==beforeUser);
    held.type=InputEventType::MouseButtonUp;held.sequence=++sequence;
    CHECK(!WmRouteCapturedPointer(held));
    CHECK(WmPointerCapture(owner,id,1,0)==-11); // Launcher open.
    g_launcherOpen=false;
    CHECK(WmPointerCapture(owner,id,1,0)==-11); // Over the taskbar, still disengaged.
    WmPointerSetHover(slot);
    CHECK(WmPointerCapture(owner,id,1,0)==-11); // Hovering content is not a click.
    g_volumePopupOpen=true;WmPointerSetHover(-1);
    CHECK(WmPointerCapture(owner,id,1,0)==-11); // Volume popup/mute button usable.
    g_volumePopupOpen=false;
    // Clicking the game's content re-engages; the lock can then activate.
    WmPointerSetHover(slot);WmPointerEngage(slot);
    CHECK(WmPointerCapture(owner,id,3,0)==beforeUser+1 && !w->pointerDisengaged);
    lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);
    // An open launcher or volume popup revokes a live lease too.
    g_launcherOpen=true;WmPointerCaptureRefresh();CHECK(!WmPointerCaptureActive() && w->pointerDisengaged);
    g_launcherOpen=false;CHECK(WmPointerCapture(owner,id,1,0)==-11);
    WmPointerEngage(slot);lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);
    g_volumePopupOpen=true;WmPointerCaptureRefresh();CHECK(!WmPointerCaptureActive());
    g_volumePopupOpen=false;WmPointerEngage(slot);
    // Engaged but hovering a shell surface or another window: no lock.
    WmPointerSetHover(-1);CHECK(WmPointerCapture(owner,id,1,0)==-11);
    WmPointerSetHover(other);CHECK(WmPointerCapture(owner,id,1,0)==-11);
    // Another window's content click does not re-engage this one.
    lease=(WmPointerSetHover(slot),WmPointerCapture(owner,id,1,0));CHECK(lease>0);
    const auto engaged=WmPointerCapture(owner,id,3,0);
    CHECK(WmPointerCaptureReleaseByUser());WmPointerEngage(other);
    CHECK(WmPointerCapture(owner,id,3,0)==engaged && WmPointerCapture(owner,id,1,0)==-11);
    // The provider's own release (client unlocks) is not a revoke.
    WmPointerEngage(slot);lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);
    CHECK(WmPointerCapture(owner,id,2,lease)==0 && !w->pointerDisengaged);
    lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);
    // Alt+Tab away and back (Windows semantics): the deliberate activation
    // re-engages and waives hover; the grant warps into the content centre.
    const int32_t centreX=w->clientX()+w->clientW/2,centreY=w->clientY()+w->clientH/2;
    WmSetFocus(other);CHECK(!WmPointerCaptureActive() && w->pointerDisengaged);
    WmPointerSetHover(other);mouseX=30;mouseY=30; // Pointer over the other window.
    WmPointerActivate(slot);CHECK(WmPointerCapture(owner,id,4,0)==0); // Not focused: no-op.
    WmSetFocus(slot);CHECK(WmPointerCapture(owner,id,1,0)==-11); // Plain refocus.
    auto serial=WmPointerCapture(owner,id,3,0);
    WmPointerActivate(slot);
    CHECK(!w->pointerDisengaged && WmPointerCapture(owner,id,3,0)==serial+1 && WmPointerCapture(owner,id,4,0)==1);
    lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0 && WmPointerCaptureActive());
    CHECK(mouseX==centreX && mouseY==centreY && WmPointerCapture(owner,id,4,0)==0); // Consumed.
    CHECK(WmPointerCaptureReleaseByUser() && mouseX==centreX && mouseY==centreY);
    // Super leaves it focused-but-disengaged: taskbar hover never grabs.
    WmPointerSetHover(-1);CHECK(WmPointerCapture(owner,id,1,0)==-11 && !WmPointerCapture(owner,id,4,0));
    // Taskbar-button activation: the activating press is still held, so the
    // grant waits for its release and the click never reaches the game.
    WmSetFocus(other);mouseButtons=1;WmSetFocus(slot);WmPointerActivate(slot);
    CHECK(WmPointerCapture(owner,id,4,0)==1 && WmPointerCapture(owner,id,1,0)==-11);
    WmPointerSetHover(-1); // Still on the taskbar: the waiver survives.
    mouseButtons=0;lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);
    CHECK(WmPointerCaptureReleaseByUser());
    WmPointerSetHover(-1); // The user then moves back onto the taskbar.
    // Cancellations: Super, moving to another target, launcher, volume popup,
    // focus change and minimise all drop a pending activation.
    WmSetFocus(other);WmSetFocus(slot);WmPointerActivate(slot);
    CHECK(WmPointerCaptureReleaseByUser()==false && !WmPointerCapture(owner,id,4,0));
    CHECK(WmPointerCapture(owner,id,1,0)==-11); // Engaged, but over the taskbar.
    WmSetFocus(other);WmSetFocus(slot);WmPointerActivate(slot);
    WmPointerSetHover(other);CHECK(!WmPointerCapture(owner,id,4,0) && WmPointerCapture(owner,id,1,0)==-11);
    WmPointerSetHover(-1);WmSetFocus(other);WmSetFocus(slot);WmPointerActivate(slot);
    g_launcherOpen=true;CHECK(WmPointerCapture(owner,id,1,0)==-11);g_launcherOpen=false;
    CHECK(!WmPointerCapture(owner,id,4,0) && WmPointerCapture(owner,id,1,0)==-11);
    WmSetFocus(other);WmSetFocus(slot);WmPointerActivate(slot);
    g_volumePopupOpen=true;CHECK(WmPointerCapture(owner,id,1,0)==-11);g_volumePopupOpen=false;
    CHECK(!WmPointerCapture(owner,id,4,0));
    WmPointerActivate(slot);WmSetFocus(other);CHECK(!WmPointerCapture(owner,id,4,0));
    WmSetFocus(slot);WmPointerActivate(slot);WmMinimizeWindow(slot);CHECK(!WmPointerCapture(owner,id,4,0));
    WmRestoreWindow(slot);CHECK(WmPointerCapture(owner,id,1,0)==-11);
    // Restore from the taskbar is an activation too; then back to normal.
    WmPointerActivate(slot);lease=WmPointerCapture(owner,id,1,0);CHECK(lease>0);
    mouseButtons=1;
    event={};event.type=InputEventType::MouseRelativeMove;event.sequence=++sequence;
    { VfbGuard guard;SetWmActiveLocked(false); }
    CHECK(!WmPointerCaptureActive() && !g_wmActive); // No further input/query needed.
    CHECK(WmRouteCapturedPointer(event)); // Legacy drain uses the same filter.
    held.type=InputEventType::MouseButtonUp;held.sequence=++sequence;mouseButtons=0;
    WmPointerCaptureRefresh();CHECK(WmRouteCapturedPointer(held));
    held.sequence=++sequence;CHECK(WmRouteCapturedPointer(held));
    held.type=InputEventType::MouseButtonDown;held.sequence=++sequence;
    CHECK(!WmRouteCapturedPointer(held));
    held.type=InputEventType::MouseButtonUp;held.sequence=++sequence;
    CHECK(!WmRouteCapturedPointer(held));
    { VfbGuard guard;SetWmActiveLocked(true); }
    WmPointerEngage(slot);
    g_nextPointerCaptureToken=0xffffffffu;
    CHECK(WmPointerCapture(owner,id,1,0)==-75 && !WmPointerCaptureActive());

    InputDevice input{};
    InputEvent press{},queuedRelease{};
    press.type=InputEventType::MouseButtonDown;press.origin=InputOrigin::Synthetic;
    queuedRelease.type=InputEventType::MouseButtonUp;queuedRelease.origin=InputOrigin::Synthetic;
    CHECK(InputDevicePush(&input,press,&managedPrimary) && InputDevicePop(&input,&press));
    CHECK(!WmPointerEngage(slot,&press)); // Provider did not opt in.
    w->dragRoute=true;
    CHECK(!WmRoutePointerDrag(press,slot,centreX,centreY));
    auto dragToken=WmPointerEngage(slot,&press);
    CHECK(dragToken && !mouseButtons && InputManagedPrimaryHeld(press.sequence));
    CHECK(WmPointerDrag(stranger,id,BROOK_WM_DRAG_BEGIN,dragToken,nullptr)==-2);
    const auto incarnation=w->creationIdentity;
    ++w->creationIdentity;
    CHECK(WmPointerDrag(owner,id,BROOK_WM_DRAG_BEGIN,dragToken,nullptr)==-11);
    w->creationIdentity=incarnation;
    CHECK(InputDevicePush(&input,queuedRelease,&managedPrimary));
    CHECK(!InputManagedPrimaryHeld(press.sequence));
    // The release was published, but deliberately never passed to the WM.
    CHECK(WmPointerDrag(owner,id,BROOK_WM_DRAG_BEGIN,dragToken,nullptr)==-11);
    CHECK(InputDevicePop(&input,&queuedRelease));
    CHECK(!WmRoutePointerDrag(queuedRelease,slot,centreX,centreY));
    CHECK(InputDevicePush(&input,press,&managedPrimary) && InputDevicePop(&input,&press));
    CHECK(!WmRoutePointerDrag(press,slot,centreX,centreY));
    dragToken=WmPointerEngage(slot,&press);
    CHECK(WmPointerDrag(owner,id,BROOK_WM_DRAG_BEGIN,dragToken,nullptr)==0);
    CHECK(WmPointerDrag(owner,id,BROOK_WM_DRAG_BEGIN,dragToken,nullptr)==-11);
    CHECK(InputDevicePush(&input,queuedRelease,&managedPrimary) && InputDevicePop(&input,&queuedRelease));
    const int icon=CreateWindowLocked(owner,centreX-10,centreY-10,30,30,"Drag icon",1,false);
    CHECK(icon>=0);
    CHECK(WmHitTest(centreX,centreY).windowIndex==icon); // Ordinary popup still intercepts.
    g_windows[icon].pointerTransparent=true;
    CHECK(WmHitTest(centreX,centreY).windowIndex==slot);
    CHECK(WmRoutePointerDrag(queuedRelease,WmHitTest(centreX,centreY).windowIndex,centreX,centreY));
    WmDestroyWindow(icon);
    BrookWmDragSample sample{};
    CHECK(WmPointerDrag(owner,id,BROOK_WM_DRAG_SAMPLE,dragToken,&sample)==0);
    CHECK(sample.state==BROOK_WM_DRAG_RELEASED && sample.target==id);
    CHECK(WmPointerDrag(owner,id,BROOK_WM_DRAG_END,dragToken,nullptr)==0);

    press.origin=InputOrigin::LocalDevice;
    WmRoutePointerDrag(press,slot,centreX,centreY);
    dragToken=WmPointerEngage(slot,&press);
    CHECK(WmPointerDrag(owner,id,BROOK_WM_DRAG_BEGIN,dragToken,nullptr)==-11);
    mouseButtons=1;
    CHECK(WmPointerDrag(owner,id,BROOK_WM_DRAG_BEGIN,dragToken,nullptr)==0);
    CHECK(WmRoutePointerDrag(queuedRelease,slot,centreX,centreY)); // Wrong origin cancels.
    CHECK(WmPointerDrag(owner,id,BROOK_WM_DRAG_SAMPLE,dragToken,&sample)==-116);
    mouseButtons=0;
    std::puts("POINTER_DRAG_PRESS PASS managed held sequence, pre-BEGIN queued release, provider and incarnation, physical held bit, wrong-origin release");
    w->vfb=nullptr;WmDestroyWindowById(owner,id);WmDestroyWindow(other);
    std::free(owner);std::free(stranger);CHECK(!lockDepth);
    std::puts("POINTER_CAPTURE PASS: ownership, ordering, signed totals, focus/death/reuse, overflow, emergency and Super release, re-engage by content click or Alt+Tab/taskbar activation (hover waived, click withheld), no lock over shell surfaces");
}
