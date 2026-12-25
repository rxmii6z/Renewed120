// Renewed120 - high frame rate for GTA San Andreas 1.0 US.
//
// - Direct3D9: the monitor's refresh rate instead of 60 Hz, borderless window, precise frame cap.
// - Logic/render split: the game is simulated LogicHz times per second, the frames in between show a blend of the last
//   two states (interp.cpp), with fixes for the systems that assumed one drawn frame per simulated one.
// - Developer menu and optional telemetry.
//
// The few D3D9 declarations needed are repeated here: no DirectX SDK required.
#include <windows.h>
#include <intrin.h>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cmath>
#include <initializer_list>
#include <utility>
#include <vector>
#include <mmsystem.h>
#include "telemetry.h"
#include "interp.h"
#pragma comment(lib, "winmm.lib")

namespace {

// ---- minimal D3D9 ABI (x86, all fields are 4 bytes) -------------------------------------
struct PresentParams {
    UINT BackBufferWidth, BackBufferHeight;
    UINT BackBufferFormat;
    UINT BackBufferCount;
    UINT MultiSampleType;
    DWORD MultiSampleQuality;
    UINT SwapEffect;
    HWND hDeviceWindow;
    BOOL Windowed;
    BOOL EnableAutoDepthStencil;
    UINT AutoDepthStencilFormat;
    DWORD Flags;
    UINT FullScreen_RefreshRateInHz;
    UINT PresentationInterval;
};
static_assert(sizeof(PresentParams) == 56, "D3DPRESENT_PARAMETERS must be 56 bytes on x86");

struct DisplayMode { UINT Width, Height, RefreshRate, Format; };

constexpr UINT D3DFMT_X8R8G8B8 = 22;
constexpr UINT D3D_SDK_VERSION = 32;
constexpr int VT_GetAdapterModeCount = 6;
constexpr int VT_EnumAdapterModes    = 7;
constexpr int VT_GetAdapterDisplayMode = 8;
constexpr int VT_CreateDevice = 16;  // IDirect3D9
constexpr int VT_Reset        = 16;  // IDirect3DDevice9
constexpr int VT_Present      = 17;  // IDirect3DDevice9

using GetModeCountFn = UINT(WINAPI*)(void*, UINT, UINT);
using EnumModesFn    = HRESULT(WINAPI*)(void*, UINT, UINT, UINT, DisplayMode*);
using GetDispModeFn  = HRESULT(WINAPI*)(void*, UINT, DisplayMode*);
using CreateDeviceFn = HRESULT(WINAPI*)(void*, UINT, UINT, HWND, DWORD, PresentParams*, void**);
using ResetFn        = HRESULT(WINAPI*)(void*, PresentParams*);
using PresentFn      = HRESULT(WINAPI*)(void*, const RECT*, const RECT*, HWND, const void*);

CreateDeviceFn g_origCreateDevice = nullptr;
ResetFn        g_origReset = nullptr;
PresentFn      g_origPresent = nullptr;
bool           g_fixRefresh = true;
bool           g_telemetry = false;
int            g_fpsCap = 0;      // effective render cap (0 = none)
int            g_fpsCapSetting = 0;   // ini/menu value: -1 = off, 0 = auto (monitor refresh rate), > 0 = fixed
void*          g_d3d = nullptr;       // our own IDirect3D9, used only to query modes
int            g_forceHz = 0;
bool           g_vsync = false;    // wait for the monitor's refresh at each Present (no tearing)
int            g_monitorHz = 60;
int            g_windowMode = 1;   // 0 = exclusive fullscreen, 1 = borderless windowed fullscreen
int            g_backW = 1920, g_backH = 1080;
unsigned       g_presentCount = 0;
bool           g_log = true;
wchar_t        g_logPath[MAX_PATH];
HMODULE        g_self;

void Log(const char* fmt, ...) {
    if (!g_log) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_logPath, L"a") != 0 || !f) return;
    va_list a; va_start(a, fmt); vfprintf(f, fmt, a); va_end(a);
    fputc('\n', f); fclose(f);
}

// Current refresh rate of the monitor showing the game window (primary monitor if none yet).
int MonitorHz(HWND wnd) {
    MONITORINFOEXW mi{}; mi.cbSize = sizeof(mi);
    HMONITOR mon = MonitorFromWindow(wnd, MONITOR_DEFAULTTOPRIMARY);
    DEVMODEW dev{}; dev.dmSize = sizeof(dev);
    const wchar_t* name = (mon && GetMonitorInfoW(mon, &mi)) ? mi.szDevice : nullptr;
    if (!EnumDisplaySettingsW(name, ENUM_CURRENT_SETTINGS, &dev) || dev.dmDisplayFrequency <= 1) return 60;   // 0/1 = "hardware default"
    return int(dev.dmDisplayFrequency);
}
HWND g_gameWnd = nullptr;
void ApplyFpsCap(HWND wnd) {
    const int before = g_fpsCap;
    g_monitorHz = MonitorHz(wnd);
    g_fpsCap = g_fpsCapSetting > 0 ? g_fpsCapSetting : (g_fpsCapSetting == 0 && !g_vsync ? g_monitorHz : 0);   // auto + VSync: VSync paces
    if (g_vsync && g_fpsCap >= g_monitorHz) g_fpsCap = 0;   // VSync already holds that rate: two pacers would fight
    if (g_fpsCap != before) Log("render cap: %d fps (setting %d)", g_fpsCap, g_fpsCapSetting);
}

void** VTable(void* obj) { return *reinterpret_cast<void***>(obj); }

bool PatchVTable(void* obj, int index, void* hook, void** orig) {
    void** slot = &VTable(obj)[index];
    if (*slot == hook) return true;  // already hooked (shared vtable)
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    *orig = *slot;
    *slot = hook;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

// Pick the refresh rate to request for this fullscreen mode. Returns 0 to leave it untouched.
UINT ChooseHz(UINT adapter, const PresentParams* pp) {
    UINT want = static_cast<UINT>(g_forceHz);
    if (!want) {
        DisplayMode dm{};
        if (reinterpret_cast<GetDispModeFn>(VTable(g_d3d)[VT_GetAdapterDisplayMode])(g_d3d, adapter, &dm) == 0)
            want = dm.RefreshRate;
        if (!want) {
            DEVMODEW dev{}; dev.dmSize = sizeof(dev);
            if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dev)) want = dev.dmDisplayFrequency;
        }
    }
    if (want <= 1) return 0;  // 0/1 = "hardware default"

    // Make sure the adapter exposes this exact resolution+rate, otherwise CreateDevice fails.
    const UINT fmt = pp->BackBufferFormat ? pp->BackBufferFormat : D3DFMT_X8R8G8B8;
    const UINT count = reinterpret_cast<GetModeCountFn>(VTable(g_d3d)[VT_GetAdapterModeCount])(g_d3d, adapter, fmt);
    auto enumModes = reinterpret_cast<EnumModesFn>(VTable(g_d3d)[VT_EnumAdapterModes]);
    UINT best = 0;
    for (UINT i = 0; i < count; ++i) {
        DisplayMode m{};
        if (enumModes(g_d3d, adapter, fmt, i, &m) != 0) continue;
        if (m.Width != pp->BackBufferWidth || m.Height != pp->BackBufferHeight) continue;
        if (m.RefreshRate == want) return want;
        if (m.RefreshRate < want && m.RefreshRate > best) best = m.RefreshRate;
    }
    Log("  %ux%u@%uHz not offered by adapter, falling back to %uHz",
        pp->BackBufferWidth, pp->BackBufferHeight, want, best);
    return best;  // 0 = no usable mode found, keep the game's value
}

// Borderless: the game asks for exclusive fullscreen, it gets a windowed device and a borderless window over the monitor.
bool g_borderless = false;
void Fix(UINT adapter, PresentParams* pp, const char* where) {
    if (!pp || !g_d3d) return;
    if (pp->BackBufferWidth > 0 && pp->BackBufferHeight > 0) { g_backW = int(pp->BackBufferWidth); g_backH = int(pp->BackBufferHeight); }
    g_borderless = false;
    if (g_windowMode == 1) {   // also when the game itself picked its "windowed" video mode (desktop resolution)
        pp->Windowed = TRUE;
        pp->FullScreen_RefreshRateInHz = 0;
        if (!pp->BackBufferFormat) pp->BackBufferFormat = D3DFMT_X8R8G8B8;
        if (pp->hDeviceWindow) g_gameWnd = pp->hDeviceWindow;
        g_borderless = true;
        Log("%s: %ux%u -> borderless windowed", where, pp->BackBufferWidth, pp->BackBufferHeight);
        return;
    }
    if (!g_fixRefresh || pp->Windowed) return;
    const UINT before = pp->FullScreen_RefreshRateInHz;
    const UINT hz = ChooseHz(adapter, pp);
    if (hz) pp->FullScreen_RefreshRateInHz = hz;
    Log("%s: %ux%u fullscreen, refresh %u -> %u Hz", where,
        pp->BackBufferWidth, pp->BackBufferHeight, before, pp->FullScreen_RefreshRateInHz);
}

// With a Windows display scale (125%...), Windows enlarges the window of a game that does not say it handles it: the
// borderless window went over the edges of the screen. The main thread alone when the process cannot be changed any more.
void UseRealPixels() {
    const HMODULE user = GetModuleHandleW(L"user32.dll");
    if (!user) return;
    using ProcessFn = BOOL(WINAPI*)(HANDLE);
    using ThreadFn = HANDLE(WINAPI*)(HANDLE);
    using OldFn = BOOL(WINAPI*)();
    const HANDLE perMonitor = reinterpret_cast<HANDLE>(-3);   // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE
    if (const auto f = reinterpret_cast<ProcessFn>(GetProcAddress(user, "SetProcessDpiAwarenessContext")); f && f(perMonitor)) return;
    if (const auto f = reinterpret_cast<ThreadFn>(GetProcAddress(user, "SetThreadDpiAwarenessContext")); f && f(perMonitor)) return;
    if (const auto f = reinterpret_cast<OldFn>(GetProcAddress(user, "SetProcessDPIAware"))) f();   // before Windows 10
}

// After the device exists/was reset: restyle the window (must run after the D3D call, which may touch it).
int g_bx, g_by, g_bw, g_bh; HWND g_bwnd = nullptr;
void ApplyBorderless(HWND wnd, const PresentParams* pp) {
    if (!g_borderless || !wnd) return;
    HMONITOR mon = MonitorFromWindow(wnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{}; mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return;
    const int mw = mi.rcMonitor.right - mi.rcMonitor.left, mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
    const int w = int(pp->BackBufferWidth), h = int(pp->BackBufferHeight);
    SetWindowLongW(wnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    SetWindowLongW(wnd, GWL_EXSTYLE, GetWindowLongW(wnd, GWL_EXSTYLE) & ~(WS_EX_DLGMODALFRAME | WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE));
    // Window = client = backbuffer size, centred on the monitor (identical to the monitor at native resolution).
    const int x = mi.rcMonitor.left + (mw - w) / 2, y = mi.rcMonitor.top + (mh - h) / 2;
    SetWindowPos(wnd, HWND_TOP, x, y, w, h, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    g_bx = x; g_by = y; g_bw = w; g_bh = h; g_bwnd = wnd;
    SetForegroundWindow(wnd); SetActiveWindow(wnd); SetFocus(wnd);   // a windowed GTA pauses itself when it is not the active window
    Log("borderless window %dx%d at %d,%d (monitor %dx%d)", w, h, x, y, mw, mh);
    ApplyFpsCap(wnd);
}

UINT g_adapter = 0;   // the game's adapter (CreateDevice), for Reset
// The game's device (RwD3D9Device). The hooks are vtable slots shared by every device of the same class (another mod's
// hidden device, wrappers of a Windows compatibility fix): only the game's device, with real parameters, is touched.
void* GameDevice() { return *reinterpret_cast<void* const*>(0xC97C28); }
bool IsGameDevice(void* dev) { void* game = GameDevice(); return !game || dev == game; }
void DropGpuFence();
HRESULT WINAPI HookedReset(void* dev, PresentParams* pp) {
    const bool plausible = pp && pp->BackBufferWidth - 320u <= 16384u - 320u && pp->BackBufferHeight - 200u <= 16384u - 200u &&
                           unsigned(pp->Windowed) <= 1u && (!pp->hDeviceWindow || !g_gameWnd || pp->hDeviceWindow == g_gameWnd);
    if (!IsGameDevice(dev) || !plausible) return g_origReset(dev, pp);
    Fix(g_adapter, pp, "Reset");
    DropGpuFence();
    const HRESULT hr = g_origReset(dev, pp);
    if (hr == 0 && pp) ApplyBorderless(pp->hDeviceWindow ? pp->hDeviceWindow : g_gameWnd, pp);
    return hr;
}

// ---- logic / render split ----------------------------------------------------------------
// Inside Idle (0x53E920): CTimer::Update, then CGame::Process, then the drawing. Frames without a tick ("render only")
// skip the first two.
constexpr uintptr_t SITE_TimerUpdate = 0x53E968, EXPECT_TimerUpdate = 0x561B10;
constexpr uintptr_t SITE_GameProcess = 0x53E981, EXPECT_GameProcess = 0x53BEE0;
constexpr uintptr_t ADDR_MenuActive  = 0xBA67A4;   // byte, non-zero while the frontend menu is up

// Entities are blended just before CRenderer::ConstructRenderList, the camera just before the clear + RwCameraBeginUpdate.
constexpr uintptr_t SITE_ConstructList = 0x53E9F9, EXPECT_ConstructList = 0x5556E0;
constexpr uintptr_t SITE_CameraBegin   = 0x53EA7E, EXPECT_CameraBegin   = 0x53D7A0;

using VoidFn = void(__cdecl*)();
using CameraBeginFn = char(__cdecl*)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
VoidFn g_origTimerUpdate = nullptr;
VoidFn g_origGameProcess = nullptr;
VoidFn g_origConstructList = nullptr;
CameraBeginFn g_origCameraBegin = nullptr;
int    g_logicHz = 0;
int    g_iniLogicHz = 0;   // LogicHz as read from the ini: saved back when the split is off because its hooks failed
bool   g_interpolate = false;
bool   g_renderOnly = false;
LONGLONG g_lastTickQpc = 0, g_tickPeriodQpc = 1;
unsigned g_ticks = 0;

// When the frame being built will be shown. With the cap, Present waits for a fixed schedule (LimitFrame): blending for
// that time instead of "now" keeps the steps even.
LONGLONG g_nextPresentQpc = 0;
LONGLONG FrameQpcNow() {
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    return ((g_fpsCap > 0 || g_vsync) && g_nextPresentQpc > now.QuadPart - g_tickPeriodQpc) ? g_nextPresentQpc : now.QuadPart;
}
// One time for the whole frame, taken when it starts: everything in it is blended for the same moment.
LONGLONG g_frameQpc = 0;
LONGLONG FrameQpc() { return g_frameQpc ? g_frameQpc : FrameQpcNow(); }
float TickAlpha() {
    const double a = double(FrameQpc() - g_lastTickQpc) / double(g_tickPeriodQpc);
    return a < 0.0 ? 0.0f : (a > 1.0 ? 1.0f : float(a));
}

bool HookCall(uintptr_t site, void* hook, void** origOut, uintptr_t expected) {
    auto* p = reinterpret_cast<uint8_t*>(site);
    if (p[0] != 0xE8) { Log("HookCall %08X: not a call (0x%02X), SilentPatch or another mod changed it", unsigned(site), p[0]); return false; }
    const int32_t rel = *reinterpret_cast<int32_t*>(p + 1);
    const uintptr_t target = site + 5 + rel;
    if (target != expected) Log("HookCall %08X: target is %08X, expected %08X (another mod hooked it, chaining)", unsigned(site), unsigned(target), unsigned(expected));
    *origOut = reinterpret_cast<void*>(target);
    DWORD old;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<int32_t*>(p + 1) = static_cast<int32_t>(reinterpret_cast<uintptr_t>(hook) - (site + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return true;
}

// ---- water: CWaterLevel scrolls with ms_fTimeStep on every call and runs a periodic update when the frame counter is
// 0x1d (mod 32). Both assume one call per simulated frame.
constexpr uintptr_t SITE_WaterFn   = 0x6EB710;   // first instruction is "call 0x53C4B0"
constexpr uintptr_t EXPECT_WaterFn = 0x53C4B0;
constexpr uintptr_t ADDR_TimeStepF = 0xB7CB5C;
constexpr uintptr_t ADDR_FrameCtrW = 0xB7CB4C;
using BoolFn = char(__cdecl*)();
BoolFn g_origWaterGate = nullptr;
bool g_waterRedo = true;
bool g_freezeVeh = true;   // vehicle physics guard around PreRender
bool g_fixedStep = true;   // simulate exactly one schedule period per tick
bool     g_waterSaved = false;
float    g_savedStep = 0;
uint32_t g_savedCtr = 0;
unsigned g_waterLastTick = ~0u;
LONGLONG g_waterLastQpc = 0;

void RestoreWaterTiming() {
    if (!g_waterSaved) return;
    *reinterpret_cast<float*>(ADDR_TimeStepF) = g_savedStep;
    *reinterpret_cast<uint32_t*>(ADDR_FrameCtrW) = g_savedCtr;
    g_waterSaved = false;
}

// Only the water code may see the counter at +1: the HUD hides itself for a frame by comparing it (0xB6EC40).
void RestoreWaterCounter() {
    if (g_waterSaved) *reinterpret_cast<uint32_t*>(ADDR_FrameCtrW) = g_savedCtr;
}

char __cdecl HookedWaterGate() {
    if (g_logicHz > 0) {
        LARGE_INTEGER now; now.QuadPart = FrameQpc();   // shown time of this frame, see SplitFrac
        if (!g_waterSaved) {
            g_savedStep = *reinterpret_cast<float*>(ADDR_TimeStepF);
            g_savedCtr = *reinterpret_cast<uint32_t*>(ADDR_FrameCtrW);
            g_waterSaved = true;
        }
        double frac = g_waterLastQpc ? double(now.QuadPart - g_waterLastQpc) / double(g_tickPeriodQpc) : 1.0;
        if (frac > 1.0) frac = 1.0;
        g_waterLastQpc = now.QuadPart;
        *reinterpret_cast<float*>(ADDR_TimeStepF) = g_savedStep * float(frac);
        // the periodic update must run once per tick, not on every render frame of that tick
        if (g_waterLastTick == g_ticks && (g_savedCtr & 0x1f) == 0x1d) *reinterpret_cast<uint32_t*>(ADDR_FrameCtrW) = g_savedCtr + 1;
        else *reinterpret_cast<uint32_t*>(ADDR_FrameCtrW) = g_savedCtr;
        g_waterLastTick = g_ticks;
    }
    return g_origWaterGate();
}

// ---- game clock while drawing -------------------------------------------------------------------------------
// Waves, pickups... animate from CTimer::m_snTimeInMilliseconds, which only moves on ticks. The clock is moved ahead by
// the elapsed share of the tick around their draw code only, then put back.
constexpr uintptr_t ADDR_TimeMs = 0xB7CB84;
bool     g_smoothClock = true;
bool     g_smoothFog = true;     // see HookedMovingFog
uint32_t g_tickMs = 0, g_lastTickTimeMs = 0;   // game ms the last tick advanced the clock by
uint32_t ClockAheadMs() {
    if (!g_smoothClock || g_logicHz <= 0 || *reinterpret_cast<const uint8_t*>(ADDR_MenuActive)) return 0;
    const float a = TickAlpha();
    return uint32_t(float(g_tickMs) * a);
}
struct ClockShift {
    uint32_t saved; bool on;
    ClockShift() : saved(*reinterpret_cast<volatile uint32_t*>(ADDR_TimeMs)), on(false) {
        const uint32_t ahead = ClockAheadMs();
        if (ahead) { *reinterpret_cast<volatile uint32_t*>(ADDR_TimeMs) = saved + ahead; on = true; }
    }
    ~ClockShift() { if (on) *reinterpret_cast<volatile uint32_t*>(ADDR_TimeMs) = saved; }
};
// CWaterLevel::RenderWater (three call sites), and the pickups' spin and glow, called from CObject's pre-render: 0x455720
// for the usual ones, 0x4560E0 for a few special models.
constexpr uintptr_t SITE_RenderWater1 = 0x53DD31, SITE_RenderWater2 = 0x53E004, SITE_RenderWater3 = 0x53E142, EXPECT_RenderWater = 0x6EF650;
constexpr uintptr_t SITE_PickupFx = 0x536541, EXPECT_PickupFx = 0x455720;
constexpr uintptr_t SITE_PickupFx2 = 0x536961, EXPECT_PickupFx2 = 0x4560E0;
// One original per call site: another mod may have redirected only one of them.
VoidFn g_origRenderWater[3] = {};
void (__cdecl* g_origPickupFx)(void*) = nullptr;
void (__cdecl* g_origPickupFx2)(void*) = nullptr;
template <int I> void __cdecl HookedRenderWater() { ClockShift shift; g_origRenderWater[I](); }
void __cdecl HookedPickupFx(void* ent) { ClockShift shift; g_origPickupFx(ent); }
void __cdecl HookedPickupFx2(void* ent) { ClockShift shift; g_origPickupFx2(ent); }
// Money dropped by peds, and collectables (tags, horseshoes, oysters, snapshots): same pre-render, same clock.
constexpr uintptr_t SITE_MoneyFx = 0x5361BE, EXPECT_MoneyFx = 0x454E80;
constexpr uintptr_t SITE_CollectFx = 0x536187, EXPECT_CollectFx = 0x455E20;
void (__cdecl* g_origMoneyFx)(void*) = nullptr;
void (__cdecl* g_origCollectFx)(void*) = nullptr;
void __cdecl HookedMoneyFx(void* ent) { ClockShift shift; g_origMoneyFx(ent); }
void __cdecl HookedCollectFx(void* ent) { ClockShift shift; g_origCollectFx(ent); }
// Trees and plants bending in the wind (CEntity::PreRender), and the trails of bullets that fade: same clock.
constexpr uintptr_t SITE_TreeWind = 0x536145, EXPECT_TreeWind = 0x534E90;
constexpr uintptr_t SITE_BulletTraces = 0x726AD5, EXPECT_BulletTraces = 0x723C10;
void (__fastcall* g_origTreeWind)(void*, void*) = nullptr;
VoidFn g_origBulletTraces = nullptr;
void __fastcall HookedTreeWind(void* ent, void* edx) { ClockShift shift; g_origTreeWind(ent, edx); }
void __cdecl HookedBulletTraces() { ClockShift shift; g_origBulletTraces(); }
// The jetpack's nozzles sway with the game clock (CTaskSimpleJetPack).
constexpr uintptr_t SITE_JetPackDraw = 0x5E793E, EXPECT_JetPackDraw = 0x67F6A0;
using JetPackDrawFn = void(__fastcall*)(void*, void*, void*);
JetPackDrawFn g_origJetPackDraw = nullptr;
void DrawJetPack(uint8_t* task, void* edx, uint8_t* ped);
void __fastcall HookedJetPackDraw(void* task, void* edx, void* ped) { DrawJetPack(static_cast<uint8_t*>(task), edx, static_cast<uint8_t*>(ped)); }

// ---- car headlight patches on the ground ------------------------------------------------------------------
// CShadows::StoreCarLightShadow picks the patch of AI cars from "speed x ms_fTimeStep" (0x70C679). That step is scaled
// down on render-only frames, so the choice flipped every tick: the instruction reads the tick's step instead.
float g_tickStep = 50.0f / 30.0f;
bool PatchCarLightStep() {
    auto* p = reinterpret_cast<uint8_t*>(0x70C679);
    const uint8_t expect[6] = {0xD8, 0x0D, 0x5C, 0xCB, 0xB7, 0x00};   // fmul dword ptr [0xB7CB5C]
    if (std::memcmp(p, expect, 6) != 0) { Log("car light step patch: unexpected code, skipped"); return false; }
    DWORD old;
    if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<float**>(p + 2) = &g_tickStep;
    VirtualProtect(p, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 6);
    return true;
}
// Slow AI cars get their headlight patch (0x70C6E6) and their shadow (CShadows::StoreShadowForVehicle, 0x70C33F) as a
// cached static shadow, only redone after a few cm: they moved in jumps. Every car now takes the per-frame path of the
// player's car ("je" at 0x70C68A and 0x70C2C1 -> "jmp").
bool g_carShadowPatched = false, g_smoothCarShadows = true;
void SetVehShadowPatch(bool on) {
    if (!g_carShadowPatched) return;
    auto* p = reinterpret_cast<uint8_t*>(0x70C2C1);
    const uint8_t je[6] = {0x0F, 0x84, 0xC4, 0x00, 0x00, 0x00}, jmp[6] = {0xE9, 0xC5, 0x00, 0x00, 0x00, 0x90};
    DWORD old;
    if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old)) return;
    std::memcpy(p, on ? jmp : je, 6);
    VirtualProtect(p, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 6);
    g_smoothCarShadows = on;
}
bool PatchVehShadowAlwaysMoving() {
    auto* p = reinterpret_cast<uint8_t*>(0x70C2C1);
    const uint8_t expect[6] = {0x0F, 0x84, 0xC4, 0x00, 0x00, 0x00};   // je 0x70C38B
    if (std::memcmp(p, expect, 6) != 0) { Log("car shadow path patch: unexpected code, skipped"); return false; }
    DWORD old;
    if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old)) return false;
    const uint8_t jmp[6] = {0xE9, 0xC5, 0x00, 0x00, 0x00, 0x90};    // jmp 0x70C38B; nop
    std::memcpy(p, jmp, 6);
    g_carShadowPatched = true;
    VirtualProtect(p, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 6);
    return true;
}
bool PatchCarLightAlwaysMoving() {
    auto* p = reinterpret_cast<uint8_t*>(0x70C68A);
    if (p[0] != 0x74 || p[1] != 0x68) { Log("car light path patch: unexpected code, skipped"); return false; }
    DWORD old;
    if (!VirtualProtect(p, 1, PAGE_EXECUTE_READWRITE, &old)) return false;
    p[0] = 0xEB;
    VirtualProtect(p, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 2);
    return true;
}

// ---- developer menu (DevMenuKey, F9 by default) ------------------------------------------------------------------
// Drawn with the game's CFont after Render2dStuff. PgUp/PgDn select, Home/End change (not Enter: CJ would get in or out
// of a vehicle).
constexpr uintptr_t SITE_Render2d = 0x53EB12, EXPECT_Render2d = 0x53E230;
VoidFn g_origRender2d = nullptr;
bool   g_devMenu = false;      // ini DevMenu
int    g_devMenuKey = VK_F9;   // ini DevMenuKey (virtual-key code)
bool   g_menuOpen = false;
int    g_menuSel = 0;
wchar_t g_iniPath[MAX_PATH];

extern bool g_splitFx;
extern bool g_camFrame;
extern bool g_streamEveryFrame;
extern bool g_staticFix;

using FontF2 = void(__cdecl*)(float, float);
using FontB1 = void(__cdecl*)(uint8_t);
using FontB2 = void(__cdecl*)(uint8_t, uint8_t);
using FontU4 = void(__cdecl*)(uint32_t);
using FontF1 = void(__cdecl*)(float);
using FontPrint = void(__cdecl*)(float, float, const char*);

constexpr int FpsCaps[] = {0, -1, 60, 90, 120, 144, 165, 180, 240};   // 0 = auto, -1 = off
// Below 20 a step would be longer than CTimer allows (3.0), above 30 the game's own high frame rate bugs come back.
constexpr int LogicRates[] = {20, 25, 30};
constexpr int MinLogicHz = 20, MaxLogicHz = 30;
template <size_t N> int CycleIndex(const int (&a)[N], int v, int dir) {
    int i = 0;
    for (size_t k = 0; k < N; ++k) if (a[k] == v) i = int(k);
    return (i + dir + int(N)) % int(N);
}

bool KeyPressed(int vk) {   // edge-triggered
    static bool was[256];
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool hit = down && !was[vk];
    was[vk] = down;
    return hit;
}

bool g_smoothSun = true;   // see "sun direction and sun shadows"
void RestoreSun();
extern bool g_smoothCarShadows;
extern bool g_stencilFrame;
extern bool g_smoothSparks;
void SetVehShadowPatch(bool on);
void SaveIni() {
    auto put = [](const wchar_t* k, int v) { wchar_t b[16]; swprintf_s(b, L"%d", v); WritePrivateProfileStringW(L"Renewed120", k, b, g_iniPath); };
    put(L"Interpolate", g_interpolate); put(L"VehicleParts", Interp::VehicleParts()); put(L"PedSkeleton", Interp::PedSkeleton());
    put(L"CutsceneSkeleton", Interp::CutsceneSkeleton()); put(L"WaterFix", g_waterRedo); put(L"StaticShadowFix", g_staticFix);
    put(L"SmoothFx", g_splitFx); put(L"StreamEveryFrame", g_streamEveryFrame); put(L"VehicleGuard", g_freezeVeh); put(L"SmoothSun", g_smoothSun); put(L"SmoothCarShadows", g_smoothCarShadows);
    put(L"SmoothClock", g_smoothClock); put(L"SmoothFog", g_smoothFog); put(L"CarStencilEachFrame", g_stencilFrame); put(L"SmoothSparks", g_smoothSparks);
    put(L"FpsCap", g_fpsCapSetting); put(L"LogicHz", g_logicHz > 0 ? g_logicHz : g_iniLogicHz); put(L"CameraEveryFrame", g_camFrame);
}

// Menu lines in display order (the ini keys are written by SaveIni).
enum MenuId {
    M_Interp, M_CamFrame, M_VehParts, M_PedSkel, M_CutSkel, M_Guard,
    M_Water, M_Clock, M_Fx, M_Sparks,
    M_StaticShadows, M_Sun, M_CarBlob, M_CarStencil,
    M_Stream, M_FpsCap, M_LogicHz, M_Save, MenuItems
};
void MenuChange(int dir) {   // dir: -1 (Home) / +1 (End)
    switch (g_menuSel) {
    case M_Interp: if (g_interpolate) Interp::Restore(); g_interpolate = !g_interpolate; break;
    case M_CamFrame: g_camFrame = !g_camFrame; break;
    case M_VehParts: Interp::Restore(); Interp::SetVehicleParts(!Interp::VehicleParts()); break;
    case M_PedSkel: Interp::Restore(); Interp::SetPedSkeleton(!Interp::PedSkeleton()); break;
    case M_CutSkel: Interp::Restore(); Interp::SetCutsceneSkeleton(!Interp::CutsceneSkeleton()); break;
    case M_Guard: g_freezeVeh = !g_freezeVeh; break;
    case M_Water: g_waterRedo = !g_waterRedo; break;
    case M_Clock: g_smoothClock = !g_smoothClock; break;
    case M_Fx: g_splitFx = !g_splitFx; break;
    case M_Sparks: g_smoothSparks = !g_smoothSparks; break;
    case M_StaticShadows: g_staticFix = !g_staticFix; break;
    case M_Sun: RestoreSun(); g_smoothSun = !g_smoothSun; break;
    case M_CarBlob: SetVehShadowPatch(!g_smoothCarShadows); break;
    case M_CarStencil: g_stencilFrame = !g_stencilFrame; break;
    case M_Stream: g_streamEveryFrame = !g_streamEveryFrame; break;
    case M_FpsCap: g_fpsCapSetting = FpsCaps[CycleIndex(FpsCaps, g_fpsCapSetting, dir)]; ApplyFpsCap(g_gameWnd); break;
    // 0 = the split is off: its hooks may be missing, it cannot be turned on here
    case M_LogicHz: if (g_logicHz > 0) g_logicHz = LogicRates[CycleIndex(LogicRates, g_logicHz, dir)]; break;
    case M_Save: SaveIni(); break;
    }
}

void DrawMenu() {
    static bool first = true;
    static unsigned lastPresents = 0, lastTicks = 0;
    static LARGE_INTEGER freq, lastQpc;
    static double fps = 0, tps = 0;
    if (first) { first = false; QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&lastQpc); lastPresents = g_presentCount; lastTicks = g_ticks; }
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    const double dt = double(now.QuadPart - lastQpc.QuadPart) / double(freq.QuadPart);
    if (dt >= 0.5) { fps = (g_presentCount - lastPresents) / dt; tps = (g_ticks - lastTicks) / dt; lastPresents = g_presentCount; lastTicks = g_ticks; lastQpc = now; }

    const bool focus = !g_gameWnd || GetForegroundWindow() == g_gameWnd;
    if (focus) {
        if (KeyPressed(g_devMenuKey)) g_menuOpen = !g_menuOpen;
        if (g_menuOpen) {
            if (KeyPressed(VK_NEXT)) g_menuSel = (g_menuSel + 1) % MenuItems;
            if (KeyPressed(VK_PRIOR)) g_menuSel = (g_menuSel + MenuItems - 1) % MenuItems;
            if (KeyPressed(VK_END)) MenuChange(+1);
            if (KeyPressed(VK_HOME)) MenuChange(-1);
        }
    }
    if (!g_menuOpen) return;

    const float sx = float(g_backW) / 640.0f, sy = float(g_backH) / 448.0f;
    reinterpret_cast<FontB1>(0x719490)(1);               // SetFontStyle
    reinterpret_cast<FontB1>(0x7195B0)(1);               // SetProportional
    reinterpret_cast<FontB2>(0x7195C0)(0, 0);            // SetBackground off
    reinterpret_cast<FontB1>(0x719600)(0);               // SetJustify off
    reinterpret_cast<FontB1>(0x719610)(1);               // SetOrientation left
    reinterpret_cast<FontF1>(0x7194F0)(100000.0f);       // SetWrapx: never wrap
    reinterpret_cast<FontF1>(0x719420)(0.0f);            // SetSlant 0
    reinterpret_cast<FontB1>(0x719570)(1);               // SetDropShadowPosition 1
    reinterpret_cast<FontF2>(0x719380)(0.34f * sx, 0.85f * sy);   // SetScale
    char line[160];
    float y = 40.0f * sy;
    const float x = 24.0f * sx, step = 12.5f * sy;
    auto print = [&](const char* s, uint32_t rgba) {
        reinterpret_cast<FontU4>(0x719430)(rgba);        // SetColor (R in the low byte)
        reinterpret_cast<FontPrint>(0x71A700)(x, y, s);
        y += step;
    };
    constexpr uint32_t WHITE = 0xFFFFFFFFu, YELLOW = 0xFF40E6FFu, GREY = 0xFFC8C8C8u;   // 0xAABBGGRR
    snprintf(line, sizeof(line), "RENEWED120 DEV  %.0f fps  %.0f ticks/s", fps, tps);
    print(line, YELLOW);
    char keyName[16];
    if (g_devMenuKey >= VK_F1 && g_devMenuKey <= VK_F24) sprintf_s(keyName, "F%d", g_devMenuKey - VK_F1 + 1);
    else sprintf_s(keyName, "key 0x%02X", unsigned(g_devMenuKey));
    snprintf(line, sizeof(line), "%s close | PgUp/PgDn select | Home/End change", keyName);
    print(line, GREY);
    char val[48];
    for (int i = 0; i < MenuItems; ++i) {
        const char* name = ""; val[0] = 0;
        auto onOff = [&](bool v) { strcpy_s(val, v ? "ON" : "OFF"); };
        switch (i) {
        case M_Interp: name = "Interpolation"; onOff(g_interpolate); break;
        case M_CamFrame: name = "Camera on every frame (no lag)"; onOff(g_camFrame); break;
        case M_VehParts: name = "Vehicle parts (wheels/doors)"; onOff(Interp::VehicleParts()); break;
        case M_PedSkel: name = "Ped skeletons"; onOff(Interp::PedSkeleton()); break;
        case M_CutSkel: name = "Cutscene skeletons"; onOff(Interp::CutsceneSkeleton()); break;
        case M_Guard: name = "Physics guard (vehicles/peds)"; onOff(g_freezeVeh); break;
        case M_Water: name = "Water fix"; onOff(g_waterRedo); break;
        case M_Clock: name = "Smooth waves/pickups"; onOff(g_smoothClock); break;
        case M_Fx: name = "Smooth particles/debris"; onOff(g_splitFx); break;
        case M_Sparks: name = "Smooth sparks/dust emission"; onOff(g_smoothSparks); break;
        case M_StaticShadows: name = "Static shadows (blood pools)"; onOff(g_staticFix); break;
        case M_Sun: name = "Smooth sun shadows"; onOff(g_smoothSun); break;
        case M_CarBlob: name = "Car shadows, low FX (blob)"; onOff(g_smoothCarShadows); break;
        case M_CarStencil: name = "Car shadows, medium+ FX (stencil)"; onOff(g_stencilFrame); break;
        case M_Stream: name = "Load models every frame"; onOff(g_streamEveryFrame); break;
        case M_FpsCap: name = "FPS cap";
            if (g_fpsCapSetting == 0) sprintf_s(val, "auto (%d)", g_fpsCap); else if (g_fpsCap > 0) sprintf_s(val, "%d", g_fpsCap); else strcpy_s(val, "off");
            break;
        case M_LogicHz: name = "Logic rate (Hz)"; sprintf_s(val, "%d", g_logicHz); break;
        case M_Save: name = "Save to ini"; strcpy_s(val, "[Home/End]"); break;
        }
        snprintf(line, sizeof(line), "%s %s: %s", i == g_menuSel ? ">" : " ", name, val);
        print(line, i == g_menuSel ? YELLOW : WHITE);
    }
    reinterpret_cast<VoidFn>(0x719840)();                // RenderFontBuffer: draw now
}

