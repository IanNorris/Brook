// H-01/H-02: Brook input and WM syscalls must reach user memory only through
// the checked copies. Real handlers from syscall_brook_system.cpp and
// syscall_brook_wm.cpp; the window manager underneath is a fake.
#include "harness.h"
#include "syscall_brook_system.cpp"
#include "syscall_brook_wm.cpp"
#include "pid_namespace.h"
#include "user_namespace.h"
#include "chrome_shell_wire.h"
#include "chrome_raster.h"
#include "system_notification.h"

using namespace harness;
namespace {
struct FakeWm {
    bool exists=false;
    bool fineScroll=false;
    bool captureExcluded=false;
    bool pointerTransparent=false;
    bool incompleteTitle=false;
    uint32_t policyTitleLength=0;
    unsigned creates=0,destroys=0,titles=0,resizes=0,decorationChanges=0;
    BrookCaptionStrip captionStrip{};
    char title[64]{};
    brook::Window::WmInputEvent queue[300]{};
    uint32_t head=0,tail=0;
    void Reset() { *this=FakeWm{}; }
    void Push(uint32_t n) { for(uint32_t i=0;i<n;++i) { queue[head].type=static_cast<uint8_t>(i+1);queue[head].x=static_cast<int16_t>(i);++head; } }
} g_wm;
uint32_t g_inputPopped;
}

extern "C" void MouseGetPosition(int32_t* x,int32_t* y) { *x=100;*y=50; }
namespace brook {
static bool g_listWindows; // false: an unauthorized call must never reach enumeration
static bool g_compositorSawUserPointer;
uint32_t CompositorGetWindows(Process*,WmWindowDesc* out,uint32_t) {
    CHECK(g_listWindows);
    if(!g_listWindows)return 0;
    g_compositorSawUserPointer|=InArena(reinterpret_cast<uint64_t>(out),1,Access::None);
    out->wmId=9;out->title[0]='t'; // the rest must read as zero, not old heap bytes
    return 1;
}
uint64_t CompositorScanoutMap(Process*,ScanoutMapResult* out) {
    g_compositorSawUserPointer|=InArena(reinterpret_cast<uint64_t>(out),1,Access::None);
    out->userAddr=0x10000;out->width=640;return out->userAddr;
}
void CompositorSnapshotPhysDims(uint32_t* width,uint32_t* height) { *width=640;*height=480; }
OutputRect CompositorPrimaryOutputRect() { return {}; }
// Reached only by shell service requests other than Register.
bool SystemNotificationsEnabled() { return false; }
uint32_t SystemNoticePublish(const SystemNotice&) { return 0; }
bool SystemNoticeResult(uint32_t,int32_t&) { return false; }
bool WmGetTaskbarMedia() { return false; }
const ChromeFontSet& ChromeFontsForScale(uint32_t) { static const ChromeFontSet fonts{};return fonts; }
void ChromeRobotReadBatch(const ChromeStyle&,DesktopRect,const RobotWorkerView&,const RobotComposer&,
                          char (&)[RobotActionBytes],const BrookDebugPairingUiStatus&) {}
uint64_t CompositorMapWindowVfb(Process*,uint32_t) {
    CHECK(false); // An unauthorized call must never create an alias.
    return 0;
}
WmCreateWindowResult WmCreateWindowForProcess(Process*,uint16_t,uint16_t,const char* title,bool,bool,bool fineScroll,bool captureExcluded,bool,bool pointerTransparent) {
    ++g_wm.creates;g_wm.exists=true;g_wm.fineScroll=fineScroll;g_wm.captureExcluded=captureExcluded;
    g_wm.pointerTransparent=pointerTransparent;
    if(title)for(int i=0;i<64;++i)g_wm.title[i]=title[i];
    WmCreateWindowResult result{};result.wmId=3;result.vfbStride=4096;
    result.vfbUser=reinterpret_cast<void*>(0x40000000);return result;
}
void WmSetClientSideDecoration(int,bool,bool,uint16_t,uint16_t,uint16_t,uint32_t,const BrookCaptionStrip* strip) {
    ++g_wm.decorationChanges;
    g_wm.captionStrip = strip ? *strip : BrookCaptionStrip{};
}
void WmDestroyWindowById(Process*,uint32_t) { ++g_wm.destroys;g_wm.exists=false; }
void WmSetTitleById(Process*,uint32_t,const char* title,bool incomplete) {
    ++g_wm.titles;g_wm.policyTitleLength=strlen(title);g_wm.incompleteTitle=incomplete;
    for(int i=0;i<63;++i)g_wm.title[i]=title[i];
    g_wm.title[63]=0;
}
int WmResizeVfbForProcess(Process*,uint32_t wmId,uint16_t,uint16_t,WmCreateWindowResult* out) {
    ++g_wm.resizes;out->wmId=wmId;out->vfbStride=8192;out->vfbUser=reinterpret_cast<void*>(0x50000000);return 0;
}
Window* WmFindWindowById(Process*,uint32_t) { return g_wm.exists?reinterpret_cast<Window*>(&g_wm):nullptr; }
// Only the pre-fix handler drains the window directly.
__attribute__((weak)) uint32_t WmInputPop(Window*,Window::WmInputEvent* out,uint32_t max) {
    uint32_t n=0;while(n<max && g_wm.tail!=g_wm.head)out[n++]=g_wm.queue[g_wm.tail++];
    return n;
}
int WmInputPopById(Process*,uint32_t,Window::WmInputEvent* out,uint32_t max) {
    if(!g_wm.exists)return -2;
    uint32_t n=0;while(n<max && g_wm.tail!=g_wm.head)out[n++]=g_wm.queue[g_wm.tail++];
    return static_cast<int>(n);
}
volatile uint64_t g_profOpenCount,g_profMmapCount,g_profFaultCount,g_profCacheHit,g_profCacheMiss,g_profPreloadPages;
volatile uint64_t g_blockCacheHits,g_blockCacheMisses;
}

