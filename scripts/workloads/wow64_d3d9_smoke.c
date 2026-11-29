/* PE32 D3D9 fixture for the new WoW64 path. No CRT is required. */
#define COBJMACROS
#include <windows.h>
#include <d3d9.h>

/* Required by the PE toolchain when the program uses floating-point values. */
int _fltused;

#define REQUIRE(condition, stage) do { if (!(condition)) { \
    report("D3D9_SMOKE_FAIL " stage "\n", sizeof("D3D9_SMOKE_FAIL " stage "\n") - 1); \
    ExitProcess(1); \
} } while (0)

static void report(const char *message, DWORD length)
{
    DWORD written;
    WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), message, length, &written, NULL);
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    return DefWindowProcA(window, message, wparam, lparam);
}

void mainCRTStartup(void)
{
    HINSTANCE instance = GetModuleHandleA(NULL);
    WNDCLASSA window_class = {0};
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = instance;
    window_class.lpszClassName = "BrookWoW64D3D9";
    REQUIRE(RegisterClassA(&window_class), "register-window");
    HWND window = CreateWindowExA(0, window_class.lpszClassName, "Brook D3D9 smoke",
                                  WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 400, 320,
                                  NULL, NULL, instance, NULL);
    REQUIRE(window, "create-window");

    IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
    REQUIRE(d3d, "Direct3DCreate9");
    D3DPRESENT_PARAMETERS params = {0};
    params.BackBufferWidth = 320;
    params.BackBufferHeight = 240;
    params.BackBufferFormat = D3DFMT_X8R8G8B8;
    params.SwapEffect = D3DSWAPEFFECT_DISCARD;
    params.hDeviceWindow = window;
    params.Windowed = TRUE;
    params.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    IDirect3DDevice9 *device = NULL;
    REQUIRE(SUCCEEDED(IDirect3D9_CreateDevice(d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
                                              D3DCREATE_HARDWARE_VERTEXPROCESSING, &params, &device)),
            "create-device");
    const struct { float x, y, z, rhw; DWORD color; } triangle[] = {
        { 40,  36, 0, 1, 0xff00ff00 },
        {160, 210, 0, 1, 0xff00ff00 },
        {280,  36, 0, 1, 0xff00ff00 },
    };
    REQUIRE(SUCCEEDED(IDirect3DDevice9_SetRenderState(device, D3DRS_CULLMODE, D3DCULL_NONE)), "cull");
    REQUIRE(SUCCEEDED(IDirect3DDevice9_SetRenderState(device, D3DRS_LIGHTING, FALSE)), "lighting");
    REQUIRE(SUCCEEDED(IDirect3DDevice9_SetFVF(device, D3DFVF_XYZRHW | D3DFVF_DIFFUSE)), "vertex-format");
    REQUIRE(SUCCEEDED(IDirect3DDevice9_Clear(device, 0, NULL, D3DCLEAR_TARGET, 0xff0000ff, 1, 0)),
            "clear");
    REQUIRE(SUCCEEDED(IDirect3DDevice9_BeginScene(device)), "begin-scene");
    REQUIRE(SUCCEEDED(IDirect3DDevice9_DrawPrimitiveUP(device, D3DPT_TRIANGLELIST, 1,
                                                      triangle, sizeof(triangle[0]))), "draw");
    REQUIRE(SUCCEEDED(IDirect3DDevice9_EndScene(device)), "end-scene");

    IDirect3DSurface9 *target = NULL, *readback = NULL;
    REQUIRE(SUCCEEDED(IDirect3DDevice9_GetRenderTarget(device, 0, &target)), "render-target");
    REQUIRE(SUCCEEDED(IDirect3DDevice9_CreateOffscreenPlainSurface(device, 320, 240,
                       D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &readback, NULL)), "readback-surface");
    REQUIRE(SUCCEEDED(IDirect3DDevice9_GetRenderTargetData(device, target, readback)), "readback-copy");
    D3DLOCKED_RECT pixels;
    REQUIRE(SUCCEEDED(IDirect3DSurface9_LockRect(readback, &pixels, NULL, D3DLOCK_READONLY)),
            "readback-lock");
    DWORD inside = ((const DWORD *)((const BYTE *)pixels.pBits + 100 * pixels.Pitch))[160];
    DWORD outside = ((const DWORD *)pixels.pBits)[0];
    REQUIRE((inside & 0xffffff) == 0x00ff00 && (outside & 0xffffff) == 0x0000ff,
            "readback-colors");
    REQUIRE(SUCCEEDED(IDirect3DSurface9_UnlockRect(readback)), "readback-unlock");
    REQUIRE(SUCCEEDED(IDirect3DDevice9_Present(device, NULL, NULL, NULL, NULL)), "present");
    IDirect3DSurface9_Release(readback);
    IDirect3DSurface9_Release(target);
    IDirect3DDevice9_Release(device);
    IDirect3D9_Release(d3d);
    DestroyWindow(window);
    static const char passed[] = "D3D9_SMOKE_PASS readback=green-on-blue present=ok\n";
    report(passed, sizeof(passed) - 1);
    ExitProcess(0);
}