float g_drawShare = 1.0f;   // the share of a tick this drawn frame stands for (0..1; 1 = one tick or more)
// The physics guard is put back before the HUD (Render2dStuff only draws 2D), not at Present: another mod changing a ped
// or a vehicle from its own drawing hook is not undone.
void FlushGuard();
// The HUD counts its timers (0x58AA50-0x58FAE0) in whole ms per drawn frame, int(ms_fTimeStep x 20), and lost the rest:
// texts stayed 15% too long at 144 fps. While it draws, the step is a whole number of ms (+ 0.25, so that the conversion
// gives that number) and the rest goes to the next frame.
bool g_hudStepOn = false;
float g_stepBeforeHud = 0.0f;
void RestoreHudStep() {
    if (g_hudStepOn) *reinterpret_cast<float*>(ADDR_TimeStepF) = g_stepBeforeHud;
    g_hudStepOn = false;
}
void SetHudStep() {
    static double rest = 0.0;
    if (g_logicHz <= 0 || g_hudStepOn || g_tickStep <= 0.0f) return;
    const double ms = double(g_tickStep) * 20.0 * g_drawShare + rest;
    const int whole = int(ms);
    rest = ms - whole;
    float& step = *reinterpret_cast<float*>(ADDR_TimeStepF);
    g_stepBeforeHud = step;
    step = (float(whole) + 0.25f) * 0.05f;
    g_hudStepOn = true;
}
void UpdateEffectStep();
void __cdecl HookedRender2d() {
    FlushGuard();
    UpdateEffectStep();
    SetHudStep();
    Telemetry::Stamp(Telemetry::M_HudStart);
    g_origRender2d();
    if (g_devMenu) DrawMenu();
    Telemetry::Stamp(Telemetry::M_HudEnd);
}

void RestoreFov();
void RestoreTheCamera();
void KeepMouseHook();
void LateHookDevice();
void NoteKeys();
// The menus' clock (0xB7CB7C) only counts whole milliseconds, the rest of each frame is lost: it almost stopped above 1000
// fps, and the keys held in a menu no longer repeated. The lost parts are given back.
void UpdateTimer() {
    const auto last = [] { return *reinterpret_cast<const uint64_t*>(0xB7CB38); };   // when the last update was made
    uint32_t& clock = *reinterpret_cast<uint32_t*>(0xB7CB7C);
    const uint32_t before = clock, perMs = *reinterpret_cast<const uint32_t*>(0xB7CB2C);
    const uint64_t from = last();
    const bool paused = *reinterpret_cast<const uint8_t*>(0xB7CB48) || *reinterpret_cast<const uint8_t*>(0xB7CB49);
    static double lost = 0.0;
    g_origTimerUpdate();
    const double passed = perMs ? double(int64_t(last() - from)) / perMs : 0.0;
    if (!paused || !(passed > 0.0 && passed < 200.0)) { lost = 0.0; return; }
    lost += passed - double(clock - before);
    if (lost >= 1.0 && lost < 3.0) { ++clock; lost -= 1.0; } else if (!(lost > -1.0 && lost < 3.0)) lost = 0.0;
}
void __cdecl HookedTimerUpdate() {
    static LARGE_INTEGER freq, nextTick;
    static LONGLONG lastFrame = 0;
    KeepMouseHook();
    NoteKeys();
    LateHookDevice();
    RestoreHudStep();
    g_frameQpc = FrameQpcNow();   // the time this frame is blended for, everywhere
    if (g_logicHz <= 0) { g_origTimerUpdate(); return; }   // split disabled after a partial hook failure
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    const uint8_t menu = *reinterpret_cast<volatile uint8_t*>(ADDR_MenuActive);
    LARGE_INTEGER now; now.QuadPart = FrameQpc();   // the time this frame will be shown
    const LONGLONG period = freq.QuadPart / g_logicHz;

    // Menus/loading always run the full original path.
    bool tick = menu != 0 || nextTick.QuadPart == 0;
    // Otherwise a tick runs when it is due at the time this frame is shown. No tolerance: an early tick made uneven steps.
    if (!tick) tick = now.QuadPart >= nextTick.QuadPart;
    // Frames as long as a tick (30 fps or less, a hitch): every frame is a tick of the time really elapsed, as in the
    // original game. The 2 ms margin keeps a cap of 30 fps on one tick per frame; it is wider once in this mode, so that
    // the mode does not flip back and forth.
    const LONGLONG frameTime = lastFrame ? now.QuadPart - lastFrame : 0;
    lastFrame = now.QuadPart;
    g_drawShare = frameTime > 0 && frameTime < period ? float(double(frameTime) / double(period)) : 1.0f;
    static bool slowMode = false;
    slowMode = !menu && nextTick.QuadPart != 0 && frameTime >= period - period / (slowMode ? 6 : 16);
    const bool slowFrame = slowMode;
    if (slowFrame) tick = true;
    if (tick) {
        const LONGLONG sinceTick = now.QuadPart - g_lastTickQpc;
        // Keep a fixed schedule; resync after hitches instead of fast-forwarding.
        const LONGLONG sched = (nextTick.QuadPart == 0 || menu || slowFrame || now.QuadPart > nextTick.QuadPart + 2 * period)
                                   ? now.QuadPart : nextTick.QuadPart;
        nextTick.QuadPart = sched + period;
        g_renderOnly = false;
        ++g_ticks;
        const double t0 = Interp::NowUs();
        RestoreWaterTiming();
        FlushGuard();
        if (g_interpolate && g_camFrame) Interp::KeepShownSkeletons();   // see CameraEveryFrame
        Interp::Restore();   // the simulation must see the real, latest state
        if (menu) Interp::Reset();   // a save may be loaded from the menu: see Interp::Reset
        RestoreSun();
        RestoreFov();
        RestoreTheCamera();
        const double t1 = Interp::NowUs();
        g_lastTickQpc = sched;   // on the fixed schedule: blend steps stay even
        g_tickPeriodQpc = period;
        UpdateTimer();
        {
            const uint32_t now32 = *reinterpret_cast<const uint32_t*>(ADDR_TimeMs);
            g_tickMs = (g_lastTickTimeMs && now32 >= g_lastTickTimeMs && now32 - g_lastTickTimeMs < 200) ? now32 - g_lastTickTimeMs : 0;
            g_lastTickTimeMs = now32;
        }
        // CTimer measures the real time since the last tick, which wobbles around the schedule. The blend assumes exactly
        // one period per tick: simulate that (keeping the time scale; pauses keep their 0 step).
        if (g_fixedStep && !menu) {
            float& step = *reinterpret_cast<float*>(ADDR_TimeStepF);
            const float scale = *reinterpret_cast<const float*>(0xB7CB64);   // CTimer::ms_fTimeScale
            const float want = (slowFrame ? float(50.0 * double(sinceTick) / double(freq.QuadPart)) : 50.0f / float(g_logicHz)) * scale;
            // Only the wobble is corrected, a loading hitch or an unknown time scale stays as is. A tick runs up to one
            // frame late, so the margin grows with the frame time.
            const float wobble = g_drawShare + 0.25f > 0.4f ? g_drawShare + 0.25f : 0.4f;
            if (step > 0.0f && scale > 0.0f && step > want * (wobble < 0.6f ? 1.0f - wobble : 0.4f) && step < want * (1.0f + wobble))
                step = want < 3.0f ? want : 3.0f;   // 3: CTimer's own limit
        }
        g_tickStep = *reinterpret_cast<const float*>(ADDR_TimeStepF);
        const double t2 = Interp::NowUs();
        Interp::g_timing.restoreUs += t1 - t0;
        Interp::g_timing.updateUs += t2 - t1;
        ++Interp::g_timing.ticks;
    } else {
        g_renderOnly = true;
    }
}

// ---- sun direction and sun shadows ------------------------------------------------------------------------------
// CTimeCycle::Update moves the sun once per tick: the direction to it (m_VectorToSun) and the shadow vectors derived from
// it (CShadows::CalcPedShadowValues), in slot m_CurrentStoredValue. Drawn frames get the blend of the last two ticks.
constexpr uintptr_t ADDR_SunIndex = 0xB79FD0, ADDR_VectorToSun = 0xB7CA50;
constexpr uintptr_t ADDR_SunShadow[6] = { 0xB79F90, 0xB79F50, 0xB79F10, 0xB79ED0, 0xB79E90, 0xB79E50 };
struct SunState { int idx = -1; float v[9]{}; };   // vector to the sun, then the 6 shadow values
SunState g_sunPrev, g_sunCur;
bool g_sunApplied = false;
void ReadSun(SunState& st) {
    st.idx = *reinterpret_cast<const int*>(ADDR_SunIndex) & 15;
    const float* sun = reinterpret_cast<const float*>(ADDR_VectorToSun) + 3 * st.idx;
    for (int k = 0; k < 3; ++k) st.v[k] = sun[k];
    for (int k = 0; k < 6; ++k) st.v[3 + k] = reinterpret_cast<const float*>(ADDR_SunShadow[k])[st.idx];
}
void WriteSun(int idx, const float* v) {
    float* sun = reinterpret_cast<float*>(ADDR_VectorToSun) + 3 * idx;
    for (int k = 0; k < 3; ++k) sun[k] = v[k];
    for (int k = 0; k < 6; ++k) reinterpret_cast<float*>(ADDR_SunShadow[k])[idx] = v[3 + k];
}
void RestoreSun() {
    if (g_sunApplied) WriteSun(g_sunCur.idx, g_sunCur.v);
    g_sunApplied = false;
}
void OnTickSun() {
    SunState now; ReadSun(now);
    if (now.idx == g_sunCur.idx) return;   // CTimeCycle::Update did not run (menu, loading)
    g_sunPrev = g_sunCur;
    g_sunCur = now;
    // a jump of the clock (load, sleep, cheat, cutscene time): no blend
    const float* a = g_sunPrev.v; const float* b = g_sunCur.v;
    if (g_sunPrev.idx < 0 || a[0] * b[0] + a[1] * b[1] + a[2] * b[2] < 0.999f) g_sunPrev = g_sunCur;
}
void ApplySun(float alpha) {
    if (!g_smoothSun || g_sunCur.idx < 0 || g_sunPrev.idx < 0) return;
    if ((*reinterpret_cast<const int*>(ADDR_SunIndex) & 15) != g_sunCur.idx) return;
    float v[9];
    for (int k = 0; k < 9; ++k) v[k] = g_sunPrev.v[k] + (g_sunCur.v[k] - g_sunPrev.v[k]) * alpha;
    const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (len > 1e-6f) for (int k = 0; k < 3; ++k) v[k] /= len;
    WriteSun(g_sunCur.idx, v);
    g_sunApplied = true;
}

// ---- colours of the time of day ----------------------------------------------------------------------------------
// CTimeCycle mixes the colours of two hours and two weathers in single precision, then cuts them to whole numbers: one that
// stays at 255 comes out at 254.9999 on some ticks, and the picture, the sky or the shadows blink by one step (original bug).
constexpr uintptr_t TimeColourCode[2][2] = {{0x55F4B0, 0x55FFD0}, {0x5603D0, 0x561760}};   // the mix, CalcColoursForPoint
constexpr uintptr_t ADDR_CutColours = 0xB7C508;   // water, then the two colour filters: 12 floats, cut when they are drawn
const float g_justBelow = 0.002f;
__declspec(naked) void WholeColour() {   // _ftol
    __asm {
        fadd dword ptr [g_justBelow]
        push 0x821B40
        ret
    }
}
int PatchTimeColours() {
    int n = 0;
    for (const auto& code : TimeColourCode)
        for (uintptr_t p = code[0]; p + 5 <= code[1]; ++p) {
            void* orig = nullptr;
            if (*reinterpret_cast<const uint8_t*>(p) == 0xE8 && p + 5 + *reinterpret_cast<const int32_t*>(p + 1) == 0x821B40 &&
                HookCall(p, reinterpret_cast<void*>(&WholeColour), &orig, 0x821B40)) ++n;
        }
    return n;
}
void SteadyColours() {
    float* v = reinterpret_cast<float*>(ADDR_CutColours);
    for (int k = 0; k < 12; ++k) {
        const float whole = std::floor(v[k] + 0.5f);
        if (v[k] < whole && whole - v[k] < g_justBelow) v[k] = whole;
    }
}

// ---- sparks (and the other effects the simulation emits) ---------------------------------------------------------
// Collisions, scraping, bullets and wheels add particles to the permanent systems of Fx_c (g_fx 0xA9AE00) through
// FxSystem_c::AddParticle (0x4AA440). They only do so on ticks, one burst at a time: the particles are queued and
// released over the following drawn frames (ReleaseParticles).
constexpr uintptr_t ADDR_AddParticle = 0x4AA440, ADDR_FxC = 0xA9AE00;
constexpr int FxCSystems = 18;   // FxSystem_c* fields of Fx_c (+0x00..+0x44)
struct FxMult { float f[7]; };   // FxPrtMult_c: colour (rgba), size, size variation, life
using AddParticleFn = void(__thiscall*)(void*, float*, float*, float, FxMult*, float, float, float, uint32_t);
struct QueuedPrt {
    void* sys; float pos[3], vel[3], timeSince; FxMult mult; bool hasMult;
    float zRot, light, lightLimit; uint32_t local;
    double due;              // release time in ticks (g_prtTick + share of the tick)
    bool spark, assigned;
    uint8_t* veh; float rel[3];   // spark on a car: its place in the car's frame
};
AddParticleFn g_origAddParticle = nullptr;   // trampoline
bool g_smoothSparks = true, g_inTick = false;
bool IsFxCSystem(const void* sys) {
    const uintptr_t* f = reinterpret_cast<const uintptr_t*>(ADDR_FxC);
    for (int i = 0; i < FxCSystems; ++i) if (f[i] == reinterpret_cast<uintptr_t>(sys)) return true;
    return false;
}