static void PushInput(brook::Process* proc,uint32_t n) {
    for(uint32_t i=0;i<n;++i) {
        brook::InputEvent event{};event.type=brook::InputEventType::KeyPress;event.scanCode=static_cast<uint8_t>(i+1);
        brook::ProcessInputPush(proc,event);
    }
}
static uint32_t QueuedInput(brook::Process* proc) {
    return (proc->inputHead+brook::Process::INPUT_QUEUE_SIZE-proc->inputTail)%brook::Process::INPUT_QUEUE_SIZE;
}

static void InputPop() {
    Reset();ResetProcess();auto* proc=CurrentProcess();
    PushInput(proc,5);
    // Kernel destination: refused, nothing written, no event lost.
    CHECK(brook::sys_brook_input_pop(g_kernel.Address(),4,0,0,0,0)==-brook::EFAULT);
    CHECK(g_kernel.Intact());
    CHECK(QueuedInput(proc)==5);
    // A buffer whose tail is unmapped is refused before popping.
    Protect(PageSize,PageSize,Access::None);
    CHECK(brook::sys_brook_input_pop(UserAddress(PageSize-32),4,0,0,0,0)==-brook::EFAULT);
    CHECK(QueuedInput(proc)==5);
    // Read-only destination is not writable.
    Protect(2*PageSize,PageSize,Access::Read);
    CHECK(brook::sys_brook_input_pop(UserAddress(2*PageSize),4,0,0,0,0)==-brook::EFAULT);
    CHECK(QueuedInput(proc)==5);
    // A valid buffer receives the encoded events.
    const uint64_t out=UserAddress(4*PageSize);
    CHECK(brook::sys_brook_input_pop(out,8,0,0,0,0)==5);
    auto* bytes=reinterpret_cast<const uint8_t*>(out);
    CHECK(bytes[0]==static_cast<uint8_t>(brook::InputEventType::KeyPress) && bytes[1]==1);
    CHECK(bytes[4*16+1]==5);
    CHECK(QueuedInput(proc)==0);
    // More events than one staging batch.
    PushInput(proc,40);
    CHECK(brook::sys_brook_input_pop(out,256,0,0,0,0)==40);
    CHECK(bytes[39*16+1]==40);
}

static void CreateWindow() {
    Reset();ResetProcess();g_wm.Reset();
    const uint64_t out=UserAddress(0),title=UserAddress(PageSize);
    // Kernel title pointer: no window, nothing disclosed.
    CHECK(brook::sys_brook_wm_create_window(64,64,g_kernel.Address(),out,0,0)==-brook::EFAULT);
    CHECK(g_wm.creates==0);
    // Kernel result pointer: refused before creating a window.
    CHECK(brook::sys_brook_wm_create_window(64,64,0,g_kernel.Address(),0,0)==-brook::EFAULT);
    CHECK(g_kernel.Intact());
    CHECK(g_wm.creates==0);
    // A valid call writes the result.
    __builtin_memcpy(reinterpret_cast<void*>(title),"term",5);
    CHECK(brook::sys_brook_wm_create_window(64,64,title,out,0,0)==0);
    CHECK(g_wm.creates==1 && g_wm.exists);
    CHECK(brook::StrEq(g_wm.title,"term"));
    struct { uint32_t id,stride;uint64_t user; } result{};
    __builtin_memcpy(&result,reinterpret_cast<void*>(out),sizeof(result));
    CHECK(result.id==3 && result.stride==4096 && result.user==0x40000000);
    CHECK(!g_wm.fineScroll);
    CHECK(brook::sys_brook_wm_create_window(64,64,title,out,BROOK_WM_CREATE_FLAG_FINE_SCROLL,0)==0);
    CHECK(g_wm.fineScroll);
    CHECK(brook::sys_brook_wm_create_window(64,64,title,out,BROOK_WM_CREATE_FLAG_CAPTURE_EXCLUDED,0)==0);
    CHECK(g_wm.captureExcluded);
    CHECK(brook::sys_brook_wm_create_window(64,64,title,out,128,0)==-brook::EINVAL);
    constexpr auto transparent=BROOK_WM_CREATE_FLAG_POINTER_TRANSPARENT;
    CHECK(brook::sys_brook_wm_create_window(64,64,title,out,transparent,0)==-brook::EINVAL);
    CHECK(brook::sys_brook_wm_create_window(64,64,title,out,transparent|2u,0)==0);
    CHECK(g_wm.pointerTransparent && g_wm.creates==4);
}

static void SetTitle() {
    Reset();ResetProcess();g_wm.Reset();g_wm.exists=true;
    CHECK(brook::sys_brook_wm_set_title(3,g_kernel.Address(),0,0,0,0)==-brook::EFAULT);
    CHECK(g_wm.titles==0);
    // A title running into an unmapped page faults rather than reading on.
    Protect(PageSize,PageSize,Access::None);
    char* edge=reinterpret_cast<char*>(UserAddress(PageSize-4));
    __builtin_memcpy(edge,"abcd",4);
    CHECK(brook::sys_brook_wm_set_title(3,UserAddress(PageSize-4),0,0,0,0)==-brook::EFAULT);
    CHECK(g_wm.titles==0);
    // 63, 64 and 65 byte titles keep at most 63 bytes, always terminated.
    const uint32_t lengths[]={63u,64u,65u};
    for(uint32_t length:lengths) {
        char* text=reinterpret_cast<char*>(UserAddress(2*PageSize));
        for(uint32_t i=0;i<length;++i)text[i]='a'+static_cast<char>(i%26);
        text[length]=0;
        CHECK(brook::sys_brook_wm_set_title(3,UserAddress(2*PageSize),0,0,0,0)==0);
        uint32_t stored=0;while(stored<64 && g_wm.title[stored])++stored;
        CHECK(stored==63 && g_wm.policyTitleLength==length && !g_wm.incompleteTitle);
    }
}