// Fx_c::AddSparks (0x49F040), the only user of the spark systems. Another mod may hook its entry: its 8 call sites are
// hooked instead.
// - It spreads the sparks along "across" x step, not always the car's move: each spark is kept in the frame of the
//   nearest car (< 8 m) instead.
// - CVehicle::AddSingleWheelParticles (0x6DE880) calls it from the vehicles' PreRender, so on every drawn frame: those
//   sparks only count on the tick frame (g_inPreRender).
using AddSparksFn = void(__thiscall*)(void*, float*, float*, float, int, float, float, float, uint32_t, float, float);
constexpr uintptr_t EXPECT_AddSparks = 0x49F040;
constexpr uintptr_t SITES_AddSparks[] = { 0x475D67, 0x49F498, 0x545953, 0x59E1DB, 0x61D1A9, 0x6A6E8E, 0x6DB6C1, 0x6DEB5A };
constexpr int NumSparkSites = int(sizeof(SITES_AddSparks) / sizeof(SITES_AddSparks[0]));
AddSparksFn g_origAddSparks[NumSparkSites] = {};   // one per call site
bool g_inSparks = false, g_inPreRender = false;
uint8_t* g_sparkVeh = nullptr;   // the car the sparks of the current AddSparks call are on
const uint8_t* VehiclePool(const uint8_t** objs, const int8_t** flags, int* size) {
    const uint8_t* pool = *reinterpret_cast<uint8_t* const*>(0xB74494);   // CPools::ms_pVehiclePool
    if (!pool) return nullptr;
    *objs = *reinterpret_cast<uint8_t* const*>(pool);
    *flags = *reinterpret_cast<const int8_t* const*>(pool + 4);
    *size = *reinterpret_cast<const int*>(pool + 8);
    return pool;
}
bool VehicleAlive(const uint8_t* veh) {
    __try {
        const uint8_t* objs; const int8_t* flags; int size;
        if (!veh || !VehiclePool(&objs, &flags, &size)) return false;
        const intptr_t off = veh - objs;
        if (off < 0 || off % 0xA18) return false;
        const int i = int(off / 0xA18);
        return i < size && flags[i] >= 0 && *reinterpret_cast<uint8_t* const*>(veh + 0x14) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
uint8_t* NearestVehicle(const float* pos) {
    __try {
        const uint8_t* objs; const int8_t* flags; int size;
        if (!VehiclePool(&objs, &flags, &size)) return nullptr;
        float best = 8.0f * 8.0f;
        const uint8_t* found = nullptr;
        for (int i = 0; i < size; ++i) {
            if (flags[i] < 0) continue;   // free slot
            const uint8_t* v = objs + 0xA18 * i;
            const uint8_t* m = *reinterpret_cast<uint8_t* const*>(v + 0x14);
            if (!m) continue;
            const float* p = reinterpret_cast<const float*>(m + 0x30);
            const float dx = p[0] - pos[0], dy = p[1] - pos[1], dz = p[2] - pos[2];
            const float d = dx * dx + dy * dy + dz * dz;
            if (d < best) { best = d; found = v; }
        }
        return const_cast<uint8_t*>(found);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
template <int I>
void __fastcall HookedAddSparks(void* fx, void*, float* pos, float* dir, float force, int count, float ax, float ay, float az,
                                uint32_t blur, float spread, float life) {
    const bool was = g_inSparks;
    g_sparkVeh = (g_smoothSparks && g_logicHz > 0 && pos) ? NearestVehicle(pos) : nullptr;
    if (g_sparkVeh) ax = ay = az = 0.0f;
    g_inSparks = true;
    g_origAddSparks[I](fx, pos, dir, force, count, ax, ay, az, blur, spread, life);
    g_inSparks = was;
}
static_assert(NumSparkSites == 8, "one HookedAddSparks<I> per call site");
void* const HookedAddSparksFns[NumSparkSites] = {
    reinterpret_cast<void*>(&HookedAddSparks<0>), reinterpret_cast<void*>(&HookedAddSparks<1>),
    reinterpret_cast<void*>(&HookedAddSparks<2>), reinterpret_cast<void*>(&HookedAddSparks<3>),
    reinterpret_cast<void*>(&HookedAddSparks<4>), reinterpret_cast<void*>(&HookedAddSparks<5>),
    reinterpret_cast<void*>(&HookedAddSparks<6>), reinterpret_cast<void*>(&HookedAddSparks<7>)};

// The motion streak of a spark (FxPrimBP render 0x4A2C40, mode 2) is its move relative to the camera over one step:
// ms_fTimeStep (0x4A30F9) and TheCamera.m_mCameraMatrixOld (read at 0x4A318E/9B/A8), both per tick. They now cover one
// drawn frame: g_streakStep and g_prevCam.
float g_streakStep = 50.0f / 30.0f;
float g_prevCam[3] = {};
void UpdateStreakStep() {
    if (g_logicHz <= 0) { g_streakStep = g_tickStep; return; }
    static LONGLONG last = 0;
    const LONGLONG now = FrameQpc();
    double frac = g_fpsCap > 0 ? double(g_logicHz) / double(g_fpsCap) : (last ? double(now - last) / double(g_tickPeriodQpc) : 1.0);
    last = now;
    if (frac > 1.0) frac = 1.0;
    if (frac < 0.0) frac = 0.0;
    g_streakStep = g_tickStep * float(frac);
}
void UpdatePrevCam() {   // at the end of a frame: the camera it was drawn with
    __try {
        const uint8_t* cam = *reinterpret_cast<uint8_t* const*>(0xC1703C);        // Scene.m_pRwCamera
        const uint8_t* frame = cam ? *reinterpret_cast<uint8_t* const*>(cam + 4) : nullptr;
        if (!frame) return;
        const float* p = reinterpret_cast<const float*>(frame + 0x10 + 0x30);     // modelling matrix pos, as the render reads
        for (int k = 0; k < 3; ++k) g_prevCam[k] = p[k];
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
bool RedirectFloat(uintptr_t at, const uint8_t (&expect)[6], float* to) {   // an x87 "op dword ptr [abs]" reads *to instead
    auto* p = reinterpret_cast<uint8_t*>(at);
    if (std::memcmp(p, expect, 6) != 0) return false;
    DWORD old;
    if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<float**>(p + 2) = to;
    VirtualProtect(p, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 6);
    return true;
}
bool PatchSparkStreak() {
    const uint8_t step[6] = {0xD9, 0x05, 0x5C, 0xCB, 0xB7, 0x00};   // fld dword ptr [0xB7CB5C]
    const uintptr_t camSites[3] = { 0x4A318E, 0x4A319B, 0x4A31A8 };
    for (int k = 0; k < 3; ++k) {
        const uint8_t e[6] = { 0xD8, 0x25, uint8_t(0x14 + 4 * k), 0xFA, 0xB6, 0x00 };   // fsub dword ptr [0xB6FA14 + 4k]
        if (std::memcmp(reinterpret_cast<void*>(camSites[k]), e, 6) != 0) { Log("spark streak patch: unexpected code, skipped"); return false; }
    }
    if (!RedirectFloat(0x4A30F9, step, &g_streakStep)) { Log("spark streak patch: unexpected code, skipped"); return false; }
    UpdatePrevCam();
    for (int k = 0; k < 3; ++k) {
        const uint8_t e[6] = { 0xD8, 0x25, uint8_t(0x14 + 4 * k), 0xFA, 0xB6, 0x00 };
        RedirectFloat(camSites[k], e, &g_prevCam[k]);
    }
    return true;
}

constexpr int MaxQueuedPrt = 4096;
QueuedPrt g_prtQueue[MaxQueuedPrt];
int g_prtCount = 0;
uint32_t g_prtRand = 0x2545F491u;
int g_prtTick = 0;            // ticks run so far
float g_sparkSpread = 2.0f;   // ticks over which the sparks of one tick come out
// The water cannons add a fixed amount of spray per draw call (CWaterCannon::Render): kept on the tick frames only.
bool g_dropFx = false;
void __fastcall HookedAddParticle(void* sys, void*, float* pos, float* vel, float timeSince, FxMult* mult,
                                  float zRot, float light, float lightLimit, uint32_t local) {
    if (g_dropFx) return;
    // Added from PreRender (sparks of rims; dust, sand, water spray and exhaust smoke of the wheels), which runs on every
    // drawn frame: only the tick frame's count, spread over the next frames.
    const bool preRenderFx = g_inPreRender && IsFxCSystem(sys);
    if (preRenderFx && g_renderOnly && g_smoothSparks && g_logicHz > 0) return;
    if (!g_smoothSparks || !(g_inTick || preRenderFx) || g_logicHz <= 0 || g_prtCount >= MaxQueuedPrt || !pos || !vel ||
        *reinterpret_cast<const uint8_t*>(ADDR_MenuActive) || !IsFxCSystem(sys)) {
        g_origAddParticle(sys, pos, vel, timeSince, mult, zRot, light, lightLimit, local);
        return;
    }
    QueuedPrt& q = g_prtQueue[g_prtCount++];
    q.sys = sys;
    for (int k = 0; k < 3; ++k) { q.pos[k] = pos[k]; q.vel[k] = vel[k]; }
    q.timeSince = timeSince;
    q.hasMult = mult != nullptr;
    if (mult) q.mult = *mult;
    q.zRot = zRot; q.light = light; q.lightLimit = lightLimit; q.local = local;
    q.spark = g_inSparks;
    q.assigned = false;
    q.due = 0.0;
    q.veh = nullptr;
    if (q.spark && VehicleAlive(g_sparkVeh)) {
        const float* m = reinterpret_cast<const float*>(*reinterpret_cast<uint8_t* const*>(g_sparkVeh + 0x14));
        const float d[3] = { pos[0] - m[12], pos[1] - m[13], pos[2] - m[14] };
        for (int k = 0; k < 3; ++k) q.rel[k] = m[4 * k] * d[0] + m[4 * k + 1] * d[1] + m[4 * k + 2] * d[2];   // right, forward, up
        q.veh = g_sparkVeh;
    }
}
// Called on every drawn frame after the entities were blended (alpha = share of the next tick shown).
// - Scraping gives its sparks in lumps: those of a tick are spaced evenly over g_sparkSpread ticks. Other particles get
//   a random time within the next tick.
// - timeSince moves a new particle along its way at once. AddSparks fills it for a burst; on top of the delay it made
//   sparks jump ahead, so a spark only gets the time waited past its release.
void ReleaseParticles(float alpha, bool all = false) {
    if (!g_prtCount || !g_origAddParticle) return;
    const float a = alpha > 1.0f ? 1.0f : (alpha < 0.0f ? 0.0f : alpha);
    const double now = double(g_prtTick) + a;   // a float is only good to 1 ms after 2.5 hours
    const float tickSec = g_logicHz > 0 ? 1.0f / float(g_logicHz) : 0.0f;
    int newSparks = 0;
    for (int i = 0; i < g_prtCount; ++i) if (!g_prtQueue[i].assigned && g_prtQueue[i].spark) ++newSparks;
    int j = 0;
    for (int i = 0; i < g_prtCount; ++i) {
        QueuedPrt& q = g_prtQueue[i];
        if (q.assigned) continue;
        q.assigned = true;
        if (q.spark) {
            q.due = now + (float(j++) + 0.5f) / float(newSparks) * g_sparkSpread;
        } else {
            g_prtRand = g_prtRand * 1664525u + 1013904223u;
            q.due = now + float(g_prtRand >> 8) / 16777216.0f;
        }
    }
    int keep = 0;
    for (int i = 0; i < g_prtCount; ++i) {
        QueuedPrt& q = g_prtQueue[i];
        if (!all && q.due > now) { if (keep != i) g_prtQueue[keep] = q; ++keep; continue; }
        // its system may be gone (destroyed and made again when a save is loaded): dropped
        if (!IsFxCSystem(q.sys)) continue;
        float pos[3] = { q.pos[0], q.pos[1], q.pos[2] };
        if (q.veh && VehicleAlive(q.veh)) {
            const float* m = reinterpret_cast<const float*>(*reinterpret_cast<uint8_t* const*>(q.veh + 0x14));
            for (int k = 0; k < 3; ++k) pos[k] = m[12 + k] + m[k] * q.rel[0] + m[4 + k] * q.rel[1] + m[8 + k] * q.rel[2];
        }
        float late = float(now - q.due) * tickSec;
        if (late < 0.0f) late = 0.0f;
        const float age = q.spark ? late : q.timeSince + late;
        g_origAddParticle(q.sys, pos, q.vel, age, q.hasMult ? &q.mult : nullptr, q.zRot, q.light, q.lightLimit, q.local);
    }
    g_prtCount = keep;
}
bool HookAddParticle() {
    auto* p = reinterpret_cast<uint8_t*>(ADDR_AddParticle);
    const uint8_t expect[5] = {0x83, 0xEC, 0x08, 0x56, 0x57};   // sub esp, 8; push esi; push edi
    if (std::memcmp(p, expect, 5) != 0) { Log("smooth sparks: FxSystem_c::AddParticle already changed by another mod, skipped"); return false; }
    auto* tramp = static_cast<uint8_t*>(VirtualAlloc(nullptr, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;
    std::memcpy(tramp, expect, 5);
    tramp[5] = 0xE9;
    *reinterpret_cast<int32_t*>(tramp + 6) = int32_t(ADDR_AddParticle + 5 - reinterpret_cast<uintptr_t>(tramp + 10));
    FlushInstructionCache(GetCurrentProcess(), tramp, 16);
    g_origAddParticle = reinterpret_cast<AddParticleFn>(tramp);
    DWORD old;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    p[0] = 0xE9;
    *reinterpret_cast<int32_t*>(p + 1) = int32_t(reinterpret_cast<uintptr_t>(&HookedAddParticle) - (ADDR_AddParticle + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return true;
}

constexpr uintptr_t ADDR_LoadRequestedModels = 0x40E3A0, ADDR_GameState = 0xC8D4C0;   // gGameState: 9 = playing
bool g_streamEveryFrame = true;
bool g_effectTiming = true;   // ini EffectTiming, see "effects that move a fixed amount per drawn frame"
void UpdateFadeStep();
void UpdateEffectStep();
extern bool g_camOwed, g_camOwedPrev;

// ---- lights and shadows added by the simulation -------------------------------------------------------------------
// The lists of point lights and of shadows to draw are emptied on every drawn frame, but the simulation (fires,
// explosions, gunshots, scripts) only fills them on ticks. Its entries are kept and put back on the frames in between.
// Limit adjusters move these lists and let them hold more: they are found through the game's code that fills them.
constexpr uintptr_t ADDR_PointLights = 0xC3F0E0, ADDR_StoredShadows = 0xC40430;   // in the original game
template <size_t N> uintptr_t AddressIn(uintptr_t code, const uint8_t (&opcode)[N]) {
    const auto* p = reinterpret_cast<const uint8_t*>(code);
    return std::memcmp(p, opcode, N) == 0 ? *reinterpret_cast<const uint32_t*>(p + N) : 0;
}
template <class Count, uint32_t EntrySize, uint32_t OriginalRoom> struct TickList {
    static constexpr uint32_t MaxKept = 256;
    uint8_t kept[MaxKept * EntrySize];
    uint32_t keptCount, before, mostSeen;
    void Begin(uintptr_t count) { before = count ? *reinterpret_cast<const Count*>(count) : 0; }
    void Capture(uintptr_t count, uintptr_t list) {
        keptCount = 0;
        if (!count || !list) return;
        const uint32_t now = *reinterpret_cast<const Count*>(count);
        if (now > mostSeen) mostSeen = now;
        if (now <= before) return;
        keptCount = now - before < MaxKept ? now - before : MaxKept;
        std::memcpy(kept, reinterpret_cast<const void*>(list + before * EntrySize), keptCount * EntrySize);
    }
    void Replay(uintptr_t count, uintptr_t list, uintptr_t originalList) {
        if (!keptCount || !count || !list) return;
        Count& now = *reinterpret_cast<Count*>(count);
        // the size of a moved list is not known: never more than the game itself has put in it
        const uint32_t room = list == originalList ? OriginalRoom : mostSeen;
        if (now >= room) return;
        const uint32_t n = keptCount < room - now ? keptCount : room - now;
        std::memcpy(reinterpret_cast<void*>(list + now * EntrySize), kept, n * EntrySize);
        now = static_cast<Count>(now + n);
    }
};
TickList<uint32_t, 0x30, 32> g_lightList;
TickList<uint16_t, 0x34, 48> g_shadowList;
struct ListPlaces { uintptr_t lights, lightCount, shadows, shadowCount; };   // 0: another mod replaced that code
ListPlaces FindLists() {
    return { AddressIn(0x7001FD, {0x8D, 0x81}),               // lea eax, [ecx + list]
             AddressIn(0x700272, {0x89, 0x15}),               // mov [count], edx
             AddressIn(0x7073AD, {0x6B, 0xC0, 0x34, 0x05}),   // imul eax, 0x34; add eax, list
             AddressIn(0x707441, {0x66, 0x89, 0x35}) };       // mov [count], si
}
bool g_tickLights = true;
bool TickLightsOn() {
    return g_tickLights && *reinterpret_cast<const int*>(ADDR_GameState) == 9 && !*reinterpret_cast<const uint8_t*>(ADDR_MenuActive);
}
void ForgetTickLights() { g_lightList.keptCount = g_shadowList.keptCount = 0; }
void BeginTickLights() {
    const ListPlaces at = FindLists();
    g_lightList.Begin(at.lightCount);
    g_shadowList.Begin(at.shadowCount);
}
void CaptureTickLights() {
    ForgetTickLights();
    if (!TickLightsOn()) return;
    const ListPlaces at = FindLists();
    g_lightList.Capture(at.lightCount, at.lights);
    g_shadowList.Capture(at.shadowCount, at.shadows);
    static bool told = false;
    if (told) return;
    told = true;
    if (!at.lights || !at.lightCount || !at.shadows || !at.shadowCount) Log("lights or shadows: the game's code was changed by another mod, those of the simulation stay at the logic rate");
    else if (at.lights != ADDR_PointLights || at.shadows != ADDR_StoredShadows) Log("lists of lights and shadows moved by a limit adjuster: followed");
}
void ReplayTickLights() {
    if (!TickLightsOn()) { ForgetTickLights(); return; }
    const ListPlaces at = FindLists();
    g_lightList.Replay(at.lightCount, at.lights, ADDR_PointLights);
    g_shadowList.Replay(at.shadowCount, at.shadows, ADDR_StoredShadows);
}

// ---- Framerate Vigilante ------------------------------------------------------------------------
// It corrects the physics of a simulation run at the display rate: of no use here, it stays at 30 Hz. Found by the places it
// changes, as other mods contain a copy of it (PECore of Project Eagle), and undone by putting the game's code back there.
bool g_disableVigilante = true;
struct VigilanteSite { uintptr_t at; int size; };
constexpr VigilanteSite VigilanteSites[] = {
    // in every version since 2021: these tell that it is there
    {0x61E0CA, 6}, {0x68A42B, 6}, {0x68A4CA, 6}, {0x68A50E, 6}, {0x6D2771, 6}, {0x6B523F, 6}, {0x6B524F, 6}, {0x6B525D, 6},
    {0x6B5269, 6}, {0x6D6E69, 6}, {0x6D6EA8, 6}, {0x6D767F, 6}, {0x6D76AB, 6}, {0x6D76CD, 6}, {0x6C4F29, 6}, {0x6C4F37, 6},
    // in some versions, or places other mods may change too
    {0x549652, 8}, {0x6E0961, 5}, {0x6C27AE, 6}, {0x6C27C2, 6}, {0x6A4FE6, 6}, {0x68A6BD, 6}, {0x68A735, 6}, {0x68A7BD, 6},
    {0x68A7E6, 6}, {0x68AD31, 5}, {0x68ADE2, 5}, {0x68AEBA, 5}, {0x68AF15, 5}, {0x68AF66, 5}, {0x68AFB3, 5},
    {0x6F42DB, 5}, {0x6F437D, 5}, {0x6F4391, 5}, {0x6F43A1, 5}, {0x6F43CA, 5}, {0x6F43D2, 5}, {0x6F4422, 5}};
constexpr int VigilanteMarks = 16, VigilanteEnough = 12;
// A call or jump out of the game's exe; owner = the module it goes to (null: code made in memory).
bool DetourAt(uintptr_t at, HMODULE& owner) {
    const auto* p = reinterpret_cast<const uint8_t*>(at);
    if (p[0] != 0xE8 && p[0] != 0xE9) return false;
    owner = nullptr;
    GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<const char*>(at + 5 + *reinterpret_cast<const int32_t*>(p + 1)), &owner);
    return owner != GetModuleHandleW(nullptr);
}
void DisableFramerateVigilante() {
    HMODULE owner = nullptr, m = nullptr;
    int marks = 0;
    for (int i = 0; i < VigilanteMarks; ++i) {
        if (!DetourAt(VigilanteSites[i].at, m)) continue;
        if (marks && m != owner) return;
        owner = m; ++marks;
    }
    if (marks < VigilanteEnough) return;
    char name[MAX_PATH] = "code made in memory";
    if (owner) GetModuleFileNameA(owner, name, MAX_PATH);
    const char* const slash = strrchr(name, '\\');
    // the original code: the exe file, laid out as in memory
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const HANDLE file = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    const HANDLE map = file != INVALID_HANDLE_VALUE ? CreateFileMappingW(file, nullptr, PAGE_READONLY | SEC_IMAGE_NO_EXECUTE, 0, 0, nullptr) : nullptr;
    const auto* image = map ? static_cast<const uint8_t*>(MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0)) : nullptr;
    int restored = 0;
    if (image) {
        for (const auto& s : VigilanteSites) {
            if (!DetourAt(s.at, m) || m != owner) continue;
            auto* p = reinterpret_cast<uint8_t*>(s.at);
            DWORD old;
            if (!VirtualProtect(p, s.size, PAGE_EXECUTE_READWRITE, &old)) continue;
            std::memcpy(p, image + (s.at - 0x400000), s.size);
            VirtualProtect(p, s.size, old, &old);
            FlushInstructionCache(GetCurrentProcess(), p, s.size);
            ++restored;
        }
        UnmapViewOfFile(image);
    }
    if (map) CloseHandle(map);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    Log("Framerate Vigilante found (%s): %s, %d places put back", slash ? slash + 1 : name, restored ? "turned off" : "the exe file could not be read, left on", restored);
}

void OnTickClimbCam();
void DetailsTickStart();
void RequestScenery();
void StepScanBar();
void __cdecl HookedGameProcess() {
    if (g_logicHz > 0 && g_renderOnly) {
        Telemetry::Stamp(Telemetry::M_LogicStart);
        // CStreaming::LoadRequestedModels on every frame, as in the original game (once per tick loads several times
        // slower). Not in the menu, nor paused in any way (CTimer::m_UserPause / m_CodePause).
        if (g_streamEveryFrame && *reinterpret_cast<const int*>(ADDR_GameState) == 9 && !*reinterpret_cast<const uint8_t*>(ADDR_MenuActive) &&
            !*reinterpret_cast<const uint8_t*>(0xB7CB48) && !*reinterpret_cast<const uint8_t*>(0xB7CB49)) {
            RequestScenery();
            reinterpret_cast<VoidFn>(ADDR_LoadRequestedModels)();
        }
        ReplayTickLights();
        Telemetry::Stamp(Telemetry::M_LogicEnd);
        return;
    }
    Telemetry::Stamp(Telemetry::M_LogicStart);
    // at the first tick: the other mods have made their changes, and none of that code has run yet
    static bool vigilanteChecked = false;
    if (!vigilanteChecked && g_logicHz > 0) { vigilanteChecked = true; if (g_disableVigilante) DisableFramerateVigilante(); }
    const double t0 = Interp::NowUs();
    if (!g_smoothSparks) ReleaseParticles(1.0f, true);   // switched off: nothing left waiting
    g_inTick = true;
    BeginTickLights();
    DetailsTickStart();
    g_camOwedPrev = g_camOwed;
    g_camOwed = false;   // set again by the tick if it skips its camera update (see CameraEveryFrame)
    g_origGameProcess();
    RestoreWaterCounter();   // CGame::Process ends with a jump to the water function
    CaptureTickLights();
    g_inTick = false;
    ++g_prtTick;
    OnTickSun();
    SteadyColours();
    OnTickClimbCam();
    const double t1 = Interp::NowUs();
    if (g_interpolate) Interp::OnTick();
    if (Interp::PoolOverflow()) {
        static bool warned = false;
        if (!warned) { warned = true; Log("no memory for blend tables as large as the game's pools (limit adjuster): the entities beyond them move at the logic rate"); }
    }
    static int pools[3] = {};
    int now[3];
    if (Interp::LargerPools(now[0], now[1], now[2]) && std::memcmp(pools, now, sizeof now) != 0) {
        std::memcpy(pools, now, sizeof now);
        Log("larger pools (limit adjuster): blend tables for %d peds, %d vehicles, %d objects", now[0], now[1], now[2]);
    }
    const double t2 = Interp::NowUs();
    Interp::g_timing.processUs += t1 - t0;
    Interp::g_timing.onTickUs += t2 - t1;
    Telemetry::Stamp(Telemetry::M_LogicEnd);
}

// CRenderer::PreRender (called right after ConstructRenderList): see Interp::SaveVehicles.
constexpr uintptr_t SITE_PreRender = 0x53E9FE, EXPECT_PreRender = 0x553910;
VoidFn g_origPreRender = nullptr;
bool   g_guardPending = false;
void FlushGuard() {
    if (!g_guardPending) return;
    Interp::RestorePeds();
    Interp::RestoreVehicles();
    g_guardPending = false;
}

void PreRenderBody();
void DetailsFrame();
extern bool g_skipSandSink;
extern uint32_t g_dustCounter;
void __cdecl HookedPreRender() {
    Telemetry::Stamp(Telemetry::M_PreStart);
    g_skipSandSink = g_logicHz > 0 && g_renderOnly;   // see "wheels sinking into sand"
    g_dustCounter = g_logicHz > 0 && g_renderOnly ? 1 : *reinterpret_cast<const uint32_t*>(ADDR_FrameCtrW);   // see PatchDustEvent
    UpdateFadeStep();
    UpdateEffectStep();
    DetailsFrame();
    PreRenderBody();
    g_skipSandSink = false;
    // What is drawn from here on (sky, clouds, screen effects, HUD) moves by the time step: this frame's share of it.
    if (g_logicHz > 0) {
        float& step = *reinterpret_cast<float*>(ADDR_TimeStepF);
        if (!g_waterSaved) {
            g_savedStep = step;
            g_savedCtr = *reinterpret_cast<uint32_t*>(ADDR_FrameCtrW);
            g_waterSaved = true;
        }
        step = g_savedStep * g_drawShare;
    }
    Telemetry::Stamp(Telemetry::M_PreEnd);
}
// Police helicopter searchlights: CHeli::PreRender adds its light to a list that only CHeli::UpdateHelis, in the tick,
// empties. Emptied before each PreRender, it holds exactly this frame's lights.
constexpr uintptr_t ADDR_NumHeliSearchLights = 0xC1C96C;
// The point the beam aims at (CHeli +0x9F4) is moved by the tick: blended around PreRender.
constexpr uintptr_t VT_Heli = 0x871680;
constexpr int OFF_HeliTarget = 0x9F4, MaxHeliSlots = 4096;
struct HeliTarget { const uint8_t* veh; float prev[3], curr[3], real[3]; bool set; };
HeliTarget g_heliTgt[MaxHeliSlots];
unsigned g_heliTick = ~0u;
int g_heliSlots = 0;
void BlendHeliTargets() {
    const uint8_t* objs; const int8_t* flags; int size;
    if (!g_interpolate || !VehiclePool(&objs, &flags, &size)) return;
    if (size > MaxHeliSlots) size = MaxHeliSlots;
    g_heliSlots = size;
    const bool newTick = g_heliTick != g_ticks;
    g_heliTick = g_ticks;
    const float t = TickAlpha();
    for (int i = 0; i < size; ++i) {
        HeliTarget& h = g_heliTgt[i];
        h.set = false;
        uint8_t* v = const_cast<uint8_t*>(objs) + 0xA18 * i;
        if (flags[i] < 0 || *reinterpret_cast<const uintptr_t*>(v) != VT_Heli) { h.veh = nullptr; continue; }
        float* tg = reinterpret_cast<float*>(v + OFF_HeliTarget);
        if (newTick) {
            const float d[3] = {tg[0] - h.curr[0], tg[1] - h.curr[1], tg[2] - h.curr[2]};
            const bool fresh = h.veh != v || d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 400.0f;
            std::memcpy(h.prev, fresh ? tg : h.curr, 12);
            std::memcpy(h.curr, tg, 12);
            h.veh = v;
        }
        if (h.veh != v) continue;
        std::memcpy(h.real, tg, 12);
        for (int k = 0; k < 3; ++k) tg[k] = h.prev[k] + (h.curr[k] - h.prev[k]) * t;
        h.set = true;
    }
}
void RestoreHeliTargets() {
    for (int i = 0; i < g_heliSlots; ++i) {
        HeliTarget& h = g_heliTgt[i];
        if (!h.set) continue;
        std::memcpy(const_cast<uint8_t*>(h.veh) + OFF_HeliTarget, h.real, 12);
        h.set = false;
    }
}
void PreRenderBody() {
    if (g_logicHz > 0) *reinterpret_cast<int*>(ADDR_NumHeliSearchLights) = 0;
    if (g_interpolate) Interp::CapturePedFrames(!g_renderOnly);
    if (g_logicHz <= 0 || !g_freezeVeh) { g_origPreRender(); return; }
    float* ts = reinterpret_cast<float*>(ADDR_TimeStepF);
    const float before = *ts;
    const float real = g_waterSaved ? g_savedStep : before;
    if (g_renderOnly) {
        // show the wheels/suspension a fraction of a tick ahead of the last simulated state, then forget it
        *ts = real * TickAlpha();
        Interp::SaveVehicles();
        Interp::SavePeds();
        BlendHeliTargets();
        g_inPreRender = true;
        g_origPreRender();
        g_inPreRender = false;
        RestoreHeliTargets();
        g_guardPending = true;   // put back after the 3D scene is drawn (FlushGuard)
    } else {
        *ts = real;   // the tick frame advances the state by one full step
        BlendHeliTargets();
        g_inPreRender = true;
        g_origPreRender();
        g_inPreRender = false;
        RestoreHeliTargets();
    }
    if (g_interpolate) Interp::PutBoatsBack();
    *ts = before;
}

// ---- doors, bonnet and boot ---------------------------------------------------------------------------------------
// CAutomobile::PreRender swings each of them (0x6A9D70), and there plays the slam or tears off a loose bonnet: once per
// tick only, otherwise several bonnets flew away. The other frames show the parts blended (UpdateVehicleParts).
using DoorFn = void(__fastcall*)(void*, void*, int, int);
DoorFn g_origDoor[6] = {};
template <int I> void __fastcall HookedDoor(void* veh, void* edx, int part, int door) {
    if (!g_renderOnly) g_origDoor[I](veh, edx, part, door);
}
template <int... I> int HookDoors(std::integer_sequence<int, I...>) {
    return (int(HookCall(0x6AC037 + 11 * I, reinterpret_cast<void*>(&HookedDoor<I>), reinterpret_cast<void**>(&g_origDoor[I]), 0x6A9D70)) + ...);
}

// ---- wheels sinking into sand -------------------------------------------------------------------------------------
// The vehicles' PreRender starts with a virtual (+0xD0: CAutomobile 0x6A47F0, CBike 0x6B6950) that, on sand, pushes the
// suspension of each wheel deeper by a fixed amount per call. The tick frame's push is kept, as in the original game; on
// render-only frames the call is skipped, otherwise the wheels shook.
// A plane does it a second time, and the Vortex places its cushion there too (virtual +0x114): from its simulated place,
// not from the shown one a tick behind, or the cushion pushed late and the Vortex pitched and turned over on the water.
bool g_skipSandSink = false;   // set around PreRender on render-only frames
__declspec(naked) void SandSinkStub() {
    __asm {
        cmp byte ptr [g_skipSandSink], 0
        jne skip
        mov eax, [ecx]
        jmp dword ptr [eax + 0xD0]
    skip:
        ret
    }
}
void __fastcall VortexHover(uintptr_t veh) {
    if (g_skipSandSink) return;
    uint8_t* m = *reinterpret_cast<uint8_t**>(veh + 0x14);   // CMatrix
    uint8_t shown[0x40];
    std::memcpy(shown, m, sizeof shown);
    const bool real = g_interpolate && Interp::RealVehicleMatrix(veh, m);
    (*reinterpret_cast<void(__thiscall***)(uintptr_t)>(veh))[0x114 / 4](veh);
    if (real) std::memcpy(m, shown, sizeof shown);
}
// call dword ptr [edx/eax + slot], 6 bytes: cars, bikes, BMX, planes, Vortex
struct SandSinkCall { uintptr_t site; uint8_t reg; uint32_t slot; void (*stub)(); };
const SandSinkCall g_sandSinkCalls[] = {
    {0x6AABB5, 0x92, 0xD0, &SandSinkStub}, {0x6BD0DC, 0x90, 0xD0, &SandSinkStub}, {0x6C085C, 0x90, 0xD0, &SandSinkStub},
    {0x6C951E, 0x90, 0xD0, &SandSinkStub}, {0x6C9507, 0x92, 0x114, reinterpret_cast<void (*)()>(&VortexHover)}};
bool PatchSandSink() {
    for (const auto& c : g_sandSinkCalls) {
        const auto* p = reinterpret_cast<const uint8_t*>(c.site);
        if (p[0] != 0xFF || p[1] != c.reg || *reinterpret_cast<const uint32_t*>(p + 2) != c.slot) {
            Log("sand sinking patch: unexpected code at %08X, skipped", unsigned(c.site));
            return false;
        }
    }
    for (const auto& c : g_sandSinkCalls) {
        auto* p = reinterpret_cast<uint8_t*>(c.site);
        DWORD old;
        if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old)) return false;
        p[0] = 0xE8;   // call the stub; nop
        *reinterpret_cast<int32_t*>(p + 1) = int32_t(reinterpret_cast<uintptr_t>(c.stub) - (c.site + 5));
        p[5] = 0x90;
        VirtualProtect(p, 6, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, 6);
    }
    return true;
}

// ---- static shadows (blood pools, permanent shadows...) --------------------------------------------------------
// CShadows::UpdateStaticShadows runs on every drawn frame and frees the shadows not stored again since its last call.
// The game stores them once per tick, so it only runs on tick frames (otherwise they blinked).
constexpr uintptr_t SITE_UpdStatic1 = 0x53DDD6, SITE_UpdStatic2 = 0x53E0BE, EXPECT_UpdStatic = 0x707F40;
VoidFn g_origUpdStatic1 = nullptr, g_origUpdStatic2 = nullptr;
bool g_staticFix = true;
void __cdecl HookedUpdStatic1() { if (g_logicHz > 0 && g_renderOnly && g_staticFix) return; g_origUpdStatic1(); }
void __cdecl HookedUpdStatic2() { if (g_logicHz > 0 && g_renderOnly && g_staticFix) return; g_origUpdStatic2(); }

// ---- 3D markers (mission cylinders, arrows) -----------------------------------------------------------------
// Placed once per tick ("used" + "render this frame"). The renderer clears both flags after drawing and frees the
// markers not placed since: the tick's flags are put back before each render-only frame.
constexpr uintptr_t SITE_Markers = 0x726AE4, EXPECT_Markers = 0x725040;
constexpr uintptr_t ADDR_MarkerFlags = 0xC7DD88 + 0x22;   // C3dMarkers::m_aMarkerArray
constexpr int NumMarkers = 32, MarkerStride = 0xA0;
VoidFn g_origMarkers = nullptr;
uint8_t g_markerFlags[NumMarkers][2];
// Their matrix (+0) and size (+0x6C), set once per tick by C3dMarkers::PlaceMarker, are blended around the render.
// In use +0x52, identifier +0x54.
constexpr uintptr_t ADDR_Markers = 0xC7DD58;
struct MarkerState { float m[16]; float size; uint32_t id; bool used; };
MarkerState g_markerPrev[NumMarkers], g_markerCurr[NumMarkers];
unsigned g_markerTick = ~0u;
void BlendAxis(const float* a, const float* b, float t, float* o);
void ReadMarker(int i, MarkerState& st) {
    const uint8_t* mk = reinterpret_cast<const uint8_t*>(ADDR_Markers + MarkerStride * i);
    std::memcpy(st.m, mk, sizeof st.m);
    st.size = *reinterpret_cast<const float*>(mk + 0x6C);
    st.id = *reinterpret_cast<const uint32_t*>(mk + 0x54);
    st.used = mk[0x52] != 0;
}
// The arrows above people, vehicles and objects are placed by the HUD (CRadar::Draw3dMarkers), so on every drawn frame, and
// drawn on the next one: placed once per tick instead, before the entities are blended, then blended like them.
constexpr uintptr_t SITE_PlaceArrows = 0x58FCB8, EXPECT_PlaceArrows = 0x585BF0;
VoidFn g_origPlaceArrows = nullptr;
bool g_arrowsWanted = false;   // the HUD asked for them
void __cdecl HookedPlaceArrows() {
    if (g_interpolate && g_logicHz > 0) g_arrowsWanted = true;
    else g_origPlaceArrows();
}
void PlaceArrows() {
    if (!g_arrowsWanted) return;
    g_arrowsWanted = false;
    g_origPlaceArrows();
    uint8_t* f = reinterpret_cast<uint8_t*>(ADDR_MarkerFlags);   // used -> to be drawn, as C3dMarkers::Update does
    for (int k = 0; k < NumMarkers; ++k, f += MarkerStride) f[1] |= f[0];
}
void __cdecl HookedMarkers() {
    uint8_t* f = reinterpret_cast<uint8_t*>(ADDR_MarkerFlags);
    for (int k = 0; k < NumMarkers; ++k, f += MarkerStride) {
        if (!g_renderOnly) { g_markerFlags[k][0] = f[0]; g_markerFlags[k][1] = f[1]; }
        else { f[0] |= g_markerFlags[k][0]; f[1] |= g_markerFlags[k][1]; }
    }
    if (!g_interpolate || g_logicHz <= 0) { g_origMarkers(); return; }
    if (g_markerTick != g_ticks) {   // first draw after a tick: the markers hold the new tick's state
        g_markerTick = g_ticks;
        for (int i = 0; i < NumMarkers; ++i) {
            MarkerState now; ReadMarker(i, now);
            const MarkerState& c = g_markerCurr[i];
            const float d[3] = {now.m[12] - c.m[12], now.m[13] - c.m[13], now.m[14] - c.m[14]};
            const bool fresh = !c.used || !now.used || c.id != now.id || d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 25.0f;
            g_markerPrev[i] = fresh ? now : c;
            g_markerCurr[i] = now;
        }
    }
    const float t = TickAlpha();
    static float savedM[NumMarkers][16], savedSize[NumMarkers];
    bool set[NumMarkers];
    for (int i = 0; i < NumMarkers; ++i) {
        uint8_t* mk = reinterpret_cast<uint8_t*>(ADDR_Markers + MarkerStride * i);
        const MarkerState& a = g_markerPrev[i]; const MarkerState& b = g_markerCurr[i];
        set[i] = mk[0x52] != 0 && b.used && *reinterpret_cast<const uint32_t*>(mk + 0x54) == b.id &&
                 std::memcmp(mk, b.m, sizeof b.m) == 0 && (std::memcmp(a.m, b.m, sizeof b.m) != 0 || a.size != b.size);
        if (!set[i]) continue;
        float* m = reinterpret_cast<float*>(mk);
        std::memcpy(savedM[i], m, sizeof savedM[i]);
        savedSize[i] = *reinterpret_cast<const float*>(mk + 0x6C);
        for (int r = 0; r < 3; ++r) BlendAxis(a.m + r * 4, b.m + r * 4, t, m + r * 4);
        for (int k = 0; k < 3; ++k) m[12 + k] = a.m[12 + k] + (b.m[12 + k] - a.m[12 + k]) * t;
        *reinterpret_cast<float*>(mk + 0x6C) = a.size + (b.size - a.size) * t;
    }
    g_origMarkers();
    for (int i = 0; i < NumMarkers; ++i) {
        if (!set[i]) continue;
        uint8_t* mk = reinterpret_cast<uint8_t*>(ADDR_Markers + MarkerStride * i);
        std::memcpy(mk, savedM[i], sizeof savedM[i]);
        *reinterpret_cast<float*>(mk + 0x6C) = savedSize[i];
    }
}

// ---- ropes (crane, magnet, helicopter winch) ---------------------------------------------------------------------
// CRopes::Update, in the tick, moves the 32 points of each rope (points at +0, in use +0x325): blended around the render.
constexpr uintptr_t SITE_Ropes1 = 0x53DE30, SITE_Ropes2 = 0x53E17A, EXPECT_Ropes = 0x556AE0, ADDR_Ropes = 0xB768B8;
constexpr int NumRopes = 8, RopeStride = 0x328, RopePoints = 32;
VoidFn g_origRopes1 = nullptr, g_origRopes2 = nullptr;
struct RopeState { float p[RopePoints][3]; bool used; };
RopeState g_ropePrev[NumRopes], g_ropeCurr[NumRopes];
unsigned g_ropeTick = ~0u;
uint8_t* Rope(int i) { return reinterpret_cast<uint8_t*>(ADDR_Ropes + RopeStride * i); }
void RenderRopes(VoidFn orig) {
    if (!g_interpolate || g_logicHz <= 0) { orig(); return; }
    if (g_ropeTick != g_ticks) {
        g_ropeTick = g_ticks;
        for (int i = 0; i < NumRopes; ++i) {
            RopeState now; std::memcpy(now.p, Rope(i), sizeof now.p); now.used = Rope(i)[0x325] != 0;
            const RopeState& c = g_ropeCurr[i];
            const float d[3] = {now.p[0][0] - c.p[0][0], now.p[0][1] - c.p[0][1], now.p[0][2] - c.p[0][2]};
            const bool fresh = !c.used || !now.used || d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 400.0f;
            g_ropePrev[i] = fresh ? now : c;
            g_ropeCurr[i] = now;
        }
    }
    const float t = TickAlpha();
    static float saved[NumRopes][RopePoints][3];
    bool set[NumRopes];
    for (int i = 0; i < NumRopes; ++i) {
        float* pts = reinterpret_cast<float*>(Rope(i));
        set[i] = Rope(i)[0x325] != 0 && g_ropeCurr[i].used && std::memcmp(pts, g_ropeCurr[i].p, sizeof g_ropeCurr[i].p) == 0;
        if (!set[i]) continue;
        std::memcpy(saved[i], pts, sizeof saved[i]);
        const float* a = &g_ropePrev[i].p[0][0]; const float* b = &g_ropeCurr[i].p[0][0];
        for (int k = 0; k < RopePoints * 3; ++k) pts[k] = a[k] + (b[k] - a[k]) * t;
    }
    orig();
    for (int i = 0; i < NumRopes; ++i) if (set[i]) std::memcpy(Rope(i), saved[i], sizeof saved[i]);
}
void __cdecl HookedRopes1() { RenderRopes(g_origRopes1); }
void __cdecl HookedRopes2() { RenderRopes(g_origRopes2); }

// ---- particles and broken-object pieces ---------------------------------------------------------------------
// Fx_c::Update (dt in seconds) and BreakManager_c::Update (raw time step) run once per tick. Each call, plus one on every
// render-only frame, now advances them by the share of the tick elapsed since the last one.
constexpr uintptr_t SITE_FxUpdate = 0x53C1F0, EXPECT_FxUpdate = 0x49E640;
constexpr uintptr_t SITE_BreakUpdate = 0x53C201, EXPECT_BreakUpdate = 0x59E670;
using FxUpdateFn = void(__thiscall*)(void*, void*, float);
using BreakUpdateFn = void(__thiscall*)(void*, float);
FxUpdateFn g_origFx = nullptr;
BreakUpdateFn g_origBreak = nullptr;
bool g_splitFx = true;
struct SplitState { void* self = nullptr; void* cam = nullptr; float step = 0; LONGLONG last = 0; bool have = false; };
SplitState g_fx, g_break;
// Measured between the times the frames are shown (FrameQpc), not the times of the calls, which vary on tick frames.
float SplitFrac(SplitState& s) {
    LARGE_INTEGER now; now.QuadPart = FrameQpc();
    double f = s.last ? double(now.QuadPart - s.last) / double(g_tickPeriodQpc) : 1.0;
    s.last = now.QuadPart;
    return f < 0.0 ? 0.0f : (f > 1.0 ? 1.0f : float(f));
}
void __fastcall HookedFx(void* self, void*, void* cam, float dt) {
    if (g_logicHz <= 0 || !g_splitFx) { g_fx.have = false; g_origFx(self, cam, dt); return; }
    g_fx.self = self; g_fx.cam = cam; g_fx.step = dt; g_fx.have = true;
    g_origFx(self, cam, dt * SplitFrac(g_fx));
}
void __fastcall HookedBreak(void* self, void*, float ts) {
    if (g_logicHz <= 0 || !g_splitFx) { g_break.have = false; g_origBreak(self, ts); return; }
    g_break.self = self; g_break.step = ts; g_break.have = true;
    g_origBreak(self, ts * SplitFrac(g_break));
}
void SplitRenderOnly() {
    if (!g_splitFx) return;
    if (g_fx.have && g_origFx) {
        g_origFx(g_fx.self, g_fx.cam, g_fx.step * SplitFrac(g_fx));
    }
    if (g_break.have && g_origBreak) {
        // BreakObject_c::Update also counts calls: the object's frame counter (+0xC) and each piece's life (+0x70,
        // pieces of 0x74 bytes at +8, count at +4). Extra calls must not age them.
        constexpr int MaxObjs = 64, MaxPieces = 128;
        static uint32_t ctr[MaxObjs], life[MaxObjs][MaxPieces];
        static uint8_t* pieces[MaxObjs];
        static int count[MaxObjs];
        auto* objs = static_cast<uint8_t*>(g_break.self);
        __try {
            for (int i = 0; i < MaxObjs; ++i) {
                uint8_t* o = objs + 0x20 * i;
                pieces[i] = nullptr;
                if (!o[1]) continue;
                pieces[i] = *reinterpret_cast<uint8_t**>(o + 8);
                count[i] = *reinterpret_cast<int*>(o + 4);
                ctr[i] = *reinterpret_cast<uint32_t*>(o + 0xC);
                for (int k = 0; k < count[i] && k < MaxPieces; ++k) life[i][k] = *reinterpret_cast<uint32_t*>(pieces[i] + 0x74 * k + 0x70);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
        g_origBreak(g_break.self, g_break.step * SplitFrac(g_break));
        __try {
            for (int i = 0; i < MaxObjs; ++i) {
                uint8_t* o = objs + 0x20 * i;
                // only if the object is still the same one (it may have been freed during the call)
                if (!pieces[i] || !o[1] || *reinterpret_cast<uint8_t**>(o + 8) != pieces[i] || *reinterpret_cast<int*>(o + 4) != count[i]) continue;
                *reinterpret_cast<uint32_t*>(o + 0xC) = ctr[i];
                for (int k = 0; k < count[i] && k < MaxPieces; ++k) {
                    uint32_t& l = *reinterpret_cast<uint32_t*>(pieces[i] + 0x74 * k + 0x70);
                    if (l != 0) l = life[i][k];   // a piece that just expired stays expired
                }
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
}

// ---- car shadows at medium+ visual FX (stencil shadow volumes) ----------------------------------------------------
// CStencilShadows::Process builds the shadow volumes of the cars once per tick (CGame::Process). They are built again on
// every drawn frame, after the cars were blended.
constexpr uintptr_t ADDR_StencilShadowsProcess = 0x711D90;
bool g_stencilFrame = true;
// Bikes and BMX (+0x590 == 9) build theirs from CBike::m_mLeanMatrix (+0x5CC), only computed again when the flag at
// +0x5C8 is 0; PreRender clears it, but later in the frame. It is cleared first here, so that the volume follows the
// blended bike, then matrix and flag are put back.
struct BikeLean { uint8_t* veh; uint8_t flag; float m[16]; };
constexpr int MaxBikes = 64;
BikeLean g_bikeLean[MaxBikes];
int g_bikeLeanCount = 0;
void ResetBikeLean() {
    g_bikeLeanCount = 0;
    __try {
        const uint8_t* pool = *reinterpret_cast<uint8_t* const*>(0xB74494);   // CPools::ms_pVehiclePool
        if (!pool) return;
        uint8_t* objs = *reinterpret_cast<uint8_t* const*>(pool);
        const int8_t* flags = *reinterpret_cast<const int8_t* const*>(pool + 4);
        const int size = *reinterpret_cast<const int*>(pool + 8);
        for (int i = 0; i < size && g_bikeLeanCount < MaxBikes; ++i) {
            if (flags[i] < 0) continue;   // free slot
            uint8_t* v = objs + 0xA18 * i;
            if (*reinterpret_cast<const int*>(v + 0x590) != 9) continue;
            BikeLean& b = g_bikeLean[g_bikeLeanCount++];
            b.veh = v; b.flag = v[0x5C8];
            std::memcpy(b.m, v + 0x5CC, sizeof(b.m));
            v[0x5C8] = 0;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
}
void RestoreBikeLean() {
    __try {
        for (int i = 0; i < g_bikeLeanCount; ++i) {
            BikeLean& b = g_bikeLean[i];
            std::memcpy(b.veh + 0x5CC, b.m, sizeof(b.m));
            b.veh[0x5C8] = b.flag;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {}
    g_bikeLeanCount = 0;
}
void UpdateStencilShadows() {
    if (!g_stencilFrame || *reinterpret_cast<const int*>(ADDR_GameState) != 9 || *reinterpret_cast<const uint8_t*>(ADDR_MenuActive)) return;
    ResetBikeLean();
    const uint8_t* camMat = *reinterpret_cast<uint8_t* const*>(0xB6F03C);   // TheCamera.m_matrix (or its placement)
    const float* camPos = camMat ? reinterpret_cast<const float*>(camMat + 0x30) : reinterpret_cast<const float*>(0xB6F02C);
    reinterpret_cast<bool(__cdecl*)(const float*)>(ADDR_StencilShadowsProcess)(camPos);
    RestoreBikeLean();
}

// The parts that fly off an exploding car (models 374-381) have collision data the game never filled: when the garbage
// says "has a shadow", it asked for hundreds of MB and read random memory.
using StencilObjFn = void*(__fastcall*)(void*, void*, const uint8_t*, int);
StencilObjFn g_origStencilObj = nullptr;
void* __fastcall HookedStencilObj(void* self, void* edx, const uint8_t* entity, int type) {
    const int model = *reinterpret_cast<const int16_t*>(entity + 0x22);
    return model >= 374 && model <= 381 ? nullptr : g_origStencilObj(self, edx, entity, type);
}
bool HookStencilObjects() {
    bool ok = true;
    for (uintptr_t site : {0x711713u, 0x7118F8u, 0x711C21u, 0x711D3Au})
        ok = HookCall(site, reinterpret_cast<void*>(&HookedStencilObj), reinterpret_cast<void**>(&g_origStencilObj), 0x711280) && ok;
    return ok;
}

// CAudioEngine::Service costs 1.3-2 ms with dense traffic: once per tick, as in the original game, not once per drawn
// frame. The RW call after it is hooked for the profiler only (Telemetry=1).
constexpr uintptr_t SITE_Audio = 0x53E98B, EXPECT_Audio = 0x507750, SITE_RwBegin = 0x53E997, EXPECT_RwBegin = 0x7354E0;
using ThisFn = void(__fastcall*)(void*, void*);
using RwBeginFn = int(__cdecl*)(void*);
ThisFn g_origAudio = nullptr;
RwBeginFn g_origRwBegin = nullptr;
// It runs on the drawn frame after each tick, so its cost does not add to the simulation's. Two ticks in a row (menus,
// hitches): the pending update runs at once.
bool g_audioTickRate = true, g_audioPending = false;
void ServeAudio(void* self, void* edx);
void __fastcall HookedAudio(void* self, void* edx) {
    if (!(g_audioTickRate && g_logicHz > 0)) g_origAudio(self, edx);
    else if (!g_renderOnly) {
        if (g_audioPending) ServeAudio(self, edx);
        g_audioPending = true;
    } else if (g_audioPending) {
        ServeAudio(self, edx);
        g_audioPending = false;
    }
    Telemetry::Stamp(Telemetry::M_AudioEnd);
}
int __cdecl HookedRwBegin(void* p) { const int r = g_origRwBegin(p); Telemetry::Stamp(Telemetry::M_RwBeginEnd); return r; }

// ---- birds ----------------------------------------------------------------------------------------------------
// CBirds::Update, in the tick, moves the 6 birds (position +0, heading +0x1C, in use +0x37); their wings flap with the
// game clock. Around the render they are blended and the clock is moved ahead.
constexpr uintptr_t SITE_Birds1 = 0x53DE1C, SITE_Birds2 = 0x53E170, EXPECT_Birds = 0x712810, ADDR_Birds = 0xC6A8B0;
constexpr int NumBirds = 6, BirdStride = 0x44;
VoidFn g_origBirds1 = nullptr, g_origBirds2 = nullptr;
struct BirdState { float p[3]; float h; bool used; };
BirdState g_birdPrev[NumBirds], g_birdCurr[NumBirds];
unsigned g_birdTick = ~0u;
uint8_t* Bird(int i) { return reinterpret_cast<uint8_t*>(ADDR_Birds + BirdStride * i); }
void ReadBird(int i, BirdState& b) {
    std::memcpy(b.p, Bird(i), 12);
    b.h = *reinterpret_cast<const float*>(Bird(i) + 0x1C);
    b.used = Bird(i)[0x37] != 0;
}
void RenderBirds(VoidFn orig) {
    if (!g_interpolate || g_logicHz <= 0) { orig(); return; }
    if (g_birdTick != g_ticks) {   // first draw after a tick: the array holds the new tick's state
        const bool first = g_birdTick == ~0u;
        g_birdTick = g_ticks;
        for (int i = 0; i < NumBirds; ++i) {
            BirdState now; ReadBird(i, now);
            const float d[3] = {now.p[0] - g_birdCurr[i].p[0], now.p[1] - g_birdCurr[i].p[1], now.p[2] - g_birdCurr[i].p[2]};
            const bool fresh = first || !g_birdCurr[i].used || !now.used || d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 100.0f;
            g_birdPrev[i] = fresh ? now : g_birdCurr[i];
            g_birdCurr[i] = now;
        }
    }
    const float t = TickAlpha();
    BirdState saved[NumBirds];
    for (int i = 0; i < NumBirds; ++i) {
        ReadBird(i, saved[i]);
        const BirdState& a = g_birdPrev[i]; const BirdState& b = g_birdCurr[i];
        if (!saved[i].used || !b.used) continue;
        float* pos = reinterpret_cast<float*>(Bird(i));
        for (int k = 0; k < 3; ++k) pos[k] = a.p[k] + (b.p[k] - a.p[k]) * t;
        float dh = b.h - a.h;
        while (dh > 3.14159265f) dh -= 6.2831853f;
        while (dh < -3.14159265f) dh += 6.2831853f;
        *reinterpret_cast<float*>(Bird(i) + 0x1C) = a.h + dh * t;
    }
    { ClockShift shift; orig(); }
    for (int i = 0; i < NumBirds; ++i) {
        if (!saved[i].used) continue;
        std::memcpy(Bird(i), saved[i].p, 12);
        *reinterpret_cast<float*>(Bird(i) + 0x1C) = saved[i].h;
    }
}
void __cdecl HookedBirds1() { RenderBirds(g_origBirds1); }
void __cdecl HookedBirds2() { RenderBirds(g_origBirds2); }

// ---- broken glass ---------------------------------------------------------------------------------------------
// The falling pieces (CFallingGlassPane: matrix +0, in use +0x6D) are moved by CGlass::Update in the tick: blended around
// the render.
constexpr uintptr_t SITE_Glass1 = 0x53DE21, SITE_Glass2 = 0x53E17F, EXPECT_Glass = 0x71CE20, ADDR_Panes = 0xC71BF8;
constexpr int NumPanes = 45, PaneStride = 0x70;
VoidFn g_origGlass1 = nullptr, g_origGlass2 = nullptr;
struct PaneState { float m[16]; bool used; };
PaneState g_panePrev[NumPanes], g_paneCurr[NumPanes];
unsigned g_paneTick = ~0u;
float* Pane(int i) { return reinterpret_cast<float*>(ADDR_Panes + PaneStride * i); }
bool PaneUsed(int i) { return reinterpret_cast<const uint8_t*>(Pane(i))[0x6D] != 0; }
void BlendAxis(const float* a, const float* b, float t, float* o) {
    const float la = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]), lb = std::sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
    for (int k = 0; k < 3; ++k) o[k] = a[k] + (b[k] - a[k]) * t;
    const float l = std::sqrt(o[0] * o[0] + o[1] * o[1] + o[2] * o[2]);
    if (l > 1e-6f) { const float want = la + (lb - la) * t; for (int k = 0; k < 3; ++k) o[k] *= want / l; }
}
void RenderGlass(VoidFn orig) {
    if (!g_interpolate || g_logicHz <= 0) { orig(); return; }
    if (g_paneTick != g_ticks) {
        g_paneTick = g_ticks;
        for (int i = 0; i < NumPanes; ++i) {
            PaneState now; std::memcpy(now.m, Pane(i), sizeof now.m); now.used = PaneUsed(i);
            const float* c = g_paneCurr[i].m;
            const float d[3] = {now.m[12] - c[12], now.m[13] - c[13], now.m[14] - c[14]};
            const bool fresh = !g_paneCurr[i].used || !now.used || d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 25.0f;
            g_panePrev[i] = fresh ? now : g_paneCurr[i];
            g_paneCurr[i] = now;
        }
    }
    const float t = TickAlpha();
    float saved[NumPanes][16]; bool set[NumPanes];
    for (int i = 0; i < NumPanes; ++i) {
        set[i] = PaneUsed(i) && g_paneCurr[i].used;
        if (!set[i]) continue;
        float* m = Pane(i);
        std::memcpy(saved[i], m, sizeof saved[i]);
        const float* a = g_panePrev[i].m; const float* b = g_paneCurr[i].m;
        for (int r = 0; r < 3; ++r) BlendAxis(a + r * 4, b + r * 4, t, m + r * 4);
        for (int k = 0; k < 3; ++k) m[12 + k] = a[12 + k] + (b[12 + k] - a[12 + k]) * t;
    }
    orig();
    for (int i = 0; i < NumPanes; ++i) if (set[i]) std::memcpy(Pane(i), saved[i], sizeof saved[i]);
}
void __cdecl HookedGlass1() { RenderGlass(g_origGlass1); }
void __cdecl HookedGlass2() { RenderGlass(g_origGlass2); }

// ---- water cannons (fire truck, SWAT tank) ----------------------------------------------------------------------
// CWaterCannon: newest point +4, 32 points of the jet +0x0C, their speeds +0x18C, point alive +0x30C. Each tick frees the
// oldest point, moves the others and adds one at the nozzle; CWaterCannons::Render draws three ribbons through them.
// Around it:
//   - each point is put at the blend; the newest one follows the nozzle, the oldest slides onto the next one;
//   - the camera matrix is blended (the first ribbon faces it);
//   - the width and fade of a segment use its place along the jet plus alpha (cave);
//   - the random directions of the two other ribbons are picked once per tick and blended (rand hook);
//   - the segment that hits something stops at the hit (line hook): the end went back and forth by a whole segment;
//   - segments up to 10 m are drawn instead of 5 m, a length they reach on a moving truck.
constexpr uintptr_t SITE_Cannons1 = 0x53DE26, SITE_Cannons2 = 0x53E1A5, EXPECT_Cannons = 0x729B30, ADDR_Cannons = 0xC80740;
constexpr int NumCannons = 3, CannonStride = 0x3CC, CannonPoints = 32;
VoidFn g_origCannons1 = nullptr, g_origCannons2 = nullptr;
bool BeginCamMatrixBlend();
void EndCamMatrixBlend();

// Segment j ([esp+0x2C]) gets the width j*j/32 + 3 and the alpha 64 * (1 - j/32): the cave uses j + alpha.
constexpr uintptr_t SITE_CannonFade = 0x7290C2, SITE_CannonMaxSeg = 0x728F04;
float g_cannonSegOff = 0.0f;
float g_cannonMaxSeg2 = 100.0f;   // squared length; the game uses 25 (0x858FE8)
__declspec(naked) void CannonFadeCave() {
    __asm {
        movsx eax, word ptr [esp + 0x2C]
        mov [esp + 0x18], eax
        mov ecx, eax
        imul ecx, eax
        mov [esp + 0x10], ecx
        fild dword ptr [esp + 0x18]
        fadd dword ptr [g_cannonSegOff]
        fld st(0)
        fmul st(0), st(0)
        fmul dword ptr ds:[0x864E10]      ; 1/32
        fadd dword ptr ds:[0x858B3C]      ; 3
        fxch st(1)
        fmul dword ptr ds:[0x864E10]
        fmul dword ptr ds:[0x859A44]      ; 64
        fsubr dword ptr ds:[0x859A44]
        push 0x7290FA
        ret
    }
}
bool PatchCannonRender() {
    uint8_t* fade = reinterpret_cast<uint8_t*>(SITE_CannonFade);
    uint8_t* maxSeg = reinterpret_cast<uint8_t*>(SITE_CannonMaxSeg);
    static const uint8_t expectFade[] = {0x0F, 0xBF, 0x44, 0x24, 0x2C, 0x8B, 0xC8, 0x0F, 0xAF, 0xC8};
    static const uint8_t expectMaxSeg[] = {0xD8, 0x1D, 0xE8, 0x8F, 0x85, 0x00};
    if (std::memcmp(fade, expectFade, sizeof expectFade) != 0 || std::memcmp(maxSeg, expectMaxSeg, sizeof expectMaxSeg) != 0)
        return false;
    DWORD old;
    if (!VirtualProtect(fade, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    fade[0] = 0xE9;
    *reinterpret_cast<int32_t*>(fade + 1) = int32_t(reinterpret_cast<uintptr_t>(&CannonFadeCave) - (SITE_CannonFade + 5));
    VirtualProtect(fade, 5, old, &old);
    if (!VirtualProtect(maxSeg, 6, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<float**>(maxSeg + 2) = &g_cannonMaxSeg2;
    VirtualProtect(maxSeg, 6, old, &old);
    FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    return true;
}

// The two random directions: six rand() calls. CWaterCannon* is at [esp+0x30] of the caller.
constexpr uintptr_t SITE_CannonRand[6] = {0x728FD2, 0x728FE9, 0x729000, 0x72904A, 0x729061, 0x729078};
constexpr uintptr_t EXPECT_Rand = 0x821B1E;
using RandFn = int(__cdecl*)();
RandFn g_origCannonRand[6] = {};   // one per call site
bool g_cannonRandOn = false;
int g_cannonRand[NumCannons][6], g_cannonRandPrev[NumCannons][6];
unsigned g_cannonRandSeed = 0x2545F491u;
int CannonRandNext() {
    g_cannonRandSeed = g_cannonRandSeed * 214013u + 2531011u;
    return int((g_cannonRandSeed >> 16) & 0x7FFF);
}
template <int K> int __cdecl HookedCannonRand() {   // K: which of the six calls
    if (!g_cannonRandOn) return g_origCannonRand[K]();
    const uintptr_t frame = reinterpret_cast<uintptr_t>(_AddressOfReturnAddress()) + 4;
    const int c = int((*reinterpret_cast<const uintptr_t*>(frame + 0x30) - ADDR_Cannons) / CannonStride);
    if (c < 0 || c >= NumCannons) return g_origCannonRand[K]();
    const int prev = g_cannonRandPrev[c][K];
    return prev + int(float(g_cannonRand[c][K] - prev) * g_cannonSegOff);
}
bool HookCannonRand() {
    void* const hooks[6] = {reinterpret_cast<void*>(&HookedCannonRand<0>), reinterpret_cast<void*>(&HookedCannonRand<1>),
                            reinterpret_cast<void*>(&HookedCannonRand<2>), reinterpret_cast<void*>(&HookedCannonRand<3>),
                            reinterpret_cast<void*>(&HookedCannonRand<4>), reinterpret_cast<void*>(&HookedCannonRand<5>)};
    for (int k = 0; k < 6; ++k)
        if (!HookCall(SITE_CannonRand[k], hooks[k], reinterpret_cast<void**>(&g_origCannonRand[k]), EXPECT_Rand))
            return false;
    return true;
}

// The line test of a segment: the jet stops at the first segment that hits. The game tests from the far end to the near
// one: a far end inside a vehicle was not seen, and the jet ran on to the next segment. Tested from the near end, 5 cm
// further than the segment, so that a surface at the join of two segments is not missed.
constexpr uintptr_t SITE_CannonLine = 0x72931A, EXPECT_CannonLine = 0x56BA00, ADDR_CannonVerts = 0xC80550;
using LineOfSightFn = bool(__cdecl*)(const float*, const float*, float*, void**, int, int, int, int, int, int, int, int);
LineOfSightFn g_origCannonLine = nullptr;
bool __cdecl HookedCannonLine(const float* far_, const float* near_, float* hit, void** entity, int a, int b, int c, int d, int e, int f, int g, int h) {
    if (!g_cannonRandOn) return g_origCannonLine(far_, near_, hit, entity, a, b, c, d, e, f, g, h);
    const float dir[3] = {far_[0] - near_[0], far_[1] - near_[1], far_[2] - near_[2]};
    const float len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    const float more = len > 0.01f ? 0.05f / len : 0.0f;
    const float to[3] = {far_[0] + dir[0] * more, far_[1] + dir[1] * more, far_[2] + dir[2] * more};
    if (!g_origCannonLine(near_, to, hit, entity, a, b, c, d, e, f, g, h)) return false;
    for (int ribbon = 0; ribbon < 3; ++ribbon)
        for (int v = 2; v < 4; ++v) {   // four vertices of 0x24 bytes per ribbon, the last two at the far end
            float* p = reinterpret_cast<float*>(ADDR_CannonVerts + 0x24 * (4 * ribbon + v));
            for (int k = 0; k < 3; ++k) p[k] += hit[k] - far_[k];
        }
    return true;
}

void RenderCannons(VoidFn orig) {
    if (!g_interpolate || g_logicHz <= 0 || g_tickStep <= 0.0f) { orig(); return; }
    static float saved[NumCannons][CannonPoints][3];
    static float emitPrev[NumCannons][3], emitCurr[NumCannons][3];   // nozzle at the last two ticks
    static int lastCur[NumCannons];
    static bool emitOk[NumCannons];
    static unsigned cannonTick = ~0u;
    const bool newTick = cannonTick != g_ticks;
    cannonTick = g_ticks;
    const float alpha = TickAlpha(), back = g_tickStep * (1.0f - alpha);
    for (int c = 0; c < NumCannons; ++c) {
        uint8_t* w = reinterpret_cast<uint8_t*>(ADDR_Cannons + CannonStride * c);
        if (!*reinterpret_cast<const int*>(w)) { emitOk[c] = false; continue; }
        float* pts = reinterpret_cast<float*>(w + 0x0C);
        const float* spd = reinterpret_cast<const float*>(w + 0x18C);
        const uint8_t* alive = w + 0x30C;
        const int cur = *reinterpret_cast<const int16_t*>(w + 4) & 31;
        if (newTick) {
            for (int k = 0; k < 6; ++k) {
                const int now = CannonRandNext();
                g_cannonRandPrev[c][k] = emitOk[c] ? g_cannonRand[c][k] : now;
                g_cannonRand[c][k] = now;
            }
            const bool added = emitOk[c] && cur != lastCur[c] && alive[cur];
            std::memcpy(emitPrev[c], added ? emitCurr[c] : pts + cur * 3, 12);
            std::memcpy(emitCurr[c], pts + cur * 3, 12);
            emitOk[c] = alive[cur] != 0;
            lastCur[c] = cur;
        }
        std::memcpy(saved[c], pts, sizeof saved[c]);
        for (int i = 0; i < CannonPoints; ++i) {
            if (!alive[i]) continue;
            float* p = pts + i * 3;
            if (i == cur && emitOk[c])
                for (int k = 0; k < 3; ++k) p[k] = emitPrev[c][k] + (emitCurr[c][k] - emitPrev[c][k]) * alpha;
            else
                for (int k = 0; k < 3; ++k) p[k] -= spd[i * 3 + k] * back;
        }
        if (emitOk[c]) {   // the oldest point (o) slides onto the next one (n): it is freed at the next tick
            int o = -1, n = -1;
            for (int k = 1; k < CannonPoints && n < 0; ++k) {
                const int i = (cur + k) & 31;
                if (!alive[i]) continue;
                if (o < 0) o = i; else n = i;
            }
            if (o >= 0 && n >= 0 && n != cur)
                for (int k = 0; k < 3; ++k) pts[o * 3 + k] += (pts[n * 3 + k] - pts[o * 3 + k]) * alpha;
        }
    }
    const bool cam = BeginCamMatrixBlend();
    g_cannonSegOff = alpha;
    g_cannonRandOn = true;
    orig();
    g_cannonRandOn = false;
    g_cannonSegOff = 0.0f;
    if (cam) EndCamMatrixBlend();
    for (int c = 0; c < NumCannons; ++c) {
        uint8_t* w = reinterpret_cast<uint8_t*>(ADDR_Cannons + CannonStride * c);
        if (*reinterpret_cast<const int*>(w)) std::memcpy(w + 0x0C, saved[c], sizeof saved[c]);
    }
}
void DrawCannons(VoidFn orig) {
    g_dropFx = g_effectTiming && g_logicHz > 0 && g_renderOnly;
    RenderCannons(orig);
    g_dropFx = false;
}
void __cdecl HookedCannons1() { DrawCannons(g_origCannons1); }
void __cdecl HookedCannons2() { DrawCannons(g_origCannons2); }

// ---- effects that move a fixed amount per drawn frame ------------------------------------------------------------------
// Rain streaks (CWeather::RenderRainStreaks) and heat haze (CPostEffects::HeatHazeFX) move their drops and patches inside
// their draw function. They advance on the tick frames only; the frames in between draw the same picture again from the
// current camera (same state before the call, same random numbers), then the state after the tick is put back.
struct ReplayBlock { uint8_t* p; size_t n; };
uint32_t* RandState() { return reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*(__cdecl*)()>(0x827B3D)() + 0x14); }   // the seed of rand()
template <size_t Bytes> struct Replay {
    uint8_t before[Bytes], after[Bytes];
    uint32_t seed = 0;
    unsigned tick = 0;
    bool have = false;
    static void Copy(uint8_t* buf, const ReplayBlock* b, int count, bool save) {
        for (int i = 0; i < count; buf += b[i].n, ++i) { if (save) std::memcpy(buf, b[i].p, b[i].n); else std::memcpy(b[i].p, buf, b[i].n); }
    }
    // between(before, after): moves what is drawn again to this frame's place
    template <class F, class G> void Run(const ReplayBlock* b, int count, F draw, G between) {
        uint32_t* rnd = RandState();
        if (!g_renderOnly) {
            Copy(before, b, count, true);
            seed = *rnd; tick = g_ticks; have = true;
            draw();
            return;
        }
        const uint32_t seedNow = *rnd;
        Copy(after, b, count, true);
        if (have && tick == g_ticks) { Copy(before, b, count, false); *rnd = seed; between(before, after); }
        draw();
        Copy(after, b, count, false);
        *rnd = seedNow;
    }
};
constexpr uintptr_t SITE_Rain = 0x53E126, EXPECT_Rain = 0x72AF70, SITE_HeatHaze = 0x705116, EXPECT_HeatHaze = 0x701780;
constexpr uintptr_t ADDR_RainArrays = 0xC81414;   // uint8* fade[32], then int32* z, y, x [32]; allocated on first use
constexpr uintptr_t ADDR_RainCount = 0xC812B0, ADDR_HazePatches = 0xC3F868;   // int; int32 speed, y, x [180]
VoidFn g_origRain = nullptr;
void (__cdecl* g_origHeatHaze)(float, uint32_t) = nullptr;
void __cdecl HookedRain() {
    uint8_t* const* a = reinterpret_cast<uint8_t* const*>(ADDR_RainArrays);
    if (g_logicHz <= 0 || !a[0] || !a[1] || !a[2] || !a[3]) { g_origRain(); return; }
    static Replay<4 + 32 + 3 * 128> replay;
    const ReplayBlock b[5] = { {reinterpret_cast<uint8_t*>(ADDR_RainCount), 4}, {a[0], 32}, {a[1], 128}, {a[2], 128}, {a[3], 128} };
    replay.Run(b, 5, [] { g_origRain(); }, [](const uint8_t*, const uint8_t*) {});   // see HookedRainDraw
}
void __cdecl HookedHeatHaze(float intensity, uint32_t alphaMask) {
    if (g_logicHz <= 0 || g_tickStep <= 0.0f) { g_origHeatHaze(intensity, alphaMask); return; }
    static Replay<3 * 0x2D0> replay;
    const ReplayBlock b[1] = { {reinterpret_cast<uint8_t*>(ADDR_HazePatches), 3 * 0x2D0} };
    float& step = *reinterpret_cast<float*>(ADDR_TimeStepF);
    const float saved = step;
    step = g_tickStep;
    replay.Run(b, 1, [&] { g_origHeatHaze(intensity, alphaMask); }, [](const uint8_t* before, const uint8_t* after) {
        auto* y = reinterpret_cast<int32_t*>(ADDR_HazePatches + 0x2D0);   // pixels; the patches rise, then start again lower
        const auto* y0 = reinterpret_cast<const int32_t*>(before + 0x2D0); const auto* y1 = reinterpret_cast<const int32_t*>(after + 0x2D0);
        for (int i = 0; i < 180; ++i) if (y1[i] < y0[i]) y[i] = y0[i] + int32_t(float(y1[i] - y0[i]) * TickAlpha());
    });
    step = saved;
}

// Lock-on triangles (CWeaponEffects::Render). Their place, stored per player by the tick (gCrossHair: active +0,
// position +8), is blended while they are drawn. They turn by a fixed angle per drawn frame (0.05 rad; 0.75 rad and 10%
// smaller each once the lock ends): the function reads these amounts from here, cut to the frame's share of a tick.
constexpr uintptr_t SITE_LockOn1 = 0x53DE66, SITE_LockOn2 = 0x53E1E0, EXPECT_LockOn = 0x742CF0, ADDR_CrossHairs = 0xC8A838;
VoidFn g_origLockOn1 = nullptr, g_origLockOn2 = nullptr;
float g_lockTurn = 0.05f, g_lockEndTurn = 0.75f, g_lockEndSize = 0.9f;
bool PatchLockOnTurn() {
    struct { uintptr_t site; uint8_t expect[6]; float* value; } const at[3] = {
        {0x74353B, {0xD8, 0x05, 0x28, 0x8C, 0x85, 0x00}, &g_lockTurn},      // fadd dword ptr [0x858C28] = 0.05
        {0x743517, {0xD8, 0x05, 0x34, 0x8F, 0x85, 0x00}, &g_lockEndTurn},   // fadd dword ptr [0x858F34] = 0.75
        {0x74352D, {0xD8, 0x0D, 0x20, 0x8C, 0x85, 0x00}, &g_lockEndSize},   // fmul dword ptr [0x858C20] = 0.9
    };
    for (const auto& a : at)
        if (std::memcmp(reinterpret_cast<const void*>(a.site), a.expect, 6) != 0) {
            Log("lock-on turn speed patch: unexpected code at %08X, skipped", unsigned(a.site));
            return false;
        }
    for (const auto& a : at) {
        auto* p = reinterpret_cast<uint8_t*>(a.site);
        DWORD old;
        if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old)) return false;
        *reinterpret_cast<float**>(p + 2) = a.value;
        VirtualProtect(p, 6, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, 6);
    }
    return true;
}
void DrawLockOn(VoidFn orig) {
    static SplitState split;
    const float share = g_logicHz > 0 ? SplitFrac(split) : 1.0f;
    g_lockTurn = 0.05f * share;
    g_lockEndTurn = 0.75f * share;
    g_lockEndSize = std::pow(0.9f, share);
    if (!g_interpolate || g_logicHz <= 0) { orig(); return; }
    static struct { bool on; float prev[3], curr[3], real[3]; } mark[2];
    static unsigned tick = ~0u;
    const bool newTick = tick != g_ticks;
    tick = g_ticks;
    const float t = TickAlpha();
    for (int i = 0; i < 2; ++i) {
        const uint8_t* c = reinterpret_cast<const uint8_t*>(ADDR_CrossHairs + 0x2C * i);
        float* pos = reinterpret_cast<float*>(ADDR_CrossHairs + 0x2C * i + 8);
        auto& m = mark[i];
        std::memcpy(m.real, pos, 12);
        if (!c[0]) { m.on = false; continue; }
        if (newTick || !m.on) {
            const float d[3] = {pos[0] - m.curr[0], pos[1] - m.curr[1], pos[2] - m.curr[2]};
            const bool fresh = !m.on || d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 4.0f;   // a new target
            std::memcpy(m.prev, fresh ? pos : m.curr, 12);
            std::memcpy(m.curr, pos, 12);
            m.on = true;
        }
        for (int k = 0; k < 3; ++k) pos[k] = m.prev[k] + (m.curr[k] - m.prev[k]) * t;
    }
    { ClockShift shift; orig(); }
    for (int i = 0; i < 2; ++i) std::memcpy(reinterpret_cast<void*>(ADDR_CrossHairs + 0x2C * i + 8), mark[i].real, 12);
}
void __cdecl HookedLockOn1() { DrawLockOn(g_origLockOn1); }
void __cdecl HookedLockOn2() { DrawLockOn(g_origLockOn2); }

// Models that just loaded fade in: CEntity::PreRender adds 16 to the opacity of the model (CBaseModelInfo +0xC) per drawn
// frame, half a second in all at 30 fps. The 16 are spread over the frames of a tick.
constexpr uintptr_t SITE_ModelFade = 0x536012;
float g_fadeRest = 0.0f;
uint32_t g_fadeStep = 16;
void UpdateFadeStep() {
    const float f = 16.0f * g_drawShare + g_fadeRest;
    g_fadeStep = uint32_t(f);
    g_fadeRest = f - float(g_fadeStep);
}
__declspec(naked) void ModelFadeStub() {   // edi = the model info; only eax is free
    __asm {
        movzx eax, byte ptr [edi + 0Ch]
        add eax, g_fadeStep
        cmp eax, 0FFh
        jbe store
        mov eax, 0FFh
    store:
        mov byte ptr [edi + 0Ch], al
        ret
    }
}
bool PatchModelFade() {
    static const uint8_t expect[18] = {0x8A, 0x47, 0x0C, 0x3C, 0xEF, 0x73, 0x07, 0x04, 0x10, 0x88, 0x47, 0x0C, 0xEB, 0x04, 0xC6, 0x47, 0x0C, 0xFF};
    auto* p = reinterpret_cast<uint8_t*>(SITE_ModelFade);
    if (std::memcmp(p, expect, sizeof expect) != 0) { Log("model fade patch: unexpected code at %08X, skipped", unsigned(SITE_ModelFade)); return false; }
    DWORD old;
    if (!VirtualProtect(p, sizeof expect, PAGE_EXECUTE_READWRITE, &old)) return false;
    p[0] = 0xE8;   // call ModelFadeStub; jmp over the rest
    *reinterpret_cast<int32_t*>(p + 1) = int32_t(reinterpret_cast<uintptr_t>(&ModelFadeStub) - (SITE_ModelFade + 5));
    p[5] = 0xEB; p[6] = sizeof expect - 7;
    VirtualProtect(p, sizeof expect, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, sizeof expect);
    return true;
}
// A helicopter low over the ground scares the people around: CVehicle::DoHeliDustEffect (from PreRender) posts that event
// when the frame counter is a multiple of 20, so every drawn frame of such a tick posted a copy, in a list of 16 shared
// with the gunshots. It reads this counter instead, never a multiple of 20 between two ticks.
constexpr uintptr_t SITE_DustEvent = 0x6B082E;   // mov eax, [0xB7CB4C]
uint32_t g_dustCounter = 1;
bool PatchDustEvent() {
    static const uint8_t expect[5] = {0xA1, 0x4C, 0xCB, 0xB7, 0x00};
    auto* p = reinterpret_cast<uint8_t*>(SITE_DustEvent);
    if (std::memcmp(p, expect, sizeof expect) != 0) { Log("helicopter alert patch: unexpected code at %08X, skipped", unsigned(SITE_DustEvent)); return false; }
    DWORD old;
    if (!VirtualProtect(p, sizeof expect, PAGE_EXECUTE_READWRITE, &old)) return false;
    *reinterpret_cast<uint32_t*>(p + 1) = uint32_t(reinterpret_cast<uintptr_t>(&g_dustCounter));
    VirtualProtect(p, sizeof expect, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, sizeof expect);
    return true;
}
// SteadyStreetLamps=1: the lamps with flash mode 1 ("random flashing", 351 of them in Las Venturas) stay lit.
// CEntity::ProcessLightsForEntity jumps by mode through this table: mode 1 goes where mode 0 (always lit) goes.
constexpr uintptr_t ADDR_LampModes = 0x6FD4AC;
void PatchSteadyLamps() {
    auto* table = reinterpret_cast<uint32_t*>(ADDR_LampModes);
    DWORD old;
    if (table[0] != 0x6FCBDC || table[1] != 0x6FCB3F || !VirtualProtect(table, 8, PAGE_EXECUTE_READWRITE, &old)) {
        Log("street lamps: unexpected code at %08X, skipped", unsigned(ADDR_LampModes));
        return;
    }
    table[1] = table[0];
    VirtualProtect(table, 8, old, &old);
    Log("street lamps do not flicker (SteadyStreetLamps=1)");
}
// Lens flares (CCoronas::Render) take a random brightness per light on every drawn frame: each light (EDI, 64 of 0x3C
// bytes) keeps the one of its tick.
constexpr uintptr_t SITE_FlareRand = 0x6FB319;
void* g_origFlareRand = nullptr;
int __cdecl FlareRand(uintptr_t light) {
    static struct { uintptr_t light; unsigned tick; int value; } kept[64];
    auto& k = kept[(light / 0x3C) & 63];
    if (k.light != light || k.tick != g_ticks) { k.value = reinterpret_cast<int(__cdecl*)()>(g_origFlareRand)(); k.light = light; k.tick = g_ticks; }
    return k.value;
}
__declspec(naked) void HookedFlareRand() {
    __asm {
        push edi
        call FlareRand
        add esp, 4
        ret
    }
}
// ---- wingtip trails of planes (and the other motion streaks) ----------------------------------------------------
// CMotionBlurStreaks: id +0, three points of the left edge +8 and of the right edge +0x2C (now, one and two ticks ago).
// The first point follows the shown wing on every drawn frame, the two others only shift on ticks: while the ribbon is
// drawn they are moved along the path, to stay one and two ticks behind the wing.
constexpr uintptr_t SITE_StreakRender = 0x726AD0, EXPECT_StreakRender = 0x7240E0, ADDR_Streaks = 0xC7CA08;
constexpr int NumStreaks = 4, StreakStride = 0x54;
struct StreakPast { uint32_t id = 0; unsigned tick = 0; bool full = false, haveOld = false; float one[2][3] = {}, two[2][3] = {}, old[2][3] = {}; };
StreakPast g_streaks[NumStreaks];
VoidFn g_origStreakRender = nullptr;
void __cdecl HookedStreakRender() {
    float saved[NumStreaks][2][2][3];
    bool moved[NumStreaks] = {};
    const float a = TickAlpha();
    for (int i = 0; i < NumStreaks; ++i) {
        uint8_t* s = reinterpret_cast<uint8_t*>(ADDR_Streaks + i * StreakStride);
        StreakPast& h = g_streaks[i];
        const uint32_t id = *reinterpret_cast<const uint32_t*>(s);
        if (!id) { h = StreakPast{}; continue; }
        if (h.id != id) { h = StreakPast{}; h.id = id; h.tick = g_ticks; }
        float* one[2] = {reinterpret_cast<float*>(s + 0x14), reinterpret_cast<float*>(s + 0x38)};
        float* two[2] = {reinterpret_cast<float*>(s + 0x20), reinterpret_cast<float*>(s + 0x44)};
        const bool full = s[0x51] && s[0x52];
        if (h.tick != g_ticks) {   // shifted since: what was two ticks ago is three ticks ago now
            h.haveOld = h.full && full && std::memcmp(two[0], h.one[0], 12) == 0 && std::memcmp(two[1], h.one[1], 12) == 0;
            std::memcpy(h.old, h.two, sizeof h.old);
            h.tick = g_ticks;
        }
        h.full = full;
        for (int e = 0; e < 2; ++e) { std::memcpy(h.one[e], one[e], 12); std::memcpy(h.two[e], two[e], 12); }
        if (!h.haveOld || !g_interpolate) continue;
        const float jump[3] = {h.two[0][0] - h.old[0][0], h.two[0][1] - h.old[0][1], h.two[0][2] - h.old[0][2]};
        if (jump[0] * jump[0] + jump[1] * jump[1] + jump[2] * jump[2] > 400.0f) continue;   // 20 m in a tick: teleported
        moved[i] = true;
        for (int e = 0; e < 2; ++e) {
            std::memcpy(saved[i][0][e], one[e], 12); std::memcpy(saved[i][1][e], two[e], 12);
            for (int k = 0; k < 3; ++k) {
                one[e][k] = h.two[e][k] + (h.one[e][k] - h.two[e][k]) * a;
                two[e][k] = h.old[e][k] + (h.two[e][k] - h.old[e][k]) * a;
            }
        }
    }
    g_origStreakRender();
    for (int i = 0; i < NumStreaks; ++i) if (moved[i]) {
        uint8_t* s = reinterpret_cast<uint8_t*>(ADDR_Streaks + i * StreakStride);
        for (int e = 0; e < 2; ++e) {
            std::memcpy(s + 0x14 + 0x24 * e, saved[i][0][e], 12);
            std::memcpy(s + 0x20 + 0x24 * e, saved[i][1][e], 12);
        }
    }
}
// ---- counters moved once per drawn frame --------------------------------------------------------------------------
// Whole-number counters only move on the frame of a tick, the others by the frame's share of a tick.
bool g_effectTick = true;       // this frame ran a tick
float g_effectShare = 1.0f;     // the share of a tick it stands for
float g_uvStep = 0.0f, g_cloudStep = 0.0f;
constexpr uintptr_t ADDR_CloudSpeed = 0x8D5390;
void UpdateEffectStep() {
    const bool split = g_logicHz > 0;
    g_effectTick = !(split && g_renderOnly);
    g_effectShare = split ? g_drawShare : 1.0f;
    g_uvStep = (split ? g_tickStep : *reinterpret_cast<const float*>(ADDR_TimeStepF)) * g_effectShare;
    g_cloudStep = *reinterpret_cast<const float*>(ADDR_CloudSpeed) * g_effectShare;
}
// Replaces `size` bytes of code by a call (or a jump) to `stub`, padded with NOPs.
bool PatchCode(const char* what, uintptr_t site, const uint8_t* expect, size_t size, void* stub, bool jump = false) {
    auto* p = reinterpret_cast<uint8_t*>(site);
    DWORD old;
    if (std::memcmp(p, expect, size) != 0) { Log("%s patch: unexpected code at %08X, skipped", what, unsigned(site)); return false; }
    if (!VirtualProtect(p, size, PAGE_EXECUTE_READWRITE, &old)) return false;
    p[0] = jump ? 0xE9 : 0xE8;
    *reinterpret_cast<int32_t*>(p + 1) = int32_t(reinterpret_cast<uintptr_t>(stub) - (site + 5));
    for (size_t i = 5; i < size; ++i) p[i] = 0x90;
    VirtualProtect(p, size, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, size);
    return true;
}
bool PatchByte(const char* what, uintptr_t site, uint8_t was, uint8_t now) {
    auto* p = reinterpret_cast<uint8_t*>(site);
    DWORD old;
    if (*p != was) { Log("%s patch: unexpected code at %08X, skipped", what, unsigned(site)); return false; }
    if (!VirtualProtect(p, 1, PAGE_EXECUTE_READWRITE, &old)) return false;
    *p = now;
    VirtualProtect(p, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 1);
    return true;
}
// Points a float operand at `now` instead of `was`.
bool PatchOperand(const char* what, uintptr_t operand, uintptr_t was, float* now) {
    auto* p = reinterpret_cast<uintptr_t*>(operand);
    DWORD old;
    if (*p != was) { Log("%s patch: unexpected code at %08X, skipped", what, unsigned(operand)); return false; }
    if (!VirtualProtect(p, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    *p = reinterpret_cast<uintptr_t>(now);
    VirtualProtect(p, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 4);
    return true;
}
// Rain grain (0x704FD2): its strength moves by 1 towards the rain's.
__declspec(naked) void RainGrainStub() {
    __asm {
        cmp byte ptr [g_effectTick], 0
        je skip
        fld dword ptr ds:[0xC81324]
        push 0x704FD8
        ret
    skip:
        push 0x705016
        ret
    }
}
// Flash of the photo camera (0x721C10): 20 steps, the counter in ecx is raised right after.
__declspec(naked) void PhotoFlashStub() {
    __asm {
        mov ecx, dword ptr ds:[0xC7C710]
        cmp byte ptr [g_effectTick], 0
        jne done
        dec ecx
    done:
        ret
    }
}
// Removed objects fade out (CObject::PreRender, 0x59FDF3): 16 less opacity.
__declspec(naked) void ObjectFadeStub() {
    __asm {
        sub eax, g_fadeStep
        jns done
        xor eax, eax
    done:
        ret
    }
}
// New mission timers and counters flash for 50 steps (0x58B353, 0x58B4E3).
__declspec(naked) void HudFlashStub() {
    __asm {
        cmp byte ptr [g_effectTick], 0
        je same
        inc ax
    same:
        cmp ax, 50
        ret
    }
}
// The word "REPLAY" (0x45C223): shown for 32 steps out of 64. eax = the counter.
__declspec(naked) void ReplayTextStub() {
    __asm {
        cmp byte ptr [g_effectTick], 0
        je same
        inc eax
    same:
        and eax, 0xFFFF
        ret
    }
}
// A marker as opaque as the last one drawn loses or gains 1 (0x7225FC), so alone it faded a little more on every drawn
// frame until the script placed it again: on tick frames only. al = its opacity, ZF = change it.
__declspec(naked) void MarkerStub() {
    __asm {
        cmp byte ptr [g_effectTick], 1
        jne keep
        push ecx
        mov ecx, 0x8D5E44
        cmp al, byte ptr [ecx]
        pop ecx
    keep:
        ret
    }
}
// Odd job messages slide in and out (0x58D077, 0x58D0FE). ST(0) = the move, 0xBAA39C = the place.
__declspec(naked) void SlideInStub() {
    __asm {
        fmul g_effectShare
        fld dword ptr ds:[0xBAA39C]
        ret
    }
}
__declspec(naked) void SlideOutStub() {
    __asm {
        fmul g_effectShare
        fsubr dword ptr ds:[0xBAA39C]
        ret
    }
}
// Runway light at the edge of the radar (0x587590).
__declspec(naked) void RunwayStub() {
    __asm {
        cmp byte ptr [g_effectTick], 0
        je skip
        add bp, 100
        movsx edx, bp
        push 0x587597
        ret
    skip:
        push 0x5875FD
        ret
    }
}
// Flickering lights (CEntity::ProcessLightsForEntity, 0x6FCED4) take a random brightness: the same during a whole tick.
constexpr uintptr_t SITE_LightRand = 0x6FCED4;
void* g_origLightRand = nullptr;
int __cdecl LightRand(uint32_t effect, uint32_t entity) {
    uint32_t h = (effect * 2654435761u) ^ (entity * 2246822519u) ^ (g_ticks * 3266489917u);
    h = (h ^ (h >> 15)) * 2246822519u;
    return int((h >> 16) & 0x7FFF);
}
__declspec(naked) void HookedLightRand() {   // esi = the light, ebp = its entity
    __asm {
        push ebp
        push esi
        call LightRand
        add esp, 8
        ret
    }
}
void InstallEffectCounters() {
    static const uint8_t grain[6] = {0xD9, 0x05, 0x24, 0x13, 0xC8, 0x00}, photo[6] = {0x8B, 0x0D, 0x10, 0xC7, 0xC7, 0x00};
    static const uint8_t fade[7] = {0x83, 0xE8, 0x10, 0x79, 0x02, 0x33, 0xC0};
    static const uint8_t timer[6] = {0x66, 0x40, 0x66, 0x3D, 0x32, 0x00}, counter[5] = {0x40, 0x66, 0x3D, 0x32, 0x00};
    static const uint8_t slideIn[6] = {0xD9, 0x05, 0x9C, 0xA3, 0xBA, 0x00}, slideOut[6] = {0xD8, 0x2D, 0x9C, 0xA3, 0xBA, 0x00};
    static const uint8_t runway[7] = {0x66, 0x83, 0xC5, 0x64, 0x0F, 0xBF, 0xD5}, replay[6] = {0x40, 0x25, 0xFF, 0xFF, 0x00, 0x00}, marker[6] = {0x3A, 0x05, 0x44, 0x5E, 0x8D, 0x00};
    int n = 0;
    n += PatchCode("rain grain", 0x704FD2, grain, sizeof grain, &RainGrainStub, true);
    n += PatchCode("photo flash", 0x721C10, photo, sizeof photo, &PhotoFlashStub);
    n += PatchCode("object fade-out", 0x59FDF3, fade, sizeof fade, &ObjectFadeStub);
    n += PatchCode("timer flash", 0x58B353, timer, sizeof timer, &HudFlashStub);
    n += PatchCode("counter flash", 0x58B4E3, counter, sizeof counter, &HudFlashStub);
    n += PatchCode("replay text", 0x45C223, replay, sizeof replay, &ReplayTextStub);
    n += PatchCode("marker opacity", 0x7225FC, marker, sizeof marker, &MarkerStub);
    n += PatchCode("odd job message", 0x58D077, slideIn, sizeof slideIn, &SlideInStub);
    n += PatchCode("odd job message", 0x58D0FE, slideOut, sizeof slideOut, &SlideOutStub);
    n += PatchCode("runway light", 0x587590, runway, sizeof runway, &RunwayStub, true);
    n += PatchOperand("clouds", 0x716750, ADDR_CloudSpeed, &g_cloudStep) && PatchOperand("clouds", 0x716768, ADDR_CloudSpeed, &g_cloudStep);
    n += HookCall(SITE_LightRand, reinterpret_cast<void*>(&HookedLightRand), &g_origLightRand, EXPECT_Rand);
    Log("counters moved once per drawn frame: %d of 12 at the game's speed", n);
}
// Animated textures (casino signs...): CEntity::PreRender advances them by the time step (0x532D82), which is not the
// frame's share there (PreRenderBody).
void PatchAnimatedTextures() {
    if (g_logicHz > 0 && PatchOperand("animated textures", 0x532D84, ADDR_TimeStepF, &g_uvStep)) Log("animated textures at the game's speed");
    if (g_logicHz > 0 && PatchOperand("minigun", 0x5E66B4, ADDR_TimeStepF, &g_uvStep)) Log("minigun barrel at the game's speed");
}

void InstallEffectTiming() {
    if (!g_effectTiming || g_logicHz <= 0) return;
    const bool streak = HookCall(SITE_StreakRender, reinterpret_cast<void*>(&HookedStreakRender), reinterpret_cast<void**>(&g_origStreakRender), EXPECT_StreakRender);
    const bool rain = HookCall(SITE_Rain, reinterpret_cast<void*>(&HookedRain), reinterpret_cast<void**>(&g_origRain), EXPECT_Rain);
    const bool haze = HookCall(SITE_HeatHaze, reinterpret_cast<void*>(&HookedHeatHaze), reinterpret_cast<void**>(&g_origHeatHaze), EXPECT_HeatHaze);
    const bool lock1 = HookCall(SITE_LockOn1, reinterpret_cast<void*>(&HookedLockOn1), reinterpret_cast<void**>(&g_origLockOn1), EXPECT_LockOn);
    const bool lock2 = HookCall(SITE_LockOn2, reinterpret_cast<void*>(&HookedLockOn2), reinterpret_cast<void**>(&g_origLockOn2), EXPECT_LockOn);
    const bool flare = HookCall(SITE_FlareRand, reinterpret_cast<void*>(&HookedFlareRand), &g_origFlareRand, EXPECT_Rand);
    Log("effects at the game's speed: rain=%d heat haze=%d lock-on=%d (turn speed=%d) model fade-in=%d lens flares=%d plane trails=%d helicopter alert=%d", int(rain), int(haze), int(lock1 && lock2), int(lock1 && lock2 && PatchLockOnTurn()),
        int(PatchModelFade()), int(flare), int(streak), int(PatchDustEvent()));
    InstallEffectCounters();
}

// ---- moving fog -------------------------------------------------------------------------------------------------
// CClouds::MovingFogRender moves each fog patch by the fog wind (0xC6E388) once per call: the wind is scaled by the
// frame's share of a tick around it.
constexpr uintptr_t SITE_MovingFog = 0x53E1AF, EXPECT_MovingFog = 0x716C90, ADDR_FogWind = 0xC6E388;
VoidFn g_origMovingFog = nullptr;
void __cdecl HookedMovingFog() {
    if (!g_smoothFog || g_logicHz <= 0 || g_tickStep <= 0.0f) { g_origMovingFog(); return; }
    float* wind = reinterpret_cast<float*>(ADDR_FogWind);
    const float share = g_drawShare;
    const float saved[3] = {wind[0], wind[1], wind[2]};
    for (int i = 0; i < 3; ++i) wind[i] = saved[i] * share;
    g_origMovingFog();
    for (int i = 0; i < 3; ++i) wind[i] = saved[i];
}

// ---- mirrors and reflective floors (interiors) ----------------------------------------------------------------
// CMirrors::BeforeConstructRenderList builds the reflected camera from TheCamera.m_mCameraMatrix, only updated on ticks:
// the matrix is blended around that call.
constexpr uintptr_t SITE_Mirrors = 0x555854, EXPECT_Mirrors = 0x726DF0, ADDR_CamMatrix = 0xB6F99C;
VoidFn g_origMirrors = nullptr;
float g_camMatPrev[16], g_camMatCurr[16];
unsigned g_camMatTick = ~0u;
bool g_camMatValid = false;
void MirrorNorm(float* v) {
    const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (l > 1e-6f) { v[0] /= l; v[1] /= l; v[2] /= l; }
}
// Returns false if there is nothing to do; EndCamMatrixBlend puts the real matrix back.
float g_camMatSaved[16];
extern bool g_camLive;
bool BeginCamMatrixBlend() {
    if (g_camLive) return false;   // the camera is run on every frame: the matrix is this frame's already
    float* m = reinterpret_cast<float*>(ADDR_CamMatrix);
    if (g_ticks != g_camMatTick) {   // first use after a tick: the matrix holds the new tick's camera
        g_camMatTick = g_ticks;
        std::memcpy(g_camMatPrev, g_camMatValid ? g_camMatCurr : m, sizeof g_camMatPrev);
        std::memcpy(g_camMatCurr, m, sizeof g_camMatCurr);
        g_camMatValid = true;
    }
    const float* a = g_camMatPrev; const float* b = g_camMatCurr;
    const float d[3] = {b[12] - a[12], b[13] - a[13], b[14] - a[14]};
    const bool cut = Interp::CameraCut() || d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 25.0f || a[8] * b[8] + a[9] * b[9] + a[10] * b[10] < 0.8f;
    if (!g_interpolate || g_logicHz <= 0 || cut || std::memcmp(m, b, sizeof g_camMatCurr) != 0) return false;
    std::memcpy(g_camMatSaved, m, sizeof g_camMatSaved);
    const float t = TickAlpha();
    for (int r = 0; r < 4; ++r) {
        for (int k = 0; k < 3; ++k) m[r * 4 + k] = a[r * 4 + k] + (b[r * 4 + k] - a[r * 4 + k]) * t;
        if (r < 3) MirrorNorm(m + r * 4);
    }
    return true;
}
void EndCamMatrixBlend() { std::memcpy(reinterpret_cast<float*>(ADDR_CamMatrix), g_camMatSaved, sizeof g_camMatSaved); }
void __cdecl HookedMirrors() {
    const bool on = BeginCamMatrixBlend();
    g_origMirrors();
    if (on) EndCamMatrixBlend();
}

// TheCamera's own placement (CMatrix* at 0xB6F03C), which the sky is placed from: only set on ticks, blended for the whole
// drawn frame and put back before the next tick.
float g_tcPrev[16], g_tcCurr[16], g_tcSaved[16];
float* g_tcPtr = nullptr;
unsigned g_tcTick = ~0u;
bool g_tcApplied = false;
void RestoreTheCamera() {
    if (g_tcApplied && g_tcPtr && *reinterpret_cast<float**>(0xB6F03C) == g_tcPtr) std::memcpy(g_tcPtr, g_tcSaved, sizeof g_tcSaved);
    g_tcApplied = false;
}
void ApplyTheCamera(float t) {
    RestoreTheCamera();
    float* m = *reinterpret_cast<float**>(0xB6F03C);
    if (!m) { g_tcPtr = nullptr; return; }
    if (g_ticks != g_tcTick || m != g_tcPtr) {   // first frame after a tick: the matrix holds the new tick's camera
        std::memcpy(g_tcPrev, m == g_tcPtr ? g_tcCurr : m, sizeof g_tcPrev);
        std::memcpy(g_tcCurr, m, sizeof g_tcCurr);
        g_tcTick = g_ticks;
        g_tcPtr = m;
    }
    const float* a = g_tcPrev; const float* b = g_tcCurr;
    const float d[3] = {b[12] - a[12], b[13] - a[13], b[14] - a[14]};
    const bool cut = Interp::CameraCut() || d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 25.0f || a[4] * b[4] + a[5] * b[5] + a[6] * b[6] < 0.8f;
    if (cut || std::memcmp(m, b, sizeof g_tcCurr) != 0) return;
    std::memcpy(g_tcSaved, m, sizeof g_tcSaved);
    for (int r = 0; r < 4; ++r) {
        for (int k = 0; k < 3; ++k) m[r * 4 + k] = a[r * 4 + k] + (b[r * 4 + k] - a[r * 4 + k]) * t;
        if (r < 3) MirrorNorm(m + r * 4);
    }
    g_tcApplied = true;
}

// ---- field of view ----------------------------------------------------------------------------------------------
// CDraw::ms_fFOV is set by the camera on each tick and read on every drawn frame (0x53EB20): blended like the camera.
constexpr uintptr_t ADDR_Fov = 0x8D5038;
float g_fovPrev = 0, g_fovCurr = 0;
unsigned g_fovTick = ~0u;
bool g_fovApplied = false;
// Through CDraw::SetFOV: WidescreenFix hooks it, keeps its own copy and only draws with that one.
void SetFov(float v) {
    reinterpret_cast<void(__cdecl*)(float)>(0x6FF410)(v);
    *reinterpret_cast<float*>(ADDR_Fov) = v;
}
void ApplyFov(float alpha) {
    const float fov = *reinterpret_cast<const float*>(ADDR_Fov);
    if (g_ticks != g_fovTick) {
        g_fovPrev = g_fovTick == ~0u ? fov : g_fovCurr;
        g_fovCurr = fov;
        g_fovTick = g_ticks;
        if (std::fabs(g_fovCurr - g_fovPrev) > 20.0f || Interp::CameraCut()) g_fovPrev = g_fovCurr;   // camera cut / mode switch: snap
    }
    if (g_fovPrev == g_fovCurr) return;
    SetFov(g_fovPrev + (g_fovCurr - g_fovPrev) * alpha);
    g_fovApplied = true;
}
void RestoreFov() {
    if (g_fovApplied) SetFov(g_fovCurr);
    g_fovApplied = false;
}

// ---- camera on every drawn frame ---------------------------------------------------------------------------------
// A blended camera answers one tick late (33 ms). Here the tick skips its camera update (CCamera::Process, called at
// 0x53C104) and every drawn frame runs it, after the entities were blended, with its share of the time step and the mouse
// moves since the previous frame. The camera blends (RW camera, TheCamera, FOV, mirrors) are then off. Not during
// cutscenes (their clock only moves on ticks), replays or menus.
//
// CPad::UpdateMouse (called at 0x541DD7, once per tick) reads the moves since its last call. The extra reads for the
// camera are given back to the tick's own read, so the simulation still sees everything (weapon wheel, mouse steering).
constexpr uintptr_t SITE_CameraProcess = 0x53C104, EXPECT_CameraProcess = 0x52B730, ADDR_TheCamera = 0xB6F028;
constexpr uintptr_t SITE_UpdateMouse = 0x541DD7, EXPECT_UpdateMouse = 0x53F3C0;
constexpr uintptr_t ADDR_NewMouse = 0xB73418, ADDR_OldMouse = 0xB7342C, ADDR_Pad0 = 0xB73458;
struct MouseState { uint8_t lmb, rmb, mmb, wheelUp, wheelDown, b1, b2, pad; float z, x, y; };
static_assert(sizeof(MouseState) == 0x14, "CMouseControllerState");
ThisFn g_origCameraProcess = nullptr, g_origUpdateMouse = nullptr;
bool g_camFrame = false;      // ini CameraEveryFrame
bool g_camHooks = false;
bool g_camOwed = false;       // the last tick skipped its camera update: the drawn frames run it
bool g_camLive = false;       // the camera is run on every frame now (no camera blend)
MouseState g_mouseFresh{}, g_mouseTickPrev{};
float g_mouseAcc[3] = {};     // z, x, y taken by the reads between two ticks
float g_mouseUnused[3] = {};  // the part of them no drawn camera used: still to be given to the tick's camera
bool g_mouseAccUp = false, g_mouseAccDown = false, g_mouseSub = false;
bool g_mouseHasAcc = false;   // this tick's mouse read also holds what the drawn frames already gave the camera
SplitState g_camSplit;
// Only the views the player steers. The others (scripted, cinematic, wasted / busted, first person...) keep the tick
// camera and its blend: some move by a fixed amount per call, or follow something not blended yet.
// Mode of the active camera: TheCamera.Cams[ActiveCam] (ActiveCam +0x59; Cams +0x174, 0x238 bytes each; Mode +0xC).
bool CamModeSteered() {
    const uint8_t active = *reinterpret_cast<const uint8_t*>(ADDR_TheCamera + 0x59);
    if (active > 2) return false;
    switch (*reinterpret_cast<const uint16_t*>(ADDR_TheCamera + 0x174 + 0x238 * active + 0xC)) {
    case 3: case 4: case 18: case 22:              // behind car, follow ped, cam on a string (vehicles), behind boat
    case 7: case 8: case 46: case 51:              // sniper, rocket launcher, M16 first person, heat seeking launcher
    case 53: case 55: case 65: return true;        // aim weapon: on foot, from a car, attached
    default: return false;
    }
}
// The idle camera stamps the frame counter into 0xB6EC40 each time it runs. It shakes by a fixed amount per call: it
// stays on the tick camera too.
bool IdleCamOn() {
    const uint32_t stamp = *reinterpret_cast<const uint32_t*>(0xB6EC40), ctr = *reinterpret_cast<const uint32_t*>(ADDR_FrameCtrW);
    return stamp == ctr || stamp + 1 == ctr;
}
bool CamFrameWanted() {
    return g_camFrame && g_camHooks && g_logicHz > 0 && g_interpolate && *reinterpret_cast<const int*>(ADDR_GameState) == 9 &&
           !*reinterpret_cast<const uint8_t*>(ADDR_MenuActive) && !*reinterpret_cast<const uint8_t*>(0xB5F851) &&   // CCutsceneMgr::ms_running
           CamModeSteered() && !IdleCamOn();
}
// Idle does not draw the scene while the screen is fully black (fade alpha, TheCamera +0xBFC, at 255), so the drawn
// frames do not reach CameraEveryFrame, and the fade itself is run by the camera update: the tick keeps it then, and
// whenever the frames since the previous tick did not run the one they owed.
bool g_camOwedPrev = false, g_camRan = false;
void __fastcall HookedCameraProcess(void* self, void* edx) {
    const bool black = *reinterpret_cast<const float*>(ADDR_TheCamera + 0xBFC) >= 254.5f;
    const bool missed = g_camOwedPrev && !g_camRan;
    if (CamFrameWanted() && !black && !missed) { g_camOwed = true; g_camRan = false; return; }   // run by the drawn frames
    // Back on the tick camera: the mouse moves the drawn frames already used are not given to it a second time.
    MouseState& n = *reinterpret_cast<MouseState*>(ADDR_NewMouse);
    const MouseState read = n;
    if (g_mouseHasAcc) n = g_mouseFresh;
    g_origCameraProcess(self, edx);
    n = read;
}
// Zoom of the sniper and of the photo camera with the wheel. A notch moves the zoom target and also gives the zoom button
// for the whole tick; the game ignores that button on the frame that saw the notch. The other drawn frames of the tick
// took it and put the target back, so it is hidden from them when it comes from the wheel. The view asks for it at two
// places (IsZoomOut, IsZoomIn).
constexpr uintptr_t SITE_ZoomKey[2] = {0x51085A, 0x5108E2}, EXPECT_ZoomKey[2] = {0x540B80, 0x540B30};
using ZoomKeyFn = bool(__fastcall*)(void*, void*);
ZoomKeyFn g_origZoomKey[2] = {};
float g_tickWheel = 0.0f;   // the wheel movement of the last tick
bool WheelGaveZoomKey() {
    if (!g_camLive || g_tickWheel == 0.0f) return false;
    // CControllerConfigManager (0xB70198)::GetMouseButtonAssociatedWithAction: 4 = wheel up, 5 = wheel down
    auto button = reinterpret_cast<int(__thiscall*)(uintptr_t, int)>(0x52F580);
    const int want = g_tickWheel > 0.0f ? 4 : 5;
    return button(0xB70198, 8) == want || button(0xB70198, 9) == want;
}
template <int I> bool __fastcall HookedZoomKey(void* pad, void* edx) {
    return !WheelGaveZoomKey() && g_origZoomKey[I](pad, edx);
}
// Two waits of the cameras on foot count whole milliseconds of the time step (0x50A22F: before the view goes back behind
// the player; 0x5224F6: before the shoulder is changed back). What the cut drops goes to the next frame.
constexpr uintptr_t SITE_CamMs[2] = {0x50A22F, 0x5224F6}, EXPECT_Ftol = 0x821B40;
void* g_origCamMs[2] = {};
double g_camMsLeft[2] = {};
int __cdecl CamWholeMs(int which, double ms) {
    double& left = g_camMsLeft[which];
    if (!(ms >= 0.0 && ms < 1000.0)) { left = 0.0; return int(ms); }
    const double all = ms + (g_camLive ? left : 0.0);
    const int whole = int(all);
    left = g_camLive ? all - whole : 0.0;
    return whole;
}
// _ftol: value on the FPU stack in, eax out, ecx kept. (Written twice: a template parameter in __asm is read as an address.)
__declspec(naked) void HookedCamMs0() {
    __asm {
        push ecx
        sub esp, 8
        fstp qword ptr [esp]
        push 0
        call CamWholeMs
        add esp, 12
        xor edx, edx
        pop ecx
        ret
    }
}
__declspec(naked) void HookedCamMs1() {
    __asm {
        push ecx
        sub esp, 8
        fstp qword ptr [esp]
        push 1
        call CamWholeMs
        add esp, 12
        xor edx, edx
        pop ecx
        ret
    }
}
LONGLONG QpcPer30th();
// Keys and mouse buttons are looked at on every drawn frame, the game takes them once per tick. What changed in between is
// given in order, one change per tick: a quick press, or a quick release between two presses, is never lost.
template <int N> struct Presses {
    bool down[N], given[N];
    uint8_t changes[N];   // not given yet
    void Note(int i, bool now) {
        if (now == down[i]) return;
        down[i] = now;
        if (++changes[i] > 4) changes[i] -= 2;   // far too fast: a whole press is dropped, not half of one
    }
    bool Give(int i) {
        if (changes[i]) { --changes[i]; given[i] = !given[i]; }
        return given[i];
    }
    void Set(int i, bool now) { down[i] = given[i] = now; changes[i] = 0; }
};
// The wheel. On foot each notch changes the weapon at once (SpendWheel). Elsewhere (radio...) the game sees a notch only if
// the tick before had none: they are given one at a time, every other tick. Not with a scope (see HookedZoomKey).
Presses<7> g_buttons;         // same places as in MouseState: 0-2 and 5-6 are the buttons
int g_wheelQueue = 0, g_wheelDir = 0;
float g_wheelMove = 0.0f;     // movement not counted as a notch yet (a notch = 120, less on some mice)
LONGLONG g_wheelAt = 0;
bool g_wheelGiven = false;
bool g_wheelWeapons = false;   // the wheel changes the weapon for now
void ForgetMousePresses() {
    for (int i : {0, 1, 2, 5, 6}) g_buttons.Set(i, (&g_mouseFresh.lmb)[i] != 0);
    g_wheelQueue = 0;
    g_wheelGiven = false;
}
void NoteMouse(const MouseState& n) {
    const uint8_t* b = &n.lmb;
    for (int i : {0, 1, 2, 5, 6}) g_buttons.Note(i, b[i] != 0);
    if (n.z == 0.0f) return;
    const int dir = n.z > 0.0f ? 1 : -1;
    const LONGLONG now = FrameQpc();
    if (dir != g_wheelDir) g_wheelQueue = 0;
    if (dir != g_wheelDir || now - g_wheelAt > 8 * QpcPer30th()) g_wheelMove = 0.0f;
    g_wheelDir = dir;
    g_wheelAt = now;
    for (g_wheelMove += std::fabs(n.z); g_wheelMove > 0.0f; g_wheelMove -= 120.0f) if (g_wheelQueue < (g_wheelWeapons ? 12 : 2)) ++g_wheelQueue;
}
bool ScopeView() {
    const uint8_t active = *reinterpret_cast<const uint8_t*>(ADDR_TheCamera + 0x59);
    const uint16_t mode = active > 2 ? 0 : *reinterpret_cast<const uint16_t*>(ADDR_TheCamera + 0x174 + 0x238 * active + 0xC);
    return mode == 7 || mode == 8 || mode == 46 || mode == 51;
}
constexpr uintptr_t ADDR_PlayerPed = 0xB7CD98;   // CWorld::Players[0].m_pPed
// CPlayerPed::ProcessWeaponSwitch(pad), called by the player on foot: one weapon further when the button of the pad was
// just pressed. It is run once more for each notch left, also between ticks, so that the weapon stops with the wheel.
constexpr uintptr_t SITE_WeaponSwitch = 0x60F2E0, EXPECT_WeaponSwitch = 0x60D850;
using WeaponSwitchFn = void(__fastcall*)(uintptr_t, void*, uintptr_t);
WeaponSwitchFn g_origWeaponSwitch = nullptr;
int g_weaponSwitchTick = -10;   // last tick the player could change weapon
int WheelAction() {   // 1 = next weapon, -1 = previous, 0 = the wheel does something else
    auto button = reinterpret_cast<int(__thiscall*)(uintptr_t, int)>(0x52F580);   // see WheelGaveZoomKey
    const int now = g_wheelDir > 0 ? 4 : 5;
    const bool next = button(0xB70198, 2) == now, previous = button(0xB70198, 3) == now;
    return next == previous ? 0 : next ? 1 : -1;
}
void SpendWheel(uintptr_t ped) {
    const int action = g_wheelQueue > 0 ? WheelAction() : 0;
    if (!action) return;
    // CPad: NewState then OldState, LeftShoulder2 (+0xA) = previous weapon, RightShoulder2 (+0xE) = next
    auto* now = reinterpret_cast<int16_t*>(ADDR_Pad0);
    auto* old = reinterpret_cast<int16_t*>(ADDR_Pad0 + 0x30);
    const int16_t saved[4] = {now[5], now[7], old[5], old[7]};
    now[5] = action < 0 ? 255 : 0; now[7] = action > 0 ? 255 : 0; old[5] = old[7] = 0;
    for (; g_wheelQueue > 0; --g_wheelQueue) g_origWeaponSwitch(ped, nullptr, ADDR_Pad0);
    now[5] = saved[0]; now[7] = saved[1]; old[5] = saved[2]; old[7] = saved[3];
}
void __fastcall HookedWeaponSwitch(uintptr_t ped, void* edx, uintptr_t pad) {
    const bool player = pad == ADDR_Pad0 && ped == *reinterpret_cast<const uintptr_t*>(ADDR_PlayerPed);
    if (player && g_wheelWeapons && g_wheelQueue > 0 && WheelAction()) SpendWheel(ped);   // the pad shows the same notches
    else g_origWeaponSwitch(ped, edx, pad);
    if (player) g_weaponSwitchTick = int(g_ticks);
}
void WheelBetweenTicks() {   // on every frame, once the mouse is read
    if (!g_renderOnly || !g_wheelWeapons || g_wheelQueue <= 0 || g_weaponSwitchTick != int(g_ticks) || ScopeView()) return;
    if (const uintptr_t ped = *reinterpret_cast<const uintptr_t*>(ADDR_PlayerPed)) SpendWheel(ped);
}
void GiveMousePresses(MouseState& n) {   // on a tick, once its own read is noted
    uint8_t* b = &n.lmb;
    for (int i : {0, 1, 2, 5, 6}) b[i] = g_buttons.Give(i) ? 0x80 : 0;
    const bool weapons = g_origWeaponSwitch && g_weaponSwitchTick == int(g_ticks) - 1 && !ScopeView() && WheelAction();
    if (weapons != g_wheelWeapons && !weapons) g_wheelQueue = 0;
    g_wheelWeapons = weapons;
    if (ScopeView()) { g_wheelQueue = 0; g_wheelGiven = false; return; }
    if (weapons) {   // spent by HookedWeaponSwitch
        n.wheelUp = g_wheelQueue > 0 && g_wheelDir > 0;
        n.wheelDown = g_wheelQueue > 0 && g_wheelDir < 0;
        g_wheelGiven = g_wheelQueue > 0;
        return;
    }
    g_wheelGiven = g_wheelQueue > 0 && !g_wheelGiven;
    n.wheelUp = g_wheelGiven && g_wheelDir > 0;
    n.wheelDown = g_wheelGiven && g_wheelDir < 0;
    if (g_wheelGiven) --g_wheelQueue;
}
int g_mapWheel = 0;   // wheel notches on the pause menu's map not taken yet (+ in, - out)
void __fastcall HookedUpdateMouse(void* self, void* edx) {
    g_origUpdateMouse(self, edx);
    MouseState& n = *reinterpret_cast<MouseState*>(ADDR_NewMouse);
    g_mouseFresh = n;
    if (g_mouseSub) {
        n.z += g_mouseAcc[0]; n.x += g_mouseAcc[1]; n.y += g_mouseAcc[2];
        n.wheelUp |= uint8_t(g_mouseAccUp); n.wheelDown |= uint8_t(g_mouseAccDown);
        *reinterpret_cast<MouseState*>(ADDR_OldMouse) = g_mouseTickPrev;
    }
    if (g_logicHz > 0 && !*reinterpret_cast<const uint8_t*>(ADDR_MenuActive)) { NoteMouse(g_mouseFresh); GiveMousePresses(n); }
    else ForgetMousePresses();
    g_mouseFresh.z += g_mouseUnused[0]; g_mouseFresh.x += g_mouseUnused[1]; g_mouseFresh.y += g_mouseUnused[2];
    if (g_mouseUnused[0] > 0.0f) g_mouseFresh.wheelUp = 1; else if (g_mouseUnused[0] < 0.0f) g_mouseFresh.wheelDown = 1;
    g_mouseUnused[0] = g_mouseUnused[1] = g_mouseUnused[2] = 0.0f;
    // Map of the pause menu (CMenuManager 0xBA6748, page +0x15D == 5): a wheel notch is only taken if more than 20 ms of
    // menu time (0xB7CB7C) passed since the last pass (0xBA8280), so most were lost at high frame rates. It is kept until
    // a frame that takes it.
    if (*reinterpret_cast<const uint8_t*>(ADDR_MenuActive)) StepScanBar();
    if (*reinterpret_cast<const uint8_t*>(ADDR_MenuActive) && *reinterpret_cast<const int8_t*>(0xBA6748 + 0x15D) == 5) {
        if (n.wheelUp && g_mapWheel < 8) ++g_mapWheel;
        if (n.wheelDown && g_mapWheel > -8) --g_mapWheel;
        const uint32_t now = *reinterpret_cast<const uint32_t*>(0xB7CB7C), last = *reinterpret_cast<const uint32_t*>(0xBA8280);
        n.wheelUp = n.wheelDown = 0;
        if (g_mapWheel && now - last > 20) {
            if (g_mapWheel > 0) { n.wheelUp = 1; --g_mapWheel; } else { n.wheelDown = 1; ++g_mapWheel; }
        }
    } else {
        g_mapWheel = 0;
    }
    g_tickWheel = n.z;
    g_mouseHasAcc = g_mouseSub;
    g_mouseAcc[0] = g_mouseAcc[1] = g_mouseAcc[2] = 0.0f;
    g_mouseAccUp = g_mouseAccDown = g_mouseSub = false;
    g_mouseTickPrev = n;
}
// CPad::UpdatePads turns the keys into the pad's buttons before it takes the new state of the keyboard: always one tick
// late. The new state is shown to that step instead (see Presses).
constexpr uintptr_t SITE_MapKeys = 0x541DF5, EXPECT_MapKeys = 0x531140;
constexpr uintptr_t ADDR_NewKeys = 0xB73190, ADDR_OldKeys = 0xB72F20, ADDR_TempKeys = 0xB72CB0, SIZE_Keys = 0x270;
constexpr int NumKeys = SIZE_Keys / 2;   // one short per key
ThisFn g_origMapKeys = nullptr;
Presses<NumKeys> g_keys;
void NoteKeys() {   // on every frame
    const auto* now = reinterpret_cast<const uint16_t*>(ADDR_TempKeys);
    for (int i = 0; i < NumKeys; ++i) g_keys.Note(i, now[i] != 0);
}
void __fastcall HookedMapKeys(void* self, void* edx) {
    auto* shown = reinterpret_cast<uint16_t*>(ADDR_NewKeys);
    const auto* now = reinterpret_cast<const uint16_t*>(ADDR_TempKeys);
    const bool playing = g_logicHz > 0 && !*reinterpret_cast<const uint8_t*>(ADDR_MenuActive);
    uint16_t real[NumKeys];
    std::memcpy(real, shown, SIZE_Keys);
    for (int i = 0; i < NumKeys; ++i) {
        if (playing) shown[i] = g_keys.Give(i) ? 255 : 0;
        else g_keys.Set(i, now[i] != 0);
    }
    g_origMapKeys(self, edx);
    std::memcpy(shown, real, SIZE_Keys);
}
// Held keys (or the mouse at the edge) scroll and zoom that map by a fixed amount per pass. The pass is run on every frame
// and only the share of a 30 fps frame is kept of what it moved (5 floats at +0x64). A wheel notch keeps its whole step.
constexpr uintptr_t SITE_MapMove = 0x58008D, EXPECT_MapMove = 0x5773D0;
using MapMoveFn = void(__fastcall*)(void*, void*, int, int);
MapMoveFn g_origMapMove = nullptr;
LONGLONG QpcPer30th() {
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    return f.QuadPart / 30;
}
void __fastcall HookedMapMove(void* self, void* edx, int a, int b) {
    static LONGLONG last = 0;
    auto* menu = static_cast<uint8_t*>(self);
    if (static_cast<int8_t>(menu[0x15D]) != 5) { g_origMapMove(self, edx, a, b); return; }
    const LONGLONG now = FrameQpc();
    double share = last ? double(now - last) / double(QpcPer30th()) : 1.0;
    last = now;
    if (!(share >= 0.0 && share < 1.0)) share = 1.0;
    float* v = reinterpret_cast<float*>(menu + 0x64);
    float before[5];
    std::memcpy(before, v, sizeof before);
    uint32_t& lastPass = *reinterpret_cast<uint32_t*>(0xBA8280);
    const uint32_t ms = *reinterpret_cast<const uint32_t*>(0xB7CB7C);
    lastPass = ms - 21;
    g_origMapMove(self, edx, a, b);
    lastPass = ms - 21;
    const MouseState& n = *reinterpret_cast<const MouseState*>(ADDR_NewMouse);
    // A pass cut short by the edge of the map must still reach it: each value moves by its share of a whole pass.
    static float whole[5] = {};
    const bool cut = share < 1.0 && !n.wheelUp && !n.wheelDown;
    for (int i = 0; i < 5; ++i) {
        const float move = v[i] - before[i], size = std::fabs(move);
        if (!cut || size == 0.0f) { whole[i] = 0.0f; continue; }
        if (size > whole[i]) whole[i] = size;
        const float step = whole[i] * float(share);
        if (step < size) v[i] = before[i] + (move < 0.0f ? -step : step);
    }
}
// Menu sliders held with the mouse, or with the keys, move one step (1/16) per frame: 30 steps a second at most, the first
// one at once.
constexpr uintptr_t SITE_MenuSlider = 0x580215, SITE_MenuSliderKeys = 0x57B70A, EXPECT_MenuSlider = 0x573440;
using MenuSliderFn = void(__fastcall*)(void*, void*, int);
MenuSliderFn g_origMenuSlider = nullptr;
void __fastcall HookedMenuSlider(void* self, void* edx, int dir) {
    static LONGLONG lastAsked = 0, next = 0;
    const LONGLONG now = FrameQpc(), period = QpcPer30th();
    if (now - lastAsked > 3 * period) next = now;   // a new press
    lastAsked = now;
    if (now < next) return;
    next = (now - next > period ? now : next) + period;
    g_origMenuSlider(self, edx, dir);
}
MenuSliderFn g_origMenuSliderKeys = nullptr;
// CheatMenu turns this call into NOPs while its menu is shown, then writes a plain call to CPad::UpdateMouse: our hook was
// gone. A call straight to the game's function is pointed at the hook again.
bool MouseCallRemoved() { return *reinterpret_cast<const uint8_t*>(SITE_UpdateMouse) != 0xE8; }   // NOPs: another mod holds the mouse
void KeepMouseHook() {
    if (!g_camHooks || MouseCallRemoved()) return;
    auto* p = reinterpret_cast<uint8_t*>(SITE_UpdateMouse);
    const uintptr_t target = SITE_UpdateMouse + 5 + *reinterpret_cast<const int32_t*>(p + 1);
    if (target != EXPECT_UpdateMouse) return;   // still ours, or another mod's that chains
    DWORD old;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) return;
    *reinterpret_cast<int32_t*>(p + 1) = int32_t(reinterpret_cast<uintptr_t>(&HookedUpdateMouse) - (SITE_UpdateMouse + 5));
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    static bool logged = false;
    if (!logged) { logged = true; Log("mouse hook put back: another mod (CheatMenu) had reset the call to CPad::UpdateMouse"); }
}
// The player's heading as the camera left it: the rotation rows of its CMatrix and of its RwFrame's modelling matrix.
struct AimHeading { uintptr_t ped = 0; float mat[12], frame[12]; float pos[3]; bool valid = false; } g_aimHeading;
float* PedMatrix(uintptr_t ped) { return *reinterpret_cast<float**>(ped + 0x14); }
float* PedFrame(uintptr_t ped) {
    const uintptr_t rw = *reinterpret_cast<const uintptr_t*>(ped + 0x18);
    return rw ? *reinterpret_cast<float**>(rw + 4) : nullptr;
}
void KeepAimHeading(uintptr_t ped) {
    g_aimHeading.valid = false;
    if (!ped) return;
    float* m = PedMatrix(ped); float* f = PedFrame(ped);
    if (!m || !f) return;
    std::memcpy(g_aimHeading.mat, m, sizeof g_aimHeading.mat);
    std::memcpy(g_aimHeading.frame, f + 4, sizeof g_aimHeading.frame);
    std::memcpy(g_aimHeading.pos, m + 12, sizeof g_aimHeading.pos);
    g_aimHeading.ped = ped; g_aimHeading.valid = true;
}
// The aiming cameras turn the player themselves (CPlaceable::SetHeading) only for the weapons aimed with the arm; with the
// others the simulation turns him. The last frame's heading is only put back after a frame whose camera turned him.
constexpr uintptr_t SITE_CamSetHeading[3] = {0x5226AE, 0x522C43, 0x517713}, EXPECT_SetHeading = 0x43E0C0;
using SetHeadingFn = void(__fastcall*)(void*, void*, float);
SetHeadingFn g_origCamSetHeading[3] = {};
bool g_camHeadingHooks = false, g_camTurnedPlayer = false;
template <int I> void __fastcall HookedCamSetHeading(void* self, void* edx, float h) {
    if (reinterpret_cast<uintptr_t>(self) == *reinterpret_cast<const uintptr_t*>(ADDR_PlayerPed)) g_camTurnedPlayer = true;
    g_origCamSetHeading[I](self, edx, h);
}
void PutAimHeading(uintptr_t ped) {
    if (!g_aimHeading.valid || !ped || ped != g_aimHeading.ped) return;
    const uint16_t mode = *reinterpret_cast<const uint16_t*>(ADDR_TheCamera + 0x174 + 0x238 * *reinterpret_cast<const uint8_t*>(ADDR_TheCamera + 0x59) + 0xC);
    // aiming on foot only: from a vehicle the player follows the vehicle
    if (!(mode == 53 || mode == 7 || mode == 8 || mode == 46 || mode == 51)) return;
    float* m = PedMatrix(ped); float* f = PedFrame(ped);
    if (!m || !f) return;
    const float d[3] = {m[12] - g_aimHeading.pos[0], m[13] - g_aimHeading.pos[1], m[14] - g_aimHeading.pos[2]};
    if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 4.0f) return;   // moved far (teleport...): leave it
    std::memcpy(m, g_aimHeading.mat, sizeof g_aimHeading.mat);
    std::memcpy(f + 4, g_aimHeading.frame, sizeof g_aimHeading.frame);
}

// Climbing: the camera aims at a point CTaskSimpleClimb::GetCameraTargetPos works out from the handhold and the time of
// the climb animation (task +0x2C: CAnimBlendAssociation, time +0x20), which only moves on ticks: the camera gets the
// blend of the last two ticks' times.
// The aimed point jumps by about 1 m when the climb starts (from the player to the handhold) and when it ends (the player
// is put on top at once). The first tick of the climb slides from one to the other; during the tick that ends it, the
// camera aims at the player's real place.
constexpr uintptr_t ADDR_GetTaskClimb = 0x601180;   // CTask* CPedIntelligence::GetTaskClimb()  thiscall
constexpr uintptr_t SITE_ClimbTarget = 0x5273A1, EXPECT_ClimbTarget = 0x67A390;   // in CCamera::Process
struct ClimbCam { uintptr_t anim = 0; float prev = 0, curr = 0; bool climbing = false, starting = false, ended = false; } g_climbCam;
uintptr_t PlayerClimbTask() {
    __try {   // the player may be rebuilt (loading a save)
        const uintptr_t ped = *reinterpret_cast<const uintptr_t*>(ADDR_PlayerPed);
        if (!ped) return 0;
        void* intel = *reinterpret_cast<void**>(ped + 0x47C);
        if (!intel) return 0;
        return reinterpret_cast<uintptr_t(__thiscall*)(void*)>(ADDR_GetTaskClimb)(intel);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
uintptr_t PlayerClimbAnim() {
    const uintptr_t task = PlayerClimbTask();
    return task ? *reinterpret_cast<const uintptr_t*>(task + 0x2C) : 0;
}
void OnTickClimbCam() {
    const uintptr_t task = g_camFrame && g_camHooks ? PlayerClimbTask() : 0;
    g_climbCam.starting = task && !g_climbCam.climbing;
    g_climbCam.ended = !task && g_climbCam.climbing;
    g_climbCam.climbing = task != 0;
    const uintptr_t anim = task ? *reinterpret_cast<const uintptr_t*>(task + 0x2C) : 0;
    if (!anim) { g_climbCam.anim = 0; return; }
    const float t = *reinterpret_cast<const float*>(anim + 0x20);
    g_climbCam.prev = (anim == g_climbCam.anim && t >= g_climbCam.curr) ? g_climbCam.curr : t;   // new or restarted: no blend
    g_climbCam.curr = t;
    g_climbCam.anim = anim;
}
using ClimbTargetFn = void(__fastcall*)(void*, void*, void*, float*);
ClimbTargetFn g_origClimbTarget = nullptr;
bool g_climbEase = false;   // set while the drawn frames of the climb's first tick run the camera
void __fastcall HookedClimbTarget(void* task, void* edx, void* ped, float* out) {   // CTaskSimpleClimb::GetCameraTargetPos
    g_origClimbTarget(task, edx, ped, out);
    if (!g_climbEase || !ped) return;
    const float* m = PedMatrix(reinterpret_cast<uintptr_t>(ped));
    if (!m) return;
    const float w = TickAlpha();
    for (int k = 0; k < 3; ++k) out[k] = m[12 + k] + (out[k] - m[12 + k]) * w;
}

// The cameras behind CJ and behind a vehicle divide the step they want by max(1, CTimer::ms_fTimeStep) to get a turn speed:
// above 50 fps that is 1 and they came round too slowly. The 1.0 of that max() is read from here instead: 1 for the game's
// own runs, almost 0 on the drawn frames.
// Process_FollowPed_SA (first two), Process_FollowCar_SA (next two), its sibling at 0x525E50 (last two).
constexpr uintptr_t SITE_CamMinStep[6] = {0x52381D, 0x523830, 0x524FD7, 0x524FEA, 0x5262C1, 0x5262D4};
float g_camMinStep = 1.0f;
// The same max(1, step) in CCam::Process (0x5275BC), for the speed of CJ that smooths his position: too low above 50 fps,
// so the camera trailed behind him. A constant is enough there.
bool PatchCamFollow() {
    constexpr uintptr_t site = 0x5275BC;
    const uint8_t expect[5] = {0x68, 0x00, 0x00, 0x80, 0x3F};   // push 1.0f
    auto* p = reinterpret_cast<uint8_t*>(site);
    DWORD old;
    if (std::memcmp(p, expect, 5) != 0 || !VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    const float smallest = 0.01f;
    std::memcpy(p + 1, &smallest, 4);
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return true;
}
bool PatchCamMinStep() {
    const uint8_t expect[6] = {0xD9, 0x05, 0x24, 0x86, 0x85, 0x00};   // fld dword ptr [0x858624]
    for (uintptr_t site : SITE_CamMinStep)
        if (std::memcmp(reinterpret_cast<const void*>(site), expect, 6) != 0) {
            Log("camera turn speed patch: unexpected code at %08X, skipped", unsigned(site));
            return false;
        }
    for (uintptr_t site : SITE_CamMinStep) {
        auto* p = reinterpret_cast<uint8_t*>(site);
        DWORD old;
        if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &old)) return false;
        *reinterpret_cast<float**>(p + 2) = &g_camMinStep;
        VirtualProtect(p, 6, old, &old);
        FlushInstructionCache(GetCurrentProcess(), p, 6);
    }
    return true;
}

// The same two cameras drop what is too small on each run: a turn speed under 0.0001 (first four) and an angle that moved
// by less than 0.0001 rad (last four). A drawn frame moves less than that at very high frame rates and the camera waited
// before following: the limits, only used there, shrink with the time the frame stands for. The last two are those of the
// camera moving back out after a wall (0x520190): how far it must have moved, and its largest step.
constexpr uintptr_t ADDR_CamLimits[] = {0x8CCE7C, 0x8CCE78, 0x8CCEBC, 0x8CCEB4, 0x8CCE70, 0x8CCE68, 0x8CCEAC, 0x8CCEA4,
                                        0x8CCE08, 0x8CCE04};
constexpr int NumCamLimits = int(sizeof ADDR_CamLimits / sizeof *ADDR_CamLimits);
struct CamLimits {
    float saved[NumCamLimits];
    explicit CamLimits(float share) {
        for (int i = 0; i < NumCamLimits; ++i) {
            float& v = *reinterpret_cast<float*>(ADDR_CamLimits[i]);
            saved[i] = v;
            v *= share;
        }
    }
    ~CamLimits() { for (int i = 0; i < NumCamLimits; ++i) *reinterpret_cast<float*>(ADDR_CamLimits[i]) = saved[i]; }
};

void ReadMouseBetweenTicks(MouseState& n, uint8_t* pad) {
    n.z = n.x = n.y = 0.0f; n.wheelUp = n.wheelDown = 0;   // stays so if the mouse can't be read (window not active)
    if (!MouseCallRemoved()) {   // not while another mod holds the mouse
        g_origUpdateMouse(pad, nullptr);
        NoteMouse(n);
    }
    g_mouseAcc[0] += n.z; g_mouseAcc[1] += n.x; g_mouseAcc[2] += n.y;
    g_mouseAccUp |= n.wheelUp != 0; g_mouseAccDown |= n.wheelDown != 0;
    g_mouseSub = true;
}

void CameraEveryFrame() {
    const bool live = g_camOwed && CamFrameWanted();
    if (live != g_camLive) {   // nothing kept from the other way
        g_camLive = live;
        Interp::ForgetCamera();
        RestoreFov();
        RestoreTheCamera();
        g_camMatValid = false;
        g_camSplit.last = 0;
    }
    MouseState& n = *reinterpret_cast<MouseState*>(ADDR_NewMouse);
    uint8_t* pad = reinterpret_cast<uint8_t*>(ADDR_Pad0);   // CPad: NewState (0x30 bytes), then OldState
    if (!live) {
        g_aimHeading.valid = false;   // kept only from one live frame to the next
        // the buttons and the wheel are still followed; the game keeps seeing the tick's mouse
        if (g_renderOnly && g_logicHz > 0 && g_camHooks && !MouseCallRemoved() && *reinterpret_cast<const int*>(ADDR_GameState) == 9) {
            MouseState seen[2];   // new, old
            std::memcpy(seen, &n, sizeof seen);
            ReadMouseBetweenTicks(n, pad);
            g_mouseUnused[0] += n.z; g_mouseUnused[1] += n.x; g_mouseUnused[2] += n.y;
            std::memcpy(&n, seen, sizeof seen);
        }
        return;
    }
    const bool tickFrame = !g_renderOnly;
    const MouseState tickMouse = n;
    uint8_t* oldKeys = reinterpret_cast<uint8_t*>(ADDR_OldKeys);
    MouseState& oldMouse = *reinterpret_cast<MouseState*>(ADDR_OldMouse);
    static uint8_t saveKeys[SIZE_Keys];
    const MouseState saveMouse = oldMouse;
    uint8_t oldState[0x30];
    if (tickFrame) {
        if (!MouseCallRemoved()) {   // the moves of the tick's own read (what was not shown yet), its buttons as given
            n = g_mouseFresh;
            std::memcpy(&n, &tickMouse, offsetof(MouseState, z));
        }
    } else {
        ReadMouseBetweenTicks(n, pad);
        // What was pressed at the last tick is "just pressed" until the next one: only the tick frame may see that. The
        // game's camera asks the pad only; the keys and the mouse buttons are for the mods that add a camera key.
        std::memcpy(oldState, pad + 0x30, 0x30);
        std::memcpy(pad + 0x30, pad, 0x30);
        std::memcpy(saveKeys, oldKeys, SIZE_Keys);
        std::memcpy(oldKeys, reinterpret_cast<const uint8_t*>(ADDR_NewKeys), SIZE_Keys);
        oldMouse = n;
    }
    float& step = *reinterpret_cast<float*>(ADDR_TimeStepF);
    const float savedStep = step;
    const float share = float(SplitFrac(g_camSplit));
    step = g_tickStep * share;
    // The aiming cameras turn the player and place themselves from his heading and one of his bones. The tick puts both
    // back as simulated: the camera shook left and right. It starts from the heading it left on the last frame, and on the
    // tick frame from the skeletons that frame showed (Interp::ShowKeptSkeletons).
    const uintptr_t player = *reinterpret_cast<const uintptr_t*>(ADDR_PlayerPed);
    PutAimHeading(player);
    if (tickFrame) Interp::ShowKeptSkeletons(true);
    g_camTurnedPlayer = false;
    float* climbTime = g_climbCam.anim && PlayerClimbAnim() == g_climbCam.anim ? reinterpret_cast<float*>(g_climbCam.anim + 0x20) : nullptr;
    const float climbReal = climbTime ? *climbTime : 0.0f;
    if (climbTime) *climbTime = g_climbCam.prev + (g_climbCam.curr - g_climbCam.prev) * TickAlpha();
    g_climbEase = g_climbCam.starting;
    float* playerPos = g_climbCam.ended && player ? PedMatrix(player) : nullptr;
    if (playerPos) playerPos += 12;   // CMatrix position
    float shownPos[3] = {};
    if (playerPos) {   // the tick that ended the climb: aim at the real place, not at the shown one rising to it
        std::memcpy(shownPos, playerPos, sizeof shownPos);
        if (!Interp::RealPosition(player, playerPos)) playerPos = nullptr;
    }
    g_camMinStep = 0.01f;
    { ClockShift shift; CamLimits limits(share); g_origCameraProcess(reinterpret_cast<void*>(ADDR_TheCamera), nullptr); }
    g_camMinStep = 1.0f;
    if (playerPos) std::memcpy(playerPos, shownPos, sizeof shownPos);
    g_climbEase = false;
    if (climbTime) *climbTime = climbReal;
    if (tickFrame) Interp::ShowKeptSkeletons(false);
    if (g_camTurnedPlayer || !g_camHeadingHooks) KeepAimHeading(player);
    else g_aimHeading.valid = false;   // the simulation turns him: leave its heading
    if (player) Interp::NoteShownByCamera(player);
    g_camRan = true;
    step = savedStep;
    if (tickFrame) n = tickMouse;
    else {
        std::memcpy(pad + 0x30, oldState, 0x30);
        std::memcpy(oldKeys, saveKeys, SIZE_Keys);
        oldMouse = saveMouse;
    }
}

void __cdecl HookedConstructList() {
    Telemetry::Stamp(Telemetry::M_ListStart);
    // The sea fills draw buckets here once per tick, emptied when drawn: run again on render-only frames.
    if (g_logicHz > 0 && g_renderOnly && g_waterRedo) { reinterpret_cast<void(__cdecl*)()>(SITE_WaterFn)(); RestoreWaterCounter(); }
    const double t0 = Interp::NowUs();
    if (!g_renderOnly) PlaceArrows();
    if (g_interpolate) Interp::ApplyEntities(TickAlpha());
    CameraEveryFrame();   // after the blend: the camera follows the shown player
    WheelBetweenTicks();
    if (g_logicHz > 0 && g_renderOnly) SplitRenderOnly();   // after the blend: effects follow the shown entities
    if (g_logicHz > 0) ReleaseParticles(TickAlpha());   // what the simulation emitted, spread over the drawn frames
    UpdateStreakStep();
    // the camera too (blended again before RwCameraBeginUpdate): PreRender, shadows and effects see the shown one
    if (g_interpolate && !g_camLive) Interp::ApplyCamera(!g_renderOnly, TickAlpha());
    if (g_interpolate && !g_camLive) ApplyFov(TickAlpha()); else RestoreFov();
    RestoreTheCamera();   // the render list is built with the tick camera (blending it there made objects blink)
    if (g_interpolate && g_logicHz > 0) ApplySun(TickAlpha()); else RestoreSun();
    if (g_interpolate && g_logicHz > 0) UpdateStencilShadows();
    Telemetry::Stamp(Telemetry::M_BlendEnd);
    const double t1 = Interp::NowUs();
    g_origConstructList();
    if (g_interpolate && g_logicHz > 0 && !g_camLive) ApplyTheCamera(TickAlpha());   // PreRender, sky, effects: the shown camera
    const double t2 = Interp::NowUs();
    Interp::g_timing.applyEntUs += t1 - t0;
    Interp::g_timing.constructUs += t2 - t1;
    ++Interp::g_timing.frames;
    Telemetry::Stamp(Telemetry::M_ListEnd);
}

// CRealTimeShadowManager::Update draws the ped shadows from their skeletons right after PreRender: blended just before.
constexpr uintptr_t SITE_RtShadows = 0x53EA0D, EXPECT_RtShadows = 0x706AB0;
using RtShadowsFn = void(__fastcall*)(void*, void*);
RtShadowsFn g_origRtShadows = nullptr;
bool g_hierDone = false;
void __fastcall HookedRtShadows(void* self, void* edx) {
    if (g_interpolate && !g_hierDone) { Interp::ApplyHierarchies(!g_renderOnly, TickAlpha()); g_hierDone = true; }
    g_origRtShadows(self, edx);
}
// CPedIntelligence::ProcessAfterPreRender puts the props held by peds (bottle, cigarette, box...) on the hand bone, before
// the shadows: the skeletons are blended before it too.
constexpr uintptr_t SITE_PedsAfterPreRender = 0x53EA03, EXPECT_PedsAfterPreRender = 0x563430;
VoidFn g_origPedsAfterPreRender = nullptr;
void __cdecl HookedPedsAfterPreRender() {
    if (g_interpolate && !g_hierDone) { Interp::ApplyHierarchies(!g_renderOnly, TickAlpha()); g_hierDone = true; }
    g_origPedsAfterPreRender();
}
// Hands of a cyclist: CBmx::ProcessDrivingAnims, in the tick, raises two flags of the bike (+0x7B4 / +0x7B5);
// ProcessAfterPreRender then calls 0x6B7F90, which bends the arms onto the handlebar and clears them. The tick's flags are
// given again on the other frames, otherwise the arms shook.
constexpr uintptr_t SITE_BikeHands = 0x601B91, EXPECT_BikeHands = 0x6B7F90;
using BikeHandsFn = void(__fastcall*)(void*, void*, void*);
BikeHandsFn g_origBikeHands = nullptr;
// The bikes of the last tick frame (emptied at the first call after each tick).
struct BikeHands { uint8_t* bike; uint8_t flags[2]; };
constexpr int MaxBikeHands = 64;
BikeHands g_bikeHands[MaxBikeHands];
int g_bikeHandsCount = 0;
unsigned g_bikeHandsTick = ~0u;
void __fastcall HookedBikeHands(void* bike, void* edx, void* ped) {
    uint8_t* b = static_cast<uint8_t*>(bike);
    if (!(g_renderOnly && g_logicHz > 0) && g_bikeHandsTick != g_ticks) { g_bikeHandsTick = g_ticks; g_bikeHandsCount = 0; }
    int i = 0;
    while (i < g_bikeHandsCount && g_bikeHands[i].bike != b) ++i;
    if (g_renderOnly && g_logicHz > 0) {
        if (i < g_bikeHandsCount) { b[0x7B4] = g_bikeHands[i].flags[0]; b[0x7B5] = g_bikeHands[i].flags[1]; }
    } else {
        if (i == g_bikeHandsCount && g_bikeHandsCount < MaxBikeHands) {
            i = g_bikeHandsCount++;
            g_bikeHands[i].bike = b;
        }
        if (i < g_bikeHandsCount) {
            g_bikeHands[i].flags[0] = b[0x7B4];
            g_bikeHands[i].flags[1] = b[0x7B5];
        }
    }
    g_origBikeHands(bike, edx, ped);
}

// Script menus (shops: clothes, Ammu-Nation, barber...): CMenuSystem::Process runs on every drawn frame and reads a press
// as "down now, up before", states that only change on ticks: one press counted several times. On frames without a tick
// the menu sees "before" = "now".
constexpr uintptr_t SITE_MenuSystem = 0x58FCDA, EXPECT_MenuSystem = 0x582630;
using MenuSystemFn = void(__cdecl*)(int);
MenuSystemFn g_origMenuSystem = nullptr;
void __cdecl HookedMenuSystem(int id) {
    if (!(g_renderOnly && g_logicHz > 0)) { g_origMenuSystem(id); return; }
    uint8_t* pad = reinterpret_cast<uint8_t*>(ADDR_Pad0);
    uint8_t* oldKeys = reinterpret_cast<uint8_t*>(ADDR_OldKeys);
    uint8_t* oldMouse = reinterpret_cast<uint8_t*>(ADDR_OldMouse);
    static uint8_t savePad[0x30], saveKeys[SIZE_Keys], saveMouse[sizeof(MouseState)];
    std::memcpy(savePad, pad + 0x30, 0x30);
    std::memcpy(saveKeys, oldKeys, SIZE_Keys);
    std::memcpy(saveMouse, oldMouse, sizeof saveMouse);
    std::memcpy(pad + 0x30, pad, 0x30);
    std::memcpy(oldKeys, reinterpret_cast<const uint8_t*>(ADDR_NewKeys), SIZE_Keys);
    std::memcpy(oldMouse, reinterpret_cast<const uint8_t*>(ADDR_NewMouse), sizeof saveMouse);
    g_origMenuSystem(id);
    std::memcpy(pad + 0x30, savePad, 0x30);
    std::memcpy(oldKeys, saveKeys, SIZE_Keys);
    std::memcpy(oldMouse, saveMouse, sizeof saveMouse);
}

char __cdecl HookedCameraBegin(uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f, uint32_t g) {
    const double t0 = Interp::NowUs();
    if (g_interpolate) {
        if (!g_hierDone) Interp::ApplyHierarchies(!g_renderOnly, TickAlpha());
        if (!g_camLive) Interp::ApplyCamera(!g_renderOnly, TickAlpha());
    }
    g_hierDone = false;
    Interp::g_timing.applyCamUs += Interp::NowUs() - t0;
    Telemetry::Stamp(Telemetry::M_SceneStart);
    return g_origCameraBegin(a, b, c, d, e, f, g);
}

// ---- loading a save / starting a new game ---------------------------------------------------------------------
// CGame::ShutDownForRestart frees the world (entities, effect systems). The real state is put back before it, while the
// entities still exist, then everything kept from the last ticks is forgotten.
constexpr uintptr_t SITE_Restart[3] = {0x748E04, 0x748E3E, 0x53C758}, EXPECT_Restart = 0x53C550;
VoidFn g_origRestart[3] = {};
void ForgetDetails();
void ForgetAll() {
    ForgetDetails();
    g_prtCount = 0;
    ForgetTickLights();
    g_sunPrev.idx = g_sunCur.idx = -1;
    g_fovTick = ~0u;
    g_tcPtr = nullptr;
    g_camMatValid = false;
    for (auto& m : g_markerCurr) m.used = false;
    for (auto& r : g_ropeCurr) r.used = false;
    for (auto& p : g_paneCurr) p.used = false;
    g_birdTick = ~0u;
    for (auto& s : g_streaks) s = StreakPast{};
    for (auto& h : g_heliTgt) { h.veh = nullptr; h.set = false; }
    g_climbCam = ClimbCam{};
    g_aimHeading.valid = false;
    g_bikeHandsCount = 0;
    g_camOwed = g_camOwedPrev = g_camRan = false;
    g_mouseAcc[0] = g_mouseAcc[1] = g_mouseAcc[2] = 0.0f;
    g_mouseUnused[0] = g_mouseUnused[1] = g_mouseUnused[2] = 0.0f;
    g_mouseAccUp = g_mouseAccDown = g_mouseSub = g_mouseHasAcc = false;
    g_fx.have = g_break.have = false;
    g_fx.last = g_break.last = g_camSplit.last = 0;
    g_mapWheel = 0;
    ForgetMousePresses();
    Interp::Reset();
}
template <int I> void __cdecl HookedRestart() {
    FlushGuard();
    Interp::Restore();
    RestoreSun();
    RestoreFov();
    RestoreTheCamera();
    g_origRestart[I]();
    ForgetAll();
    Log("world rebuilt (save loaded or new game): everything kept for the blend forgotten");
}

// ---- frame cap ------------------------------------------------------------------------------------------------
// The keyboard and the mouse are read when a frame starts. With a cap the wait is therefore done before the frame, not
// after it: only the time its work needs is kept (the slowest of the last frames of its kind, graphics card included).
bool g_lowLatency = true;
constexpr int WorkFrames = 32;
struct WorkTimes { LONGLONG t[WorkFrames]; unsigned n; } g_work[2];   // frames without a tick, with one
LONGLONG g_frameStart = 0;
LONGLONG QpcNow() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
LONGLONG QpcFreq() {
    static LARGE_INTEGER f;
    if (!f.QuadPart) { QueryPerformanceFrequency(&f); timeBeginPeriod(1); }
    return f.QuadPart;
}
// A D3D9 event query tells when the graphics card has drawn everything sent so far.
struct GpuFence {
    void* dev = nullptr; void* query = nullptr; bool failed = false, pending = false;
    template <class F> F Method(void* obj, int index) { return reinterpret_cast<F>(VTable(obj)[index]); }
    void Drop() {
        if (query) Method<ULONG(WINAPI*)(void*)>(query, 2)(query);   // Release
        query = nullptr; dev = nullptr; pending = false; failed = false;
    }
    void Mark(void* device) {
        if (dev != device) { Drop(); dev = device; }
        if (!query && !failed)   // CreateQuery, D3DQUERYTYPE_EVENT
            failed = Method<HRESULT(WINAPI*)(void*, int, void**)>(device, 118)(device, 8, &query) != 0 || !query;
        pending = query && Method<HRESULT(WINAPI*)(void*, DWORD)>(query, 6)(query, 1) == 0;   // Issue(D3DISSUE_END)
    }
    bool Done() {   // GetData, D3DGETDATA_FLUSH: S_FALSE while the card is still drawing
        if (pending) pending = Method<HRESULT(WINAPI*)(void*, void*, DWORD, DWORD)>(query, 7)(query, nullptr, 0, 1) == S_FALSE;
        return !pending;
    }
} g_gpu;

void DropGpuFence() { g_gpu.Drop(); }

// Sleeps for most of the wait, spins for the last ~2 ms.
void WaitUntil(LONGLONG target) {
    for (LONGLONG left; (left = target - QpcNow()) > 0;) {
        if (left * 1000 / QpcFreq() >= 2) Sleep(1); else YieldProcessor();
    }
}
void WaitBeforeFrame() {   // right after Present
    const bool playing = *reinterpret_cast<const int*>(ADDR_GameState) == 9 && !*reinterpret_cast<const volatile uint8_t*>(ADDR_MenuActive);
    if (g_lowLatency && g_fpsCap > 0 && playing) {
        const WorkTimes& w = g_work[g_nextPresentQpc >= g_lastTickQpc + g_tickPeriodQpc];
        LONGLONG slowest = 0;
        for (LONGLONG t : w.t) if (t > slowest) slowest = t;
        if (w.n >= WorkFrames) WaitUntil(g_nextPresentQpc - slowest - slowest / 4 - QpcFreq() * 3 / 2000);
    }
    g_frameStart = QpcNow();
}
// Loading screens: their fades are a fixed number of pictures, paced by the monitor only: held at 60 per second. The
// progress bar is drawn once per file loaded: never waited for.
constexpr uintptr_t ADDR_SplashFading = 0xBAB31C, ADDR_LoadingScreen = 0xBAB318;
constexpr uintptr_t SITE_LoadingBar = 0x590D9F, ADDR_DrawLoadingBar = 0x590570;
bool g_loadingBar = false;
void __cdecl HookedLoadingBar() {
    g_loadingBar = true;
    reinterpret_cast<void(__cdecl*)()>(ADDR_DrawLoadingBar)();
    g_loadingBar = false;
}
void StayResponsive();
void LimitFrame(void* dev) {
    StayResponsive();
    if (g_loadingBar) return;
    const bool splash = *reinterpret_cast<const volatile uint8_t*>(ADDR_SplashFading) != 0 &&
        (*reinterpret_cast<const volatile uint8_t*>(ADDR_LoadingScreen) || *reinterpret_cast<const int*>(ADDR_GameState) < 9);
    const int cap = splash && (g_fpsCap <= 0 || g_fpsCap > 60) ? 60 : g_fpsCap;
    if (cap <= 0) return;
    static LONGLONG next = 0;
    const LONGLONG period = QpcFreq() / cap;
    if (g_lowLatency) {
        g_gpu.Mark(dev);
        while (!g_gpu.Done() && QpcNow() < next) SwitchToThread();
        WorkTimes& w = g_work[!g_renderOnly];
        // still drawing when the frame must be shown: more time is kept next time
        w.t[w.n++ % WorkFrames] = QpcNow() - g_frameStart + (g_gpu.pending ? QpcFreq() / 1000 : 0);
    }
    WaitUntil(next);
    const LONGLONG now = QpcNow();
    // If we fell behind (loading screen, hitch), restart the schedule instead of catching up.
    next = now > next + period ? now + period : next + period;
    g_nextPresentQpc = next;   // when the next frame will be shown
}

// ---- startup video mode and frame limiter ------------------------------------------------------------------
// psSelectDevice takes the video mode saved in gta_sa.set if the list of usable modes accepts it. Right after that list is
// built, the mode matching the desktop is put there.
constexpr uintptr_t SITE_VideoModes = 0x74629C, EXPECT_VideoModes = 0x745AF0;
constexpr uintptr_t ADDR_PrefsVideoMode = 0xBA6820;
constexpr uintptr_t ADDR_RwEngineGetNumVideoModes = 0x7F2CC0, ADDR_RwEngineGetVideoModeInfo = 0x7F2CF0;
constexpr uintptr_t ADDR_FrameLimiter = 0xBA6794;   // CMenuManager::m_bFrameLimiterOn (30 fps cap of the main loop)
struct RwVideoMode { int width, height, depth, flags, refRate, format, pad[4]; };   // flags & 1 = exclusive (fullscreen)
using VideoModesFn = const int*(__cdecl*)();
VideoModesFn g_origVideoModes = nullptr;
bool g_noFrameLimiter = true;
// Idle starts by waiting until 14 ms went by since the last frame ("cmp eax, 14 / jb"), whatever the limiter's setting:
// ~71 fps at most. NoFrameLimiter=1 removes the wait (SilentPatch does too).
constexpr uintptr_t SITE_FrameDelay = 0x53E94A;
bool PatchFrameDelay() {
    static const uint8_t expect[5] = {0x83, 0xF8, 0x0E, 0x72, 0xE1};
    auto* p = reinterpret_cast<uint8_t*>(SITE_FrameDelay);
    if (std::memcmp(p, expect, 5) != 0) return false;
    DWORD old;
    if (!VirtualProtect(p, 5, PAGE_EXECUTE_READWRITE, &old)) return false;
    p[3] = p[4] = 0x90;
    VirtualProtect(p, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return true;
}
// The mode put there at startup. When the game's menu changes it, DesktopResolution=0 is written to the ini: that choice
// is kept from then on.
int g_forcedVideoMode = -1;
void CheckVideoModeChoice() {
    if (g_forcedVideoMode < 0) return;
    const int now = *reinterpret_cast<const volatile int*>(ADDR_PrefsVideoMode);
    if (now == g_forcedVideoMode) return;
    WritePrivateProfileStringW(L"Renewed120", L"DesktopResolution", L"0", g_iniPath);
    Log("video mode changed in the game's menu (%d -> %d): DesktopResolution=0 written, that choice is kept", g_forcedVideoMode, now);
    g_forcedVideoMode = -1;
}

const int* __cdecl HookedVideoModes() {
    const int* usable = g_origVideoModes();
    DEVMODEW dm{}; dm.dmSize = sizeof(dm);
    if (!usable || !EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm)) return usable;
    const int n = reinterpret_cast<int(__cdecl*)()>(ADDR_RwEngineGetNumVideoModes)();
    int best = -1, bestDepth = 0;
    for (int i = 1; i < n; ++i) {   // mode 0 is the windowed one
        RwVideoMode m{};
        reinterpret_cast<void*(__cdecl*)(RwVideoMode*, int)>(ADDR_RwEngineGetVideoModeInfo)(&m, i);
        if (!usable[i] || !(m.flags & 1)) continue;
        if (m.width == int(dm.dmPelsWidth) && m.height == int(dm.dmPelsHeight) && m.depth > bestDepth) { best = i; bestDepth = m.depth; }
    }
    if (best > 0) {
        *reinterpret_cast<int*>(ADDR_PrefsVideoMode) = best;
        g_forcedVideoMode = best;
        Log("desktop resolution %lux%lu: video mode %d", dm.dmPelsWidth, dm.dmPelsHeight, best);
    } else Log("desktop resolution %lux%lu: no matching video mode, keeping the saved one", dm.dmPelsWidth, dm.dmPelsHeight);
    if (g_noFrameLimiter) *reinterpret_cast<uint8_t*>(ADDR_FrameLimiter) = 0;
    return usable;
}

HRESULT WINAPI HookedPresent(void* dev, const RECT* src, const RECT* dst, HWND wnd, const void* dirty) {
    if (!IsGameDevice(dev)) return g_origPresent(dev, src, dst, wnd, dirty);   // see GameDevice
    Telemetry::Stamp(Telemetry::M_PresentHook);
    if (g_noFrameLimiter) *reinterpret_cast<volatile uint8_t*>(ADDR_FrameLimiter) = 0;   // the menu or gta_sa.set may turn it on
    FlushGuard();   // normally done before the HUD already (HookedRender2d)
    CheckVideoModeChoice();
    UpdatePrevCam();   // this frame's camera, for the next frame's spark streaks
    ++g_presentCount;
    Telemetry::OnFrame();
    // The game restyles its window at times: keep it borderless. A minimized window is left alone.
    if (g_borderless && g_bwnd) {
        static unsigned n = 0, logged = 0;
        if ((++n & 15) == 0 && IsWindow(g_bwnd) && !IsIconic(g_bwnd)) {
            const LONG st = GetWindowLongW(g_bwnd, GWL_STYLE);
            RECT r{}; GetWindowRect(g_bwnd, &r);
            if ((st & (WS_CAPTION | WS_THICKFRAME)) || r.left != g_bx || r.top != g_by || r.right - r.left != g_bw || r.bottom - r.top != g_bh) {
                SetWindowLongW(g_bwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
                SetWindowPos(g_bwnd, HWND_TOP, g_bx, g_by, g_bw, g_bh, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
                if (logged < 20) {
                    ++logged;
                    Log("borderless window re-applied (style %08lX rect %ld,%ld %ldx%ld)%s", st, r.left, r.top, r.right - r.left,
                        r.bottom - r.top, logged == 20 ? ", not logged any more" : "");
                }
            }
        }
    }
    Telemetry::Stamp(Telemetry::M_PresentIn);
    LimitFrame(dev);   // before Present: the frame is shown at its scheduled time (see FrameQpc)
    Telemetry::Stamp(Telemetry::M_WaitEnd);
    const HRESULT hr = g_origPresent(dev, src, dst, wnd, dirty);
    if (g_vsync && g_fpsCap <= 0) {
        // VSync paces the frames: the next one is blended for one refresh later, on an even grid (tick frames start later
        // but are shown on the same beat), pulled gently towards the real Present times.
        static LARGE_INTEGER freq;
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        const LONGLONG period = freq.QuadPart / (g_monitorHz > 0 ? g_monitorHz : 60);
        LONGLONG next = g_nextPresentQpc + period;
        const LONGLONG target = now.QuadPart + period;
        if (next < now.QuadPart || next > target + 2 * period) next = target;   // fell behind (hitch, loading) or ran ahead
        else next += (target - next) / 32;
        g_nextPresentQpc = next;
    }
    Telemetry::EndFrame(!g_renderOnly, *reinterpret_cast<const int*>(ADDR_GameState) == 9 &&
                                           !*reinterpret_cast<const volatile uint8_t*>(ADDR_MenuActive));
    WaitBeforeFrame();
    return hr;
}

// The game's window (RsGlobal.ps->window: [[0xC17054]]), null before the game made it.
HWND GameWindow() {
    const uintptr_t ps = *reinterpret_cast<const uintptr_t*>(0xC17054);
    return ps ? *reinterpret_cast<const HWND*>(ps) : nullptr;
}

// Both CreateDevice hooks (ours at startup, the game's object in HookedEngineStart) end here with their own original.
HRESULT CreateDeviceWith(CreateDeviceFn orig, void* d3d, UINT adapter, UINT type, HWND wnd, DWORD flags,
                         PresentParams* pp, void** outDev) {
    // The two hooks can call each other through another mod's function in the same slot: only the outer call works.
    static bool inside = false;
    if (inside) return orig(d3d, adapter, type, wnd, flags, pp, outDev);
    inside = true;
    // A device made for another window than the game's is another mod's (e.g. a dummy one to find the D3D9 functions):
    // left as it is. The game makes its window before its device.
    const HWND devWnd = wnd ? wnd : (pp ? pp->hDeviceWindow : nullptr), game = GameWindow();
    const bool ours = game && devWnd == game;
    if (ours) {
        g_adapter = adapter;
        Fix(adapter, pp, "CreateDevice");
        if (wnd) { g_gameWnd = wnd; ApplyFpsCap(wnd); }
    } else Log("CreateDevice on another window (%p, not the game's %p): left as it is", devWnd, game);
    HRESULT hr = orig(d3d, adapter, type, wnd, flags, pp, outDev);
    if (ours && hr == 0 && pp) ApplyBorderless(pp->hDeviceWindow ? pp->hDeviceWindow : wnd, pp);
    // Reset and Present are hooked from the game's device only (LateHookDevice still covers a missed one).
    if (ours && hr == 0 && outDev && *outDev && !g_origReset) {
        if (!PatchVTable(*outDev, VT_Reset, reinterpret_cast<void*>(&HookedReset),
                         reinterpret_cast<void**>(&g_origReset)))
            Log("failed to hook Reset");
    }
    if (ours && hr == 0 && outDev && *outDev && !g_origPresent) {
        if (!PatchVTable(*outDev, VT_Present, reinterpret_cast<void*>(&HookedPresent),
                         reinterpret_cast<void**>(&g_origPresent)))
            Log("failed to hook Present");
    }
    inside = false;
    return hr;
}

HRESULT WINAPI HookedCreateDevice(void* d3d, UINT adapter, UINT type, HWND wnd, DWORD flags,
                                  PresentParams* pp, void** outDev) {
    return CreateDeviceWith(g_origCreateDevice, d3d, adapter, type, wnd, flags, pp, outDev);
}

// Something else can take IDirect3D9::CreateDevice and call the real one directly (seen: a Windows compatibility fix on
// gta_sa.exe, apphelp.dll). Checked on every frame until done: Present is hooked on the game's device.
void KeepDeviceHooks();
void LateHookDevice() {
    if (g_origPresent) { KeepDeviceHooks(); return; }
    void* dev = GameDevice();
    const HWND wnd = GameWindow();
    if (!dev || !wnd) return;
    // Reset is left alone: the device was not made borderless, and changing its parameters then made the resets fail.
    if (!PatchVTable(dev, VT_Present, reinterpret_cast<void*>(&HookedPresent), reinterpret_cast<void**>(&g_origPresent))) {
        static bool failed = false;
        if (!failed) { failed = true; Log("failed to hook Present"); }
        return;
    }
    g_gameWnd = wnd;
    ApplyFpsCap(wnd);
    Log("the game's device was created without the CreateDevice hook (another module took that call): Present hooked afterwards");
}

// Direct3D 9 can put its own functions back in the device's table when another mod uses effects (seen: the SMAA of
// Widescreen Fix): the frame cap was lost. Hooked again only over the function we had replaced, never over another mod's.
void KeepDeviceHooks() {
    void* dev = GameDevice();
    if (!dev) return;
    const auto keep = [dev](int index, void* hook, void* orig) {
        void* replaced = nullptr;
        return orig && VTable(dev)[index] == orig && PatchVTable(dev, index, hook, &replaced);
    };
    const bool present = keep(VT_Present, reinterpret_cast<void*>(&HookedPresent), reinterpret_cast<void*>(g_origPresent));
    const bool reset = keep(VT_Reset, reinterpret_cast<void*>(&HookedReset), reinterpret_cast<void*>(g_origReset));
    static bool logged = false;
    if ((present || reset) && !logged) { logged = true; Log("Direct3D removed the Present/Reset hooks (another mod's effects): put back"); }
}

// RwEngineStart makes the game's device with the Direct3D object RwEngineOpen made before. The startup hook is in the
// CreateDevice slot of our own object (Init); the game's can call another function (compatibility fix, another mod): it
// is checked and hooked too, right before the device is made.
constexpr uintptr_t SITE_EngineStart = 0x619D2E, EXPECT_EngineStart = 0x7F2E70, ADDR_RwD3D = 0xC97C20;
using EngineStartFn = int(__cdecl*)();
EngineStartFn  g_origEngineStart = nullptr;
CreateDeviceFn g_origCreateDeviceGame = nullptr;

HRESULT WINAPI HookedCreateDeviceGame(void* d3d, UINT adapter, UINT type, HWND wnd, DWORD flags,
                                      PresentParams* pp, void** outDev) {
    return CreateDeviceWith(g_origCreateDeviceGame, d3d, adapter, type, wnd, flags, pp, outDev);
}

// File name of the module holding this address, for the log ("?" if none).
void ModuleName(const void* p, char* out, size_t n) {
    char path[MAX_PATH] = "?";
    HMODULE m = nullptr;
    if (p && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                static_cast<LPCSTR>(p), &m))
        GetModuleFileNameA(m, path, MAX_PATH);
    const char* name = strrchr(path, '\\');
    strcpy_s(out, n, name ? name + 1 : path);
}

int __cdecl HookedEngineStart() {
    void* const d3d = *reinterpret_cast<void* const*>(ADDR_RwD3D);
    if (d3d) {
        void* const fn = VTable(d3d)[VT_CreateDevice];
        if (fn != reinterpret_cast<void*>(&HookedCreateDevice) && fn != reinterpret_cast<void*>(&HookedCreateDeviceGame)) {
            char now[MAX_PATH], startup[MAX_PATH];
            ModuleName(fn, now, sizeof now);
            ModuleName(reinterpret_cast<const void*>(g_origCreateDevice), startup, sizeof startup);
            const bool sameKind = g_d3d && VTable(d3d) == VTable(g_d3d);
            if (PatchVTable(d3d, VT_CreateDevice, reinterpret_cast<void*>(&HookedCreateDeviceGame),
                            reinterpret_cast<void**>(&g_origCreateDeviceGame)))
                Log("the game's Direct3D object (%s kind as ours) makes its device in %s, not through the startup hook (ours went to %s): hooked there too",
                    sameKind ? "same" : "another", now, startup);
            else Log("failed to hook the game's CreateDevice");
        }
    }
    return g_origEngineStart();
}

#include "details.inl"

// Every address in this file is for gta_sa.exe 1.0 US, which has 0x94BF at 0x82457C. Nothing is hooked on another exe.
uint32_t ExeSignature() {
    __try { return *reinterpret_cast<const uint32_t*>(0x82457C); } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

void Init(HMODULE self) {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(self, path, MAX_PATH);
    wchar_t* dot = wcsrchr(path, L'.');
    if (dot) *dot = 0;
    wchar_t ini[MAX_PATH];
    swprintf_s(ini, L"%s.ini", path);
    swprintf_s(g_logPath, L"%s.log", path);

    g_log = GetPrivateProfileIntW(L"Renewed120", L"Log", 1, ini) != 0;
    if (g_log) { FILE* f = nullptr; if (_wfopen_s(&f, g_logPath, L"w") == 0 && f) fclose(f); }  // truncate
    if (const uint32_t sig = ExeSignature(); sig != 0x94BF) {
        Log("this gta_sa.exe is not version 1.0 US (0x82457C = %08X, expected 000094BF): Renewed120 does nothing", unsigned(sig));
        // Shown before the game opens its window, so it cannot end up behind a fullscreen picture.
        MessageBoxW(nullptr, L"Renewed120 needs GTA San Andreas version 1.0 US.\n\nThis gta_sa.exe is another version, so Renewed120 is turned off. "
            L"The game will start without it.\n\nTo use Renewed120, downgrade the game to 1.0 US. To stop seeing this message, remove Renewed120.asi.",
            L"Renewed120", MB_OK | MB_ICONWARNING | MB_SETFOREGROUND | MB_TOPMOST);
        return;
    }
    g_fixRefresh = GetPrivateProfileIntW(L"Renewed120", L"RefreshRateFix", 1, ini) != 0;
    g_telemetry = GetPrivateProfileIntW(L"Renewed120", L"Telemetry", 0, ini) != 0;
    g_fpsCapSetting = static_cast<int>(GetPrivateProfileIntW(L"Renewed120", L"FpsCap", 0, ini));
    g_lowLatency = GetPrivateProfileIntW(L"Renewed120", L"FastControls", 1, ini) != 0;
    g_noFrameLimiter = GetPrivateProfileIntW(L"Renewed120", L"NoFrameLimiter", 1, ini) != 0;
    g_vsync = GetPrivateProfileIntW(L"Renewed120", L"VSync", 0, ini) != 0;
    if (g_vsync) {
        // psCameraShowRaster asks for rwRASTERFLIPWAITVSYNC only when the frame limiter or 0xBAB318 is on: its
        // "push 0" becomes "push 1", so RenderWare itself sets the D3D present interval.
        uint8_t* p = reinterpret_cast<uint8_t*>(0x745252);
        DWORD old;
        if (p[0] == 0x6A && p[1] == 0x00 && VirtualProtect(p, 2, PAGE_EXECUTE_READWRITE, &old)) {
            p[1] = 0x01;
            VirtualProtect(p, 2, old, &old);
            Log("VSync: on");
        } else { Log("VSync: unexpected code at 0x745252, off"); g_vsync = false; }
    } else Log("VSync: off");
    ApplyFpsCap(nullptr);
    const int askedHz = static_cast<int>(GetPrivateProfileIntW(L"Renewed120", L"LogicHz", 30, ini));
    g_iniLogicHz = askedHz;
    g_logicHz = askedHz <= 0 ? 0 : (askedHz < MinLogicHz ? MinLogicHz : (askedHz > MaxLogicHz ? MaxLogicHz : askedHz));
    if (g_logicHz != askedHz && askedHz > 0) Log("LogicHz=%d is outside %d-%d: %d used", askedHz, MinLogicHz, MaxLogicHz, g_logicHz);
    if (!g_fixRefresh && !g_telemetry && g_fpsCapSetting < 0 && g_logicHz <= 0) { Log("all modules disabled"); return; }
    if (g_logicHz > 0) {
        if (HookCall(SITE_TimerUpdate, reinterpret_cast<void*>(&HookedTimerUpdate),
                     reinterpret_cast<void**>(&g_origTimerUpdate), EXPECT_TimerUpdate) &&
            HookCall(SITE_GameProcess, reinterpret_cast<void*>(&HookedGameProcess),
                     reinterpret_cast<void**>(&g_origGameProcess), EXPECT_GameProcess))
            Log("logic/render split active: LogicHz=%d", g_logicHz);
        else { Log("logic/render split FAILED, running without it"); g_logicHz = 0; }
    }
    if (g_logicHz > 0) {
        if (HookCall(SITE_WaterFn, reinterpret_cast<void*>(&HookedWaterGate), reinterpret_cast<void**>(&g_origWaterGate), EXPECT_WaterFn))
            Log("water timing fix active");
    }
    if (g_logicHz > 0) {
        if (HookCall(SITE_ConstructList, reinterpret_cast<void*>(&HookedConstructList),
                     reinterpret_cast<void**>(&g_origConstructList), EXPECT_ConstructList) &&
            HookCall(SITE_CameraBegin, reinterpret_cast<void*>(&HookedCameraBegin),
                     reinterpret_cast<void**>(&g_origCameraBegin), EXPECT_CameraBegin)) {
            g_interpolate = GetPrivateProfileIntW(L"Renewed120", L"Interpolate", 1, ini) != 0;
            Log("interpolation hooks installed (enabled=%d)", int(g_interpolate));
            if (HookCall(SITE_RtShadows, reinterpret_cast<void*>(&HookedRtShadows), reinterpret_cast<void**>(&g_origRtShadows), EXPECT_RtShadows))
                Log("skeletons blended before the ped shadows");
            if (HookCall(SITE_PedsAfterPreRender, reinterpret_cast<void*>(&HookedPedsAfterPreRender),
                         reinterpret_cast<void**>(&g_origPedsAfterPreRender), EXPECT_PedsAfterPreRender))
                Log("skeletons blended before the held props are placed");
            if (HookCall(SITE_BikeHands, reinterpret_cast<void*>(&HookedBikeHands), reinterpret_cast<void**>(&g_origBikeHands), EXPECT_BikeHands))
                Log("cyclist's hands put on the handlebar on every frame");
            if (HookCall(SITE_MenuSystem, reinterpret_cast<void*>(&HookedMenuSystem), reinterpret_cast<void**>(&g_origMenuSystem), EXPECT_MenuSystem))
                Log("shop menus count a press once");
            if (HookCall(SITE_Mirrors, reinterpret_cast<void*>(&HookedMirrors), reinterpret_cast<void**>(&g_origMirrors), EXPECT_Mirrors))
                Log("mirror camera blended");
            g_smoothFog = GetPrivateProfileIntW(L"Renewed120", L"SmoothFog", 1, ini) != 0;
            if (HookCall(SITE_MovingFog, reinterpret_cast<void*>(&HookedMovingFog), reinterpret_cast<void**>(&g_origMovingFog), EXPECT_MovingFog))
                Log("moving fog speed fix installed (enabled=%d)", int(g_smoothFog));
            if (HookCall(SITE_Birds1, reinterpret_cast<void*>(&HookedBirds1), reinterpret_cast<void**>(&g_origBirds1), EXPECT_Birds) &&
                HookCall(SITE_Birds2, reinterpret_cast<void*>(&HookedBirds2), reinterpret_cast<void**>(&g_origBirds2), EXPECT_Birds))
                Log("birds blended");
            if (HookCall(SITE_Glass1, reinterpret_cast<void*>(&HookedGlass1), reinterpret_cast<void**>(&g_origGlass1), EXPECT_Glass) &&
                HookCall(SITE_Glass2, reinterpret_cast<void*>(&HookedGlass2), reinterpret_cast<void**>(&g_origGlass2), EXPECT_Glass))
                Log("broken glass blended");
            if (HookCall(SITE_Cannons1, reinterpret_cast<void*>(&HookedCannons1), reinterpret_cast<void**>(&g_origCannons1), EXPECT_Cannons) &&
                HookCall(SITE_Cannons2, reinterpret_cast<void*>(&HookedCannons2), reinterpret_cast<void**>(&g_origCannons2), EXPECT_Cannons))
                Log("water cannons blended (render patch=%d, rand hook=%d, line hook=%d)", int(PatchCannonRender()), int(HookCannonRand()),
                    int(HookCall(SITE_CannonLine, reinterpret_cast<void*>(&HookedCannonLine), reinterpret_cast<void**>(&g_origCannonLine), EXPECT_CannonLine)));
        } else Log("interpolation hooks FAILED, running without interpolation");
    }
    if (HookCall(SITE_MapMove, reinterpret_cast<void*>(&HookedMapMove), reinterpret_cast<void**>(&g_origMapMove), EXPECT_MapMove) &&
        HookCall(SITE_MenuSlider, reinterpret_cast<void*>(&HookedMenuSlider), reinterpret_cast<void**>(&g_origMenuSlider), EXPECT_MenuSlider))
        Log("map and sliders of the menus at the same speed at any frame rate (keys=%d)",
            int(HookCall(SITE_MenuSliderKeys, reinterpret_cast<void*>(&HookedMenuSlider), reinterpret_cast<void**>(&g_origMenuSliderKeys), EXPECT_MenuSlider)));
    if (g_logicHz > 0 && HookCall(SITE_PreRender, reinterpret_cast<void*>(&HookedPreRender), reinterpret_cast<void**>(&g_origPreRender), EXPECT_PreRender))
        Log("vehicle physics guard installed");
    if (g_logicHz > 0 && HookCall(SITE_WeaponSwitch, reinterpret_cast<void*>(&HookedWeaponSwitch), reinterpret_cast<void**>(&g_origWeaponSwitch), EXPECT_WeaponSwitch))
        Log("every notch of the wheel changes the weapon");
    if (g_logicHz > 0 && HookCall(SITE_MapKeys, reinterpret_cast<void*>(&HookedMapKeys), reinterpret_cast<void**>(&g_origMapKeys), EXPECT_MapKeys))
        Log("keyboard read without delay");
    if (g_logicHz > 0) Log("doors and bonnets moved once per tick: %d of 6", HookDoors(std::make_integer_sequence<int, 6>{}));
    if (g_logicHz > 0 && PatchSandSink()) Log("wheels sink into sand once per tick");
    g_effectTiming = GetPrivateProfileIntW(L"Renewed120", L"EffectTiming", 1, ini) != 0;
    InstallEffectTiming();
    PatchAnimatedTextures();
    // The main loop turns the 30 fps limiter back on during a replay, and while music with beats plays (dance and lowrider
    // contests). Their speed comes from the simulation: not needed.
    if (g_noFrameLimiter && g_logicHz > 0) {
        PatchByte("replay limiter", 0x748D70, 0x01, 0xFF);
        PatchByte("beat limiter", 0x748D7D, 0x84, 0x32);
    }
    // The game waits for the monitor at each picture of a loading screen: one wait or two per file loaded.
    static const uint8_t bar[5] = {0xE9, 0xCC, 0xF7, 0xFF, 0xFF};
    if (g_noFrameLimiter && !g_vsync && PatchCode("loading bar", SITE_LoadingBar, bar, 5, reinterpret_cast<void*>(&HookedLoadingBar), true) &&
        PatchByte("loading screen", 0x745251, 0x04, 0x00)) Log("loading screens: no wait for the monitor");
    if (HookStencilObjects()) Log("shadows of flying car parts: guarded");
    InstallDetails();
    if (g_logicHz > 0 &&
        HookCall(SITE_Restart[0], reinterpret_cast<void*>(&HookedRestart<0>), reinterpret_cast<void**>(&g_origRestart[0]), EXPECT_Restart) &&
        HookCall(SITE_Restart[1], reinterpret_cast<void*>(&HookedRestart<1>), reinterpret_cast<void**>(&g_origRestart[1]), EXPECT_Restart) &&
        HookCall(SITE_Restart[2], reinterpret_cast<void*>(&HookedRestart<2>), reinterpret_cast<void**>(&g_origRestart[2]), EXPECT_Restart))
        Log("everything kept for the blend is forgotten when a save is loaded");
    if (g_logicHz > 0 && PatchCarLightStep()) Log("car light step patch installed");
    g_smoothSun = GetPrivateProfileIntW(L"Renewed120", L"SmoothSun", 1, ini) != 0;
    Log("colours of the time of day kept steady (%d places)", PatchTimeColours());
    if (GetPrivateProfileIntW(L"Renewed120", L"SmoothCarLights", 1, ini) != 0 && PatchCarLightAlwaysMoving()) Log("car light per-frame patch installed");
    if (PatchVehShadowAlwaysMoving()) {
        SetVehShadowPatch(GetPrivateProfileIntW(L"Renewed120", L"SmoothCarShadows", 1, ini) != 0);
        Log("car shadow per-frame patch installed (enabled=%d)", int(g_smoothCarShadows));
    }
    g_camFrame = GetPrivateProfileIntW(L"Renewed120", L"CameraEveryFrame", 1, ini) != 0;
    if (g_logicHz > 0 &&
        HookCall(SITE_CameraProcess, reinterpret_cast<void*>(&HookedCameraProcess), reinterpret_cast<void**>(&g_origCameraProcess), EXPECT_CameraProcess) &&
        HookCall(SITE_UpdateMouse, reinterpret_cast<void*>(&HookedUpdateMouse), reinterpret_cast<void**>(&g_origUpdateMouse), EXPECT_UpdateMouse)) {
        g_camHooks = true;
        Log("camera on every frame installed (enabled=%d)", int(g_camFrame));
        g_camHeadingHooks =
            HookCall(SITE_CamSetHeading[0], reinterpret_cast<void*>(&HookedCamSetHeading<0>), reinterpret_cast<void**>(&g_origCamSetHeading[0]), EXPECT_SetHeading) &&
            HookCall(SITE_CamSetHeading[1], reinterpret_cast<void*>(&HookedCamSetHeading<1>), reinterpret_cast<void**>(&g_origCamSetHeading[1]), EXPECT_SetHeading) &&
            HookCall(SITE_CamSetHeading[2], reinterpret_cast<void*>(&HookedCamSetHeading<2>), reinterpret_cast<void**>(&g_origCamSetHeading[2]), EXPECT_SetHeading);
        if (!g_camHeadingHooks) Log("camera heading hooks failed: the aiming heading is always kept");
        if (HookCall(SITE_ZoomKey[0], reinterpret_cast<void*>(&HookedZoomKey<0>), reinterpret_cast<void**>(&g_origZoomKey[0]), EXPECT_ZoomKey[0]) &&
            HookCall(SITE_ZoomKey[1], reinterpret_cast<void*>(&HookedZoomKey<1>), reinterpret_cast<void**>(&g_origZoomKey[1]), EXPECT_ZoomKey[1]))
            Log("wheel zoom of the sniper and the photo camera kept for its whole tick");
        if (HookCall(SITE_CamMs[0], reinterpret_cast<void*>(&HookedCamMs0), &g_origCamMs[0], EXPECT_Ftol) &&
            HookCall(SITE_CamMs[1], reinterpret_cast<void*>(&HookedCamMs1), &g_origCamMs[1], EXPECT_Ftol))
            Log("camera waits counted on every frame");
        if (!HookCall(SITE_ClimbTarget, reinterpret_cast<void*>(&HookedClimbTarget), reinterpret_cast<void**>(&g_origClimbTarget), EXPECT_ClimbTarget))
            Log("climb camera target hook failed: the camera jumps once when a climb starts");
        if (!PatchCamFollow()) Log("camera follow patch failed: the camera trails slightly behind CJ");
        if (!PatchCamMinStep()) Log("camera turn speed patch failed: the camera comes round behind CJ / the vehicle slowly");
    }
    g_staticFix = GetPrivateProfileIntW(L"Renewed120", L"StaticShadowFix", 1, ini) != 0;
    g_tickLights = GetPrivateProfileIntW(L"Renewed120", L"LightsEveryFrame", 1, ini) != 0;
    Log("lights and shadows of the simulation kept on every frame: %d", int(g_tickLights));
    if (g_logicHz > 0 &&
        HookCall(SITE_UpdStatic1, reinterpret_cast<void*>(&HookedUpdStatic1), reinterpret_cast<void**>(&g_origUpdStatic1), EXPECT_UpdStatic) &&
        HookCall(SITE_UpdStatic2, reinterpret_cast<void*>(&HookedUpdStatic2), reinterpret_cast<void**>(&g_origUpdStatic2), EXPECT_UpdStatic))
        Log("static shadow fix installed (enabled=%d)", int(g_staticFix));
    if (g_logicHz > 0 && HookCall(SITE_Markers, reinterpret_cast<void*>(&HookedMarkers), reinterpret_cast<void**>(&g_origMarkers), EXPECT_Markers))
        Log("3D markers fix installed");
    if (g_origMarkers && HookCall(SITE_PlaceArrows, reinterpret_cast<void*>(&HookedPlaceArrows), reinterpret_cast<void**>(&g_origPlaceArrows), EXPECT_PlaceArrows))
        Log("arrows above people and vehicles follow them on every frame");
    if (g_logicHz > 0 &&
        HookCall(SITE_Ropes1, reinterpret_cast<void*>(&HookedRopes1), reinterpret_cast<void**>(&g_origRopes1), EXPECT_Ropes) &&
        HookCall(SITE_Ropes2, reinterpret_cast<void*>(&HookedRopes2), reinterpret_cast<void**>(&g_origRopes2), EXPECT_Ropes))
        Log("ropes blended");
    g_smoothClock = GetPrivateProfileIntW(L"Renewed120", L"SmoothClock", 1, ini) != 0;
    g_stencilFrame = GetPrivateProfileIntW(L"Renewed120", L"CarStencilEachFrame", 1, ini) != 0;
    if (g_logicHz > 0 &&
        HookCall(SITE_RenderWater1, reinterpret_cast<void*>(&HookedRenderWater<0>), reinterpret_cast<void**>(&g_origRenderWater[0]), EXPECT_RenderWater) &&
        HookCall(SITE_RenderWater2, reinterpret_cast<void*>(&HookedRenderWater<1>), reinterpret_cast<void**>(&g_origRenderWater[1]), EXPECT_RenderWater) &&
        HookCall(SITE_RenderWater3, reinterpret_cast<void*>(&HookedRenderWater<2>), reinterpret_cast<void**>(&g_origRenderWater[2]), EXPECT_RenderWater))
        Log("smooth waves installed (enabled=%d)", int(g_smoothClock));
    if (g_logicHz > 0 && HookCall(SITE_TreeWind, reinterpret_cast<void*>(&HookedTreeWind), reinterpret_cast<void**>(&g_origTreeWind), EXPECT_TreeWind))
        Log("trees bend smoothly in the wind");
    if (g_logicHz > 0 && HookCall(SITE_BulletTraces, reinterpret_cast<void*>(&HookedBulletTraces), reinterpret_cast<void**>(&g_origBulletTraces), EXPECT_BulletTraces))
        Log("bullet trails fade smoothly");
    if (g_logicHz > 0 && HookCall(SITE_PickupFx, reinterpret_cast<void*>(&HookedPickupFx), reinterpret_cast<void**>(&g_origPickupFx), EXPECT_PickupFx))
        Log("smooth pickups installed (enabled=%d)", int(g_smoothClock));
    if (g_logicHz > 0 && HookCall(SITE_PickupFx2, reinterpret_cast<void*>(&HookedPickupFx2), reinterpret_cast<void**>(&g_origPickupFx2), EXPECT_PickupFx2))
        Log("smooth special pickups installed");
    if (g_logicHz > 0 && HookCall(SITE_JetPackDraw, reinterpret_cast<void*>(&HookedJetPackDraw), reinterpret_cast<void**>(&g_origJetPackDraw), EXPECT_JetPackDraw))
        Log("jetpack nozzles sway smoothly");
    if (g_logicHz > 0 && HookCall(SITE_MoneyFx, reinterpret_cast<void*>(&HookedMoneyFx), reinterpret_cast<void**>(&g_origMoneyFx), EXPECT_MoneyFx) &&
        HookCall(SITE_CollectFx, reinterpret_cast<void*>(&HookedCollectFx), reinterpret_cast<void**>(&g_origCollectFx), EXPECT_CollectFx))
        Log("money and collectables spin smoothly");
    g_smoothSparks = GetPrivateProfileIntW(L"Renewed120", L"SmoothSparks", 1, ini) != 0;
    if (g_logicHz > 0 && HookAddParticle()) {
        Log("smooth sparks/dust emission installed (enabled=%d)", int(g_smoothSparks));
        int n = 0;
        for (int i = 0; i < NumSparkSites; ++i)
            n += HookCall(SITES_AddSparks[i], HookedAddSparksFns[i], reinterpret_cast<void**>(&g_origAddSparks[i]), EXPECT_AddSparks) ? 1 : 0;
        Log("spark calls hooked: %d of %d", n, NumSparkSites);
    }
    if (g_logicHz > 0 && PatchSparkStreak()) Log("spark streaks over one drawn frame");
    g_splitFx = GetPrivateProfileIntW(L"Renewed120", L"SmoothFx", 1, ini) != 0;
    if (g_logicHz > 0 &&
        HookCall(SITE_FxUpdate, reinterpret_cast<void*>(&HookedFx), reinterpret_cast<void**>(&g_origFx), EXPECT_FxUpdate) &&
        HookCall(SITE_BreakUpdate, reinterpret_cast<void*>(&HookedBreak), reinterpret_cast<void**>(&g_origBreak), EXPECT_BreakUpdate))
        Log("smooth particles/debris installed (enabled=%d)", int(g_splitFx));
    wcscpy_s(g_iniPath, ini);
    g_devMenu = GetPrivateProfileIntW(L"Renewed120", L"DevMenu", 0, ini) != 0;
    g_devMenuKey = static_cast<int>(GetPrivateProfileIntW(L"Renewed120", L"DevMenuKey", VK_F9, ini));
    if (g_devMenuKey <= 0 || g_devMenuKey > 0xFE) g_devMenuKey = VK_F9;
    if ((g_devMenu || g_logicHz > 0) &&
        HookCall(SITE_Render2d, reinterpret_cast<void*>(&HookedRender2d), reinterpret_cast<void**>(&g_origRender2d), EXPECT_Render2d)) {
        if (g_devMenu) Log("dev menu active (key 0x%02X)", unsigned(g_devMenuKey));
        Log("physics guard put back before the HUD");
    }
    if (g_telemetry) {
        wchar_t csv[MAX_PATH];
        swprintf_s(csv, L"%s.telemetry.csv", path);
        Telemetry::Start(csv);
    }
    g_audioTickRate = GetPrivateProfileIntW(L"Renewed120", L"AudioAtLogicRate", 1, ini) != 0;
    if ((g_telemetry || (g_audioTickRate && g_logicHz > 0)) &&
        HookCall(SITE_Audio, reinterpret_cast<void*>(&HookedAudio), reinterpret_cast<void**>(&g_origAudio), EXPECT_Audio))
        Log("audio service: %s", g_audioTickRate && g_logicHz > 0 ? "logic rate" : "every frame");
    if (g_telemetry) {
        HookCall(SITE_RwBegin, reinterpret_cast<void*>(&HookedRwBegin), reinterpret_cast<void**>(&g_origRwBegin), EXPECT_RwBegin);
    }
    g_disableVigilante = GetPrivateProfileIntW(L"Renewed120", L"DisableFramerateVigilante", 1, ini) != 0;
    if (g_noFrameLimiter && PatchFrameDelay()) Log("the game's 14 ms wait per frame (71 fps at most) removed");
    if (GetPrivateProfileIntW(L"Renewed120", L"DesktopResolution", 1, ini) != 0 &&
        HookCall(SITE_VideoModes, reinterpret_cast<void*>(&HookedVideoModes), reinterpret_cast<void**>(&g_origVideoModes), EXPECT_VideoModes))
        Log("desktop resolution at startup");
    if (GetPrivateProfileIntW(L"Renewed120", L"SteadyStreetLamps", 0, ini) != 0) PatchSteadyLamps();
    g_forceHz = static_cast<int>(GetPrivateProfileIntW(L"Renewed120", L"ForceHz", 0, ini));
    g_windowMode = static_cast<int>(GetPrivateProfileIntW(L"Renewed120", L"WindowMode", 1, ini));
    if (g_windowMode == 1) UseRealPixels();
    Interp::SetVehicleParts(GetPrivateProfileIntW(L"Renewed120", L"VehicleParts", 1, ini) != 0);
    Interp::SetPedSkeleton(GetPrivateProfileIntW(L"Renewed120", L"PedSkeleton", 1, ini) != 0);
    Interp::SetCutsceneSkeleton(GetPrivateProfileIntW(L"Renewed120", L"CutsceneSkeleton", 1, ini) != 0);
    g_streamEveryFrame = GetPrivateProfileIntW(L"Renewed120", L"StreamEveryFrame", 1, ini) != 0;
    g_waterRedo = GetPrivateProfileIntW(L"Renewed120", L"WaterFix", 1, ini) != 0;
    g_freezeVeh = GetPrivateProfileIntW(L"Renewed120", L"VehicleGuard", 1, ini) != 0;
    g_fixedStep = GetPrivateProfileIntW(L"Renewed120", L"FixedStep", 1, ini) != 0;

    HMODULE d3d9 = LoadLibraryW(L"d3d9.dll");
    using CreateFn = void*(WINAPI*)(UINT);
    auto create = d3d9 ? reinterpret_cast<CreateFn>(GetProcAddress(d3d9, "Direct3DCreate9")) : nullptr;
    g_d3d = create ? create(D3D_SDK_VERSION) : nullptr;
    if (!g_d3d) { Log("Direct3DCreate9 failed"); return; }
    if (!PatchVTable(g_d3d, VT_CreateDevice, reinterpret_cast<void*>(&HookedCreateDevice),
                     reinterpret_cast<void**>(&g_origCreateDevice))) { Log("failed to hook CreateDevice"); return; }
    if (!HookCall(SITE_EngineStart, reinterpret_cast<void*>(&HookedEngineStart), reinterpret_cast<void**>(&g_origEngineStart), EXPECT_EngineStart))
        Log("RwEngineStart hook failed: the game's own Direct3D object is not checked before its device is made");
    Log("Renewed120 v1.0.2 ready (RefreshRateFix=%d ForceHz=%d Telemetry=%d)", g_fixRefresh, g_forceHz, g_telemetry);
}

}  // namespace

// Called by Ultimate ASI Loader outside the loader lock.
extern "C" __declspec(dllexport) void InitializeASI() {
    static bool done = false;
    if (done) return;
    done = true;
    Init(g_self);
}

namespace {
// Other loaders (Silent's ASI Loader...) only load the file, and nothing can be started from DllMain itself. The
// game's WinMain begins with SystemParametersInfoA(SPI_SETFOREGROUNDLOCKTIMEOUT): the mod starts there if it has not yet.
using SysParamsFn = BOOL(WINAPI*)(UINT, UINT, PVOID, UINT);
SysParamsFn g_origSysParams = nullptr;
BOOL WINAPI HookedSysParams(UINT action, UINT param, PVOID data, UINT flags) {
    if (action == SPI_SETFOREGROUNDLOCKTIMEOUT) InitializeASI();
    return g_origSysParams(action, param, data, flags);
}
void HookGameStart() {
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const DWORD imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress;
    if (!imports) return;
    for (auto* d = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imports); d->Name; ++d) {
        if (_stricmp(reinterpret_cast<const char*>(base + d->Name), "user32.dll") != 0 || !d->OriginalFirstThunk) continue;
        auto* name = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk);
        auto* slot = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
        for (; name->u1.AddressOfData; ++name, ++slot) {
            if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal) ||
                std::strcmp(reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData)->Name, "SystemParametersInfoA") != 0) continue;
            DWORD old;
            if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) return;
            g_origSysParams = reinterpret_cast<SysParamsFn>(slot->u1.Function);
            slot->u1.Function = reinterpret_cast<DWORD>(&HookedSysParams);
            VirtualProtect(slot, sizeof *slot, old, &old);
            return;
        }
    }
}
}  // namespace

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) { g_self = mod; DisableThreadLibraryCalls(mod); HookGameStart(); }
    return TRUE;
}