static void PopInput() {
    Reset();ResetProcess();g_wm.Reset();g_wm.exists=true;g_wm.Push(10);
    CHECK(brook::sys_brook_wm_pop_input(3,g_kernel.Address(),10,0,0,0)==-brook::EFAULT);
    CHECK(g_kernel.Intact());
    CHECK(g_wm.head-g_wm.tail==10);
    const uint64_t out=UserAddress(0);
    CHECK(brook::sys_brook_wm_pop_input(3,out,4,0,0,0)==4);
    CHECK(reinterpret_cast<const brook::Window::WmInputEvent*>(out)[3].type==4);
    // More events than one staging batch.
    g_wm.Push(200);
    CHECK(brook::sys_brook_wm_pop_input(3,out,256,0,0,0)==206);
    g_wm.exists=false;
    CHECK(brook::sys_brook_wm_pop_input(3,out,4,0,0,0)==-brook::ENOENT);
}

static void ResizeVfb() {
    Reset();ResetProcess();g_wm.Reset();g_wm.exists=true;
    CHECK(brook::sys_brook_wm_resize_vfb(3,32,32,g_kernel.Address(),0,0)==-brook::EFAULT);
    CHECK(g_kernel.Intact());
    CHECK(g_wm.resizes==0);
    CHECK(brook::sys_brook_wm_resize_vfb(3,32,32,UserAddress(0),0,0)==0);
    CHECK(reinterpret_cast<const uint32_t*>(UserAddress(0))[1]==8192);
}

static void RejectWindowCapture() {
    Reset();ResetProcess();
    auto* proc=CurrentProcess();
    const uint64_t out=UserAddress(0);
    auto* bytes=reinterpret_cast<uint8_t*>(out);
    __builtin_memset(bytes,0xa5,sizeof(brook::WmWindowDesc));
    const auto denied=[&] {
        CHECK(brook::sys_brook_wm_get_windows(out,1,0,0,0,0)==-brook::EPERM);
        CHECK(brook::sys_brook_wm_get_windows(g_kernel.Address(),1,0,0,0,0)==-brook::EPERM);
        CHECK(brook::sys_brook_wm_map_window_vfb(3,0,0,0,0,0)==-brook::EPERM);
        for(unsigned i=0;i<sizeof(brook::WmWindowDesc);++i)CHECK(bytes[i]==0xa5);
        CHECK(g_kernel.Intact());
    };

    proc->euid=brook::DesktopUid;
    denied();

    // The expected executable spelling alone is not ownership of the service.
    proc->euid=0;
    __builtin_memcpy(proc->exePath,"/boot/CWSHELL.ELF",sizeof("/boot/CWSHELL.ELF"));
    denied();

    brook::Process parent{};
    brook::UserNamespace user{};
    proc->userNamespace=&user;
    CHECK(!brook::ProcessPidPrepareChild(proc,&parent,true));
    CHECK(brook::ProcessPidPublish(proc,true));
    CHECK(brook::ProcessVisibleTid(proc,brook::ProcessPidView(proc))==1);
    denied();
    brook::ProcessPidRelease(proc);
    proc->userNamespace=nullptr;
}

// Results of the window calls go through the checked copy, and the compositor
// fills kernel memory only.
static void CompositorResults() {
    constexpr uint64_t PatternBytes=sizeof(brook::WmWindowDesc)*2;
    const auto begin=[&] {
        Reset();ResetProcess();
        __builtin_memcpy(CurrentProcess()->exePath,"/boot/CWSHELL.ELF",sizeof("/boot/CWSHELL.ELF"));
        __builtin_memset(reinterpret_cast<void*>(UserAddress(0)),0x5a,PatternBytes);
        brook::g_compositorSawUserPointer=false;
    };
    const auto untouched=[&] {
        for(uint64_t i=0;i<PatternBytes;++i)if(reinterpret_cast<const uint8_t*>(UserAddress(0))[i]!=0x5a)return false;
        return true;
    };
    const uint64_t out=UserAddress(0);
    using Call=int64_t (*)(uint64_t);
    const Call calls[]={
        [](uint64_t address) { return brook::sys_brook_wm_get_screen_info(address,0,0,0,0,0); },
        [](uint64_t address) { return brook::sys_brook_wm_scanout_map(address,0,0,0,0,0); },
        [](uint64_t address) { return brook::sys_brook_wm_get_windows(address,2,0,0,0,0); },
    };
    begin();
    CHECK(brook::ShellServiceSyscallInvoke(uint64_t(brook::ShellServiceOp::Register),0,0,
                                     brook::ShellServiceVersion,brook::ShellSchemaHash,0)==0);
    brook::g_listWindows=true;
    for(const Call call:calls) {
        begin();
        CHECK(call(g_kernel.Address())==-brook::EFAULT && g_kernel.Intact());
        g_raceUnmapAfterCheck=true;
        CHECK(call(out)==-brook::EFAULT);
        CHECK(g_racedUnmaps && untouched() && !brook::g_compositorSawUserPointer);
    }
    begin();
    CHECK(calls[0](out)==0 && reinterpret_cast<const uint32_t*>(out)[0]==640 && reinterpret_cast<const uint32_t*>(out)[1]==480);
    begin();
    CHECK(calls[1](out)==0 && reinterpret_cast<const brook::ScanoutMapResult*>(out)->userAddr==0x10000);
    begin();
    CHECK(calls[2](out)==1);
    const auto* windows=reinterpret_cast<const brook::WmWindowDesc*>(out);
    CHECK(windows[0].wmId==9 && windows[0].title[0]=='t');
    for(unsigned i=1;i<sizeof(windows[0].title);++i)CHECK(!windows[0].title[i]);
    CHECK(windows[1].wmId==0x5a5a5a5a); // only the filled entries are copied
    brook::g_listWindows=false;
}

static void CaptionStripCopy() {
    Reset(); ResetProcess(); g_wm.Reset(); g_wm.exists = true;
    constexpr uint32_t style = brook::DesktopCaptionStyleValid | 0xddddu;
    const uint64_t user = UserAddress(0);
    auto* strip = reinterpret_cast<BrookCaptionStrip*>(user);
    strip->count = 2;
    strip->rgb[0] = 0xf9f8f8;
    CHECK(brook::sys_brook_wm_set_decoration_mode(3,3,0,2,style,user) == 3);
    CHECK(g_wm.decorationChanges == 1 && g_wm.captionStrip.rgb[0] == 0xf9f8f8);
    CHECK(brook::sys_brook_wm_set_decoration_mode(3,3,0,2,style,g_kernel.Address()) == -brook::EFAULT);
    CHECK(brook::sys_brook_wm_set_decoration_mode(3,3,0,1,style,user) == -brook::EINVAL);
    CHECK(g_wm.decorationChanges == 1);
    // Legacy mode ignores the sixth argument, which older callers omitted.
    CHECK(brook::sys_brook_wm_set_decoration_mode(3,2,0,2,style,g_kernel.Address()) == 2);
    CHECK(g_wm.decorationChanges == 2 && g_wm.captionStrip.count == 0);
}

// The crash writer's entry becomes an IRETQ target: any number that IRETQ
// itself faults on must be refused, or a later crash stops the kernel.
static void CrashEntryMustBeAUserAddress() {
    Reset();ResetProcess();auto* proc=CurrentProcess();
    const uint64_t refused[]={0,0x1000,0x0000800000000000ULL,0x1000000000000001ULL,0xffff800000000000ULL,~uint64_t{0}};
    for(uint64_t entry:refused) {
        CHECK(brook::sys_brook_set_crash_entry(entry,0,0,0,0,0)==-brook::EINVAL);
        CHECK(proc->crashEntry==0);
    }
    CHECK(brook::sys_brook_set_crash_entry(0x401000,0,0,0,0,0)==0);
    CHECK(proc->crashEntry==0x401000);
    CHECK(brook::sys_brook_set_crash_entry(0x402000,0,0,0,0,0)==-brook::EINVAL); // one shot
}

void RunInputWmTests() {
    CrashEntryMustBeAUserAddress();
    CaptionStripCopy();
    InputPop();
    CreateWindow();
    RejectWindowCapture();
    CompositorResults(); // registers a shell; after the refusals above
    SetTitle();
    PopInput();
    ResizeVfb();
}
