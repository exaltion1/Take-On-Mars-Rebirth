// Read-only Direct3D 9 capture for Take On Mars (x86).
// Patches the shared IDirect3DDevice9 / resource vtables inside the system d3d9.dll
// image of the current process. It records call statistics and creation parameters,
// forwards every call unchanged, and restores the original pointers on Stop.
// The vtable is discovered with a NULLREF device so no hardware device is created.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d9.h>

#include "D3D9StateCache.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#ifndef _M_IX86
#error "TKOMGfxCapture targets the 32-bit Take On Mars process"
#endif

namespace {

constexpr int kVbLockSlot = 120, kIbLockSlot = 121, kTexLockSlot = 122;
constexpr int kTotalSlots = 124;

void* g_original[kTotalSlots]{};
volatile LONG g_active = 0;
volatile LONG g_elide = 0;
tkom::gfx::D3D9StateCache g_state;
volatile LONG g_started = 0;
void** g_device_vtable = nullptr;
bool g_nullref_matches_hal = false;

struct PatchedSlot { void** vtable; int index; void* original; void* hook; };
PatchedSlot g_patched[256]{};
volatile LONG g_patched_count = 0;
CRITICAL_SECTION g_patch_lock;
volatile LONG g_lock_ready = 0;

struct Counters {
    volatile LONG present, reset, begin_scene, end_scene, clear;
    volatile LONG draw, draw_indexed, draw_up, draw_indexed_up;
    volatile LONG draws_fixed_function_vs, draws_shader_vs, draws_no_ps;
    volatile LONG set_transform, set_light, set_material, set_tss, set_render_state, set_sampler_state;
    volatile LONG set_texture, set_vs, set_ps, set_fvf, set_decl, set_stream, set_indices;
    volatile LONG set_render_target, set_depth_stencil, stretch_rect, get_rt_data, update_surface, update_texture;
    volatile LONG create_texture, create_vb, create_ib, create_rt, create_ds, create_offscreen, create_vs, create_ps;
    volatile LONG lock_vb, lock_ib, lock_tex;
    volatile LONG redundant_state, elided_state, set_vs_const_f, set_stream_freq;
};
Counters g_counters{};

volatile LONG g_vs_bound = 0, g_ps_bound = 0;
DWORD g_render_thread = 0;
volatile LONG g_frame_draws = 0;
volatile LONG g_max_frame_draws = 0;
DWORD g_first_present_tick = 0, g_last_report_tick = 0, g_last_present_tick = 0;
volatile LONG g_report_busy = 0;
volatile LONG g_creation_logged = 0;
wchar_t g_report_path[MAX_PATH]{};

struct HistEntry { DWORD key[5]; LONG count; };
struct Hist {
    HistEntry entries[48]{};
    LONG used = 0;
    LONG overflow = 0;
    volatile LONG lock = 0;
    void Add(DWORD a, DWORD b = 0, DWORD c = 0, DWORD d = 0, DWORD e = 0) {
        while (InterlockedCompareExchange(&lock, 1, 0)) YieldProcessor();
        for (LONG i = 0; i < used; ++i) {
            HistEntry& h = entries[i];
            if (h.key[0] == a && h.key[1] == b && h.key[2] == c && h.key[3] == d && h.key[4] == e) {
                ++h.count;
                InterlockedExchange(&lock, 0);
                return;
            }
        }
        if (used < 48) {
            entries[used++] = {{a, b, c, d, e}, 1};
        } else {
            ++overflow;
        }
        InterlockedExchange(&lock, 0);
    }
};
Hist g_h_texture, g_h_vb, g_h_ib, g_h_rt, g_h_ds, g_h_offscreen, g_h_lock, g_h_vs_tokens, g_h_ps_tokens, g_h_rt_switch;

DWORD g_threads[8]{};
volatile LONG g_thread_count = 0;
void NoteThread() {
    const DWORD id = GetCurrentThreadId();
    LONG count = g_thread_count;
    for (LONG i = 0; i < count && i < 8; ++i) if (g_threads[i] == id) return;
    if (count < 8) {
        const LONG slot = InterlockedIncrement(&g_thread_count) - 1;
        if (slot < 8) g_threads[slot] = id;
    }
}

struct Snapshot {
    bool valid = false;
    D3DDEVICE_CREATION_PARAMETERS creation{};
    D3DCAPS9 caps{};
    D3DPRESENT_PARAMETERS present{};
    D3DDISPLAYMODE display{};
    D3DSURFACE_DESC backbuffer{};
    D3DSURFACE_DESC render_target{};
    D3DSURFACE_DESC depth{};
    bool has_depth = false;
    D3DPRESENT_PARAMETERS last_reset{};
    bool has_reset = false;
    wchar_t window_title[128]{};
    RECT window_rect{};
    LONG window_style = 0;
};
Snapshot g_snapshot;

#define INC(field) InterlockedIncrement(&g_counters.field)

void TouchState() {
    if (g_active) g_state.NoteThread(GetCurrentThreadId());
}

bool Redundant(bool match) {
    if (!g_active || !match) return false;
    INC(redundant_state);
    if (g_elide && g_state.CanElide()) {
        INC(elided_state);
        return true;
    }
    return false;
}
#define ORIG(slot, type) reinterpret_cast<type>(g_original[slot])
#define STDCALL __stdcall

void CaptureCreation(IDirect3DDevice9* device) {
    if (InterlockedCompareExchange(&g_creation_logged, 1, 0)) return;
    Snapshot snap{};
    device->GetCreationParameters(&snap.creation);
    device->GetDeviceCaps(&snap.caps);
    device->GetDisplayMode(0, &snap.display);
    IDirect3DSwapChain9* chain = nullptr;
    if (SUCCEEDED(device->GetSwapChain(0, &chain)) && chain) {
        chain->GetPresentParameters(&snap.present);
        chain->Release();
    }
    IDirect3DSurface9* surface = nullptr;
    if (SUCCEEDED(device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &surface)) && surface) {
        surface->GetDesc(&snap.backbuffer);
        surface->Release();
    }
    surface = nullptr;
    if (SUCCEEDED(device->GetRenderTarget(0, &surface)) && surface) {
        surface->GetDesc(&snap.render_target);
        surface->Release();
    }
    surface = nullptr;
    if (SUCCEEDED(device->GetDepthStencilSurface(&surface)) && surface) {
        surface->GetDesc(&snap.depth);
        snap.has_depth = true;
        surface->Release();
    }
    HWND window = snap.creation.hFocusWindow ? snap.creation.hFocusWindow : snap.present.hDeviceWindow;
    if (window) {
        GetWindowTextW(window, snap.window_title, 128);
        GetWindowRect(window, &snap.window_rect);
        snap.window_style = static_cast<LONG>(GetWindowLongW(window, GWL_STYLE));
    }
    snap.valid = true;
    g_snapshot = snap;
}

const char* FormatName(unsigned f) {
    switch (f) {
    case D3DFMT_UNKNOWN: return "UNKNOWN"; case D3DFMT_R8G8B8: return "R8G8B8";
    case D3DFMT_A8R8G8B8: return "A8R8G8B8"; case D3DFMT_X8R8G8B8: return "X8R8G8B8";
    case D3DFMT_R5G6B5: return "R5G6B5"; case D3DFMT_A2R10G10B10: return "A2R10G10B10";
    case D3DFMT_A16B16G16R16F: return "A16B16G16R16F"; case D3DFMT_A32B32G32R32F: return "A32B32G32R32F";
    case D3DFMT_R32F: return "R32F"; case D3DFMT_G16R16F: return "G16R16F"; case D3DFMT_R16F: return "R16F";
    case D3DFMT_A8: return "A8"; case D3DFMT_L8: return "L8"; case D3DFMT_A8L8: return "A8L8";
    case D3DFMT_D16: return "D16"; case D3DFMT_D24S8: return "D24S8"; case D3DFMT_D24X8: return "D24X8";
    case D3DFMT_D32: return "D32"; case D3DFMT_D16_LOCKABLE: return "D16_LOCKABLE";
    case D3DFMT_INDEX16: return "INDEX16"; case D3DFMT_INDEX32: return "INDEX32";
    case D3DFMT_DXT1: return "DXT1"; case D3DFMT_DXT3: return "DXT3"; case D3DFMT_DXT5: return "DXT5";
    case D3DFMT_A16B16G16R16: return "A16B16G16R16"; case D3DFMT_G16R16: return "G16R16";
    case D3DFMT_V8U8: return "V8U8"; case D3DFMT_Q8W8V8U8: return "Q8W8V8U8";
    case 0x34324644: return "FOURCC_DF24"; case 0x5A544E49: return "FOURCC_INTZ";
    default: return "?";
    }
}

void PrintPresent(FILE* f, const char* label, const D3DPRESENT_PARAMETERS& p) {
    fprintf(f, "%s: backbuffer %ux%u fmt=%s(%u) count=%u msaa=%u/%lu swap=%u windowed=%d autodepth=%d depthfmt=%s interval=0x%08lX flags=0x%08lX refresh=%u hwnd=%p\n",
        label, p.BackBufferWidth, p.BackBufferHeight, FormatName(p.BackBufferFormat), p.BackBufferFormat,
        p.BackBufferCount, p.MultiSampleType, p.MultiSampleQuality, p.SwapEffect, p.Windowed,
        p.EnableAutoDepthStencil, FormatName(p.AutoDepthStencilFormat), p.PresentationInterval, p.Flags,
        p.FullScreen_RefreshRateInHz, static_cast<void*>(p.hDeviceWindow));
}

void PrintHist(FILE* f, const char* title, const Hist& h, const char* columns) {
    fprintf(f, "\n[%s] (%s)\n", title, columns);
    for (LONG i = 0; i < h.used; ++i)
        fprintf(f, "  %u, %u, %u, %u, %u  x%ld\n", h.entries[i].key[0], h.entries[i].key[1],
            h.entries[i].key[2], h.entries[i].key[3], h.entries[i].key[4], h.entries[i].count);
    if (h.overflow) fprintf(f, "  (+%ld events outside the first 48 distinct keys)\n", h.overflow);
}

void WriteReport(bool final_report) {
    if (!g_report_path[0]) return;
    if (InterlockedCompareExchange(&g_report_busy, 1, 0)) return;
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_report_path, L"w") != 0 || !f) { InterlockedExchange(&g_report_busy, 0); return; }
    const Counters& c = g_counters;
    fprintf(f, "TKOM Direct3D 9 capture (%s)\n", final_report ? "final" : "periodic");
    fprintf(f, "device vtable=%p, game render thread=%lu, distinct calling threads=%ld\n",
        static_cast<void*>(g_device_vtable), g_render_thread, g_thread_count);
    if (g_snapshot.valid) {
        const Snapshot& s = g_snapshot;
        fprintf(f, "\n[device]\n");
        fprintf(f, "adapter=%u devtype=%u focus=%p behavior=0x%08lX (MULTITHREADED=%d PUREDEVICE=%d HW_VP=%d SW_VP=%d MIXED_VP=%d FPU_PRESERVE=%d)\n",
            s.creation.AdapterOrdinal, s.creation.DeviceType, static_cast<void*>(s.creation.hFocusWindow),
            s.creation.BehaviorFlags,
            (s.creation.BehaviorFlags & D3DCREATE_MULTITHREADED) != 0, (s.creation.BehaviorFlags & D3DCREATE_PUREDEVICE) != 0,
            (s.creation.BehaviorFlags & D3DCREATE_HARDWARE_VERTEXPROCESSING) != 0,
            (s.creation.BehaviorFlags & D3DCREATE_SOFTWARE_VERTEXPROCESSING) != 0,
            (s.creation.BehaviorFlags & D3DCREATE_MIXED_VERTEXPROCESSING) != 0,
            (s.creation.BehaviorFlags & D3DCREATE_FPU_PRESERVE) != 0);
        PrintPresent(f, "present", s.present);
        if (s.has_reset) PrintPresent(f, "last Reset", s.last_reset);
        fprintf(f, "display mode %ux%u @%uHz fmt=%s\n", s.display.Width, s.display.Height, s.display.RefreshRate, FormatName(s.display.Format));
        fprintf(f, "backbuffer surface %ux%u fmt=%s usage=0x%lX\n", s.backbuffer.Width, s.backbuffer.Height, FormatName(s.backbuffer.Format), s.backbuffer.Usage);
        fprintf(f, "current RT0 at first Present %ux%u fmt=%s\n", s.render_target.Width, s.render_target.Height, FormatName(s.render_target.Format));
        if (s.has_depth) fprintf(f, "depth-stencil %ux%u fmt=%s\n", s.depth.Width, s.depth.Height, FormatName(s.depth.Format));
        fprintf(f, "window \"%ls\" rect=(%ld,%ld,%ld,%ld) style=0x%08lX\n", s.window_title,
            s.window_rect.left, s.window_rect.top, s.window_rect.right, s.window_rect.bottom, s.window_style);
        fprintf(f, "\n[caps]\nVertexShaderVersion=0x%08lX PixelShaderVersion=0x%08lX MaxVertexShaderConst=%lu MaxTexture=%lux%lu NumSimultaneousRTs=%lu MaxStreams=%lu\n",
            s.caps.VertexShaderVersion, s.caps.PixelShaderVersion, s.caps.MaxVertexShaderConst,
            s.caps.MaxTextureWidth, s.caps.MaxTextureHeight, s.caps.NumSimultaneousRTs, s.caps.MaxStreams);
        fprintf(f, "Caps2=0x%08lX DevCaps=0x%08lX PrimitiveMiscCaps=0x%08lX\n", s.caps.Caps2, s.caps.DevCaps, s.caps.PrimitiveMiscCaps);
    } else {
        fprintf(f, "\n[device] no Present observed yet; the game may not use the patched vtable (or is not rendering)\n");
    }
    const DWORD elapsed = g_first_present_tick ? (g_last_present_tick - g_first_present_tick) : 0;
    fprintf(f, "\n[frames]\npresents=%ld resets=%ld elapsed_ms=%lu avg_fps=%.2f max_draws_in_frame=%ld\n",
        c.present, c.reset, elapsed, elapsed ? c.present * 1000.0 / elapsed : 0.0, g_max_frame_draws);
    const LONG total_draws = c.draw + c.draw_indexed + c.draw_up + c.draw_indexed_up;
    fprintf(f, "draw=%ld drawIndexed=%ld drawUP=%ld drawIndexedUP=%ld total=%ld (avg/frame=%.1f) scenes=%ld/%ld clear=%ld\n",
        c.draw, c.draw_indexed, c.draw_up, c.draw_indexed_up, total_draws,
        c.present ? static_cast<double>(total_draws) / c.present : 0.0, c.begin_scene, c.end_scene, c.clear);
    fprintf(f, "\n[pipeline]\ndraws_with_fixed_function_VS=%ld draws_with_shader_VS=%ld draws_without_PS=%ld\n",
        c.draws_fixed_function_vs, c.draws_shader_vs, c.draws_no_ps);
    fprintf(f, "fixed-function calls: SetTransform=%ld SetLight=%ld SetMaterial=%ld SetTextureStageState=%ld\n",
        c.set_transform, c.set_light, c.set_material, c.set_tss);
    fprintf(f, "state calls: SetRenderState=%ld SetSamplerState=%ld SetTexture=%ld SetVertexShader=%ld SetPixelShader=%ld SetFVF=%ld SetVertexDeclaration=%ld SetStreamSource=%ld SetIndices=%ld\n",
        c.set_render_state, c.set_sampler_state, c.set_texture, c.set_vs, c.set_ps, c.set_fvf, c.set_decl, c.set_stream, c.set_indices);
    fprintf(f, "redundant identical state/constants/streams=%ld elided=%ld elide_enabled=%ld SetVertexShaderConstantF=%ld SetStreamSourceFreq=%ld\n",
        c.redundant_state, c.elided_state, g_elide, c.set_vs_const_f, c.set_stream_freq);
    fprintf(f, "\n[d3d9on12 weak points]\nStretchRect=%ld GetRenderTargetData=%ld UpdateSurface=%ld UpdateTexture=%ld SetRenderTarget=%ld SetDepthStencilSurface=%ld\n",
        c.stretch_rect, c.get_rt_data, c.update_surface, c.update_texture, c.set_render_target, c.set_depth_stencil);
    fprintf(f, "resource creation: textures=%ld VB=%ld IB=%ld RT=%ld DS=%ld offscreen=%ld VS=%ld PS=%ld; Lock calls VB=%ld IB=%ld texture=%ld\n",
        c.create_texture, c.create_vb, c.create_ib, c.create_rt, c.create_ds, c.create_offscreen, c.create_vs, c.create_ps,
        c.lock_vb, c.lock_ib, c.lock_tex);
    PrintHist(f, "textures", g_h_texture, "width, height, levels, usage, format*1000+pool");
    PrintHist(f, "vertex buffers", g_h_vb, "length, usage, fvf, pool");
    PrintHist(f, "index buffers", g_h_ib, "length, usage, format, pool");
    PrintHist(f, "render targets", g_h_rt, "width, height, format, msaa, lockable");
    PrintHist(f, "depth surfaces", g_h_ds, "width, height, format, msaa");
    PrintHist(f, "offscreen surfaces", g_h_offscreen, "width, height, format, pool");
    PrintHist(f, "locks", g_h_lock, "kind(0=VB,1=IB,2=tex), flags, level/offset, size");
    PrintHist(f, "vertex shader version tokens", g_h_vs_tokens, "first DWORD of bytecode");
    PrintHist(f, "pixel shader version tokens", g_h_ps_tokens, "first DWORD of bytecode");
    PrintHist(f, "render target switches", g_h_rt_switch, "index, set(1)/null(0)");
    fclose(f);
    InterlockedExchange(&g_report_busy, 0);
}

// ---- device hooks -------------------------------------------------------------

void NoteDraw() {
    InterlockedIncrement(&g_frame_draws);
    if (g_vs_bound) INC(draws_shader_vs); else INC(draws_fixed_function_vs);
    if (!g_ps_bound) INC(draws_no_ps);
    NoteThread();
}

void PatchResourceVtable(void* object, int lock_index, int slot);

HRESULT STDCALL HookPresent(IDirect3DDevice9* d, const RECT* a, const RECT* b, HWND w, const RGNDATA* r) {
    if (g_active) {
        INC(present);
        const DWORD now = GetTickCount();
        if (!g_first_present_tick) g_first_present_tick = now;
        g_last_present_tick = now;
        g_render_thread = GetCurrentThreadId();
        NoteThread();
        const LONG frame = InterlockedExchange(&g_frame_draws, 0);
        if (frame > g_max_frame_draws) g_max_frame_draws = frame;
        CaptureCreation(d);
        if (now - g_last_report_tick > 5000) {
            g_last_report_tick = now;
            WriteReport(false);
        }
    }
    return ORIG(17, decltype(&HookPresent))(d, a, b, w, r);
}

HRESULT STDCALL HookReset(IDirect3DDevice9* d, D3DPRESENT_PARAMETERS* p) {
    if (g_active) {
        INC(reset);
        if (p) { g_snapshot.last_reset = *p; g_snapshot.has_reset = true; }
    }
    g_state.Invalidate();
    return ORIG(16, decltype(&HookReset))(d, p);
}

HRESULT STDCALL HookBeginScene(IDirect3DDevice9* d) {
    if (g_active) { INC(begin_scene); NoteThread(); }
    return ORIG(41, decltype(&HookBeginScene))(d);
}
HRESULT STDCALL HookEndScene(IDirect3DDevice9* d) {
    if (g_active) INC(end_scene);
    return ORIG(42, decltype(&HookEndScene))(d);
}
HRESULT STDCALL HookClear(IDirect3DDevice9* d, DWORD n, const D3DRECT* r, DWORD f, D3DCOLOR c, float z, DWORD s) {
    if (g_active) INC(clear);
    return ORIG(43, decltype(&HookClear))(d, n, r, f, c, z, s);
}
HRESULT STDCALL HookCreateTexture(IDirect3DDevice9* d, UINT w, UINT h, UINT lv, DWORD u, D3DFORMAT fmt, D3DPOOL p,
    IDirect3DTexture9** out, HANDLE* sh) {
    const HRESULT hr = ORIG(23, decltype(&HookCreateTexture))(d, w, h, lv, u, fmt, p, out, sh);
    if (g_active) {
        INC(create_texture);
        g_h_texture.Add(w, h, lv, u, fmt * 1000u + p);
        if (SUCCEEDED(hr) && out && *out) PatchResourceVtable(*out, 19, kTexLockSlot);
    }
    return hr;
}
HRESULT STDCALL HookCreateVertexBuffer(IDirect3DDevice9* d, UINT len, DWORD u, DWORD fvf, D3DPOOL p,
    IDirect3DVertexBuffer9** out, HANDLE* sh) {
    const HRESULT hr = ORIG(26, decltype(&HookCreateVertexBuffer))(d, len, u, fvf, p, out, sh);
    if (g_active) {
        INC(create_vb);
        g_h_vb.Add(len, u, fvf, p);
        if (SUCCEEDED(hr) && out && *out) PatchResourceVtable(*out, 11, kVbLockSlot);
    }
    return hr;
}
HRESULT STDCALL HookCreateIndexBuffer(IDirect3DDevice9* d, UINT len, DWORD u, D3DFORMAT fmt, D3DPOOL p,
    IDirect3DIndexBuffer9** out, HANDLE* sh) {
    const HRESULT hr = ORIG(27, decltype(&HookCreateIndexBuffer))(d, len, u, fmt, p, out, sh);
    if (g_active) {
        INC(create_ib);
        g_h_ib.Add(len, u, fmt, p);
        if (SUCCEEDED(hr) && out && *out) PatchResourceVtable(*out, 11, kIbLockSlot);
    }
    return hr;
}
HRESULT STDCALL HookCreateRenderTarget(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms,
    DWORD q, BOOL lockable, IDirect3DSurface9** out, HANDLE* sh) {
    if (g_active) { INC(create_rt); g_h_rt.Add(w, h, fmt, ms, lockable); }
    return ORIG(28, decltype(&HookCreateRenderTarget))(d, w, h, fmt, ms, q, lockable, out, sh);
}
HRESULT STDCALL HookCreateDepthStencilSurface(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms,
    DWORD q, BOOL discard, IDirect3DSurface9** out, HANDLE* sh) {
    if (g_active) { INC(create_ds); g_h_ds.Add(w, h, fmt, ms); }
    return ORIG(29, decltype(&HookCreateDepthStencilSurface))(d, w, h, fmt, ms, q, discard, out, sh);
}
HRESULT STDCALL HookCreateOffscreen(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT fmt, D3DPOOL p,
    IDirect3DSurface9** out, HANDLE* sh) {
    if (g_active) { INC(create_offscreen); g_h_offscreen.Add(w, h, fmt, p); }
    return ORIG(36, decltype(&HookCreateOffscreen))(d, w, h, fmt, p, out, sh);
}
HRESULT STDCALL HookUpdateSurface(IDirect3DDevice9* d, IDirect3DSurface9* a, const RECT* b, IDirect3DSurface9* c, const POINT* e) {
    if (g_active) INC(update_surface);
    return ORIG(30, decltype(&HookUpdateSurface))(d, a, b, c, e);
}
HRESULT STDCALL HookUpdateTexture(IDirect3DDevice9* d, IDirect3DBaseTexture9* a, IDirect3DBaseTexture9* b) {
    if (g_active) INC(update_texture);
    return ORIG(31, decltype(&HookUpdateTexture))(d, a, b);
}
HRESULT STDCALL HookGetRenderTargetData(IDirect3DDevice9* d, IDirect3DSurface9* a, IDirect3DSurface9* b) {
    if (g_active) INC(get_rt_data);
    return ORIG(32, decltype(&HookGetRenderTargetData))(d, a, b);
}
HRESULT STDCALL HookStretchRect(IDirect3DDevice9* d, IDirect3DSurface9* a, const RECT* b, IDirect3DSurface9* c,
    const RECT* e, D3DTEXTUREFILTERTYPE f) {
    if (g_active) INC(stretch_rect);
    return ORIG(34, decltype(&HookStretchRect))(d, a, b, c, e, f);
}
HRESULT STDCALL HookSetRenderTarget(IDirect3DDevice9* d, DWORD i, IDirect3DSurface9* s) {
    if (g_active) { INC(set_render_target); g_h_rt_switch.Add(i, s ? 1 : 0); }
    return ORIG(37, decltype(&HookSetRenderTarget))(d, i, s);
}
HRESULT STDCALL HookSetDepthStencil(IDirect3DDevice9* d, IDirect3DSurface9* s) {
    if (g_active) INC(set_depth_stencil);
    return ORIG(39, decltype(&HookSetDepthStencil))(d, s);
}
HRESULT STDCALL HookSetTransform(IDirect3DDevice9* d, D3DTRANSFORMSTATETYPE t, const D3DMATRIX* m) {
    if (g_active) INC(set_transform);
    return ORIG(44, decltype(&HookSetTransform))(d, t, m);
}
HRESULT STDCALL HookSetMaterial(IDirect3DDevice9* d, const D3DMATERIAL9* m) {
    if (g_active) INC(set_material);
    return ORIG(49, decltype(&HookSetMaterial))(d, m);
}
HRESULT STDCALL HookSetLight(IDirect3DDevice9* d, DWORD i, const D3DLIGHT9* l) {
    if (g_active) INC(set_light);
    return ORIG(51, decltype(&HookSetLight))(d, i, l);
}
HRESULT STDCALL HookSetRenderState(IDirect3DDevice9* d, D3DRENDERSTATETYPE s, DWORD v) {
    TouchState();
    if (g_active) INC(set_render_state);
    if (Redundant(g_state.ObserveRenderState(s, v))) return D3D_OK;
    return ORIG(57, decltype(&HookSetRenderState))(d, s, v);
}
HRESULT STDCALL HookSetTexture(IDirect3DDevice9* d, DWORD s, IDirect3DBaseTexture9* t) {
    TouchState();
    if (g_active) INC(set_texture);
    if (Redundant(g_state.ObserveTexture(s, t))) return D3D_OK;
    return ORIG(65, decltype(&HookSetTexture))(d, s, t);
}
HRESULT STDCALL HookSetTSS(IDirect3DDevice9* d, DWORD s, D3DTEXTURESTAGESTATETYPE t, DWORD v) {
    if (g_active) INC(set_tss);
    return ORIG(67, decltype(&HookSetTSS))(d, s, t, v);
}
HRESULT STDCALL HookSetSamplerState(IDirect3DDevice9* d, DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) {
    TouchState();
    if (g_active) INC(set_sampler_state);
    if (Redundant(g_state.ObserveSampler(s, t, v))) return D3D_OK;
    return ORIG(69, decltype(&HookSetSamplerState))(d, s, t, v);
}
HRESULT STDCALL HookDrawPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT a, UINT b) {
    if (g_active) { INC(draw); NoteDraw(); }
    return ORIG(81, decltype(&HookDrawPrimitive))(d, t, a, b);
}
HRESULT STDCALL HookDrawIndexedPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, INT a, UINT b, UINT c, UINT e, UINT f) {
    if (g_active) { INC(draw_indexed); NoteDraw(); }
    return ORIG(82, decltype(&HookDrawIndexedPrimitive))(d, t, a, b, c, e, f);
}
HRESULT STDCALL HookDrawPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT a, const void* b, UINT c) {
    if (g_active) { INC(draw_up); NoteDraw(); }
    return ORIG(83, decltype(&HookDrawPrimitiveUP))(d, t, a, b, c);
}
HRESULT STDCALL HookDrawIndexedPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE t, UINT a, UINT b, UINT c, const void* e,
    D3DFORMAT f, const void* g, UINT h) {
    if (g_active) { INC(draw_indexed_up); NoteDraw(); }
    return ORIG(84, decltype(&HookDrawIndexedPrimitiveUP))(d, t, a, b, c, e, f, g, h);
}
HRESULT STDCALL HookSetVertexDeclaration(IDirect3DDevice9* d, IDirect3DVertexDeclaration9* v) {
    if (g_active) INC(set_decl);
    return ORIG(87, decltype(&HookSetVertexDeclaration))(d, v);
}
HRESULT STDCALL HookSetFVF(IDirect3DDevice9* d, DWORD f) {
    if (g_active) INC(set_fvf);
    return ORIG(89, decltype(&HookSetFVF))(d, f);
}
HRESULT STDCALL HookCreateVertexShader(IDirect3DDevice9* d, const DWORD* fn, IDirect3DVertexShader9** out) {
    if (g_active) { INC(create_vs); if (fn) g_h_vs_tokens.Add(fn[0]); }
    return ORIG(91, decltype(&HookCreateVertexShader))(d, fn, out);
}
HRESULT STDCALL HookSetVertexShader(IDirect3DDevice9* d, IDirect3DVertexShader9* s) {
    TouchState();
    if (g_active) { INC(set_vs); InterlockedExchange(&g_vs_bound, s ? 1 : 0); }
    if (Redundant(g_state.ObserveShader(false, s))) return D3D_OK;
    return ORIG(92, decltype(&HookSetVertexShader))(d, s);
}
HRESULT STDCALL HookSetVertexShaderConstantF(IDirect3DDevice9* d, UINT start, const float* data, UINT count) {
    TouchState();
    if (g_active) INC(set_vs_const_f);
    if (Redundant(g_state.ObserveFloats(false, start, data, count))) return D3D_OK;
    return ORIG(94, decltype(&HookSetVertexShaderConstantF))(d, start, data, count);
}
HRESULT STDCALL HookSetStreamSourceFreq(IDirect3DDevice9* d, UINT stream, UINT setting) {
    TouchState();
    if (g_active) INC(set_stream_freq);
    if (Redundant(g_state.ObserveFreq(stream, setting))) return D3D_OK;
    return ORIG(102, decltype(&HookSetStreamSourceFreq))(d, stream, setting);
}
HRESULT STDCALL HookBeginStateBlock(IDirect3DDevice9* d) {
    g_state.BeginStateBlock();
    return ORIG(60, decltype(&HookBeginStateBlock))(d);
}
HRESULT STDCALL HookSetStreamSource(IDirect3DDevice9* d, UINT n, IDirect3DVertexBuffer9* b, UINT o, UINT s) {
    TouchState();
    if (g_active) INC(set_stream);
    if (Redundant(g_state.ObserveStream(n, b, o, s))) return D3D_OK;
    return ORIG(100, decltype(&HookSetStreamSource))(d, n, b, o, s);
}
HRESULT STDCALL HookSetIndices(IDirect3DDevice9* d, IDirect3DIndexBuffer9* b) {
    if (g_active) INC(set_indices);
    return ORIG(104, decltype(&HookSetIndices))(d, b);
}
HRESULT STDCALL HookCreatePixelShader(IDirect3DDevice9* d, const DWORD* fn, IDirect3DPixelShader9** out) {
    if (g_active) { INC(create_ps); if (fn) g_h_ps_tokens.Add(fn[0]); }
    return ORIG(106, decltype(&HookCreatePixelShader))(d, fn, out);
}
HRESULT STDCALL HookSetPixelShader(IDirect3DDevice9* d, IDirect3DPixelShader9* s) {
    if (g_active) { INC(set_ps); InterlockedExchange(&g_ps_bound, s ? 1 : 0); }
    return ORIG(107, decltype(&HookSetPixelShader))(d, s);
}

// ---- resource Lock hooks -------------------------------------------------------

HRESULT STDCALL HookVbLock(IDirect3DVertexBuffer9* o, UINT off, UINT size, void** data, DWORD flags) {
    if (g_active) { INC(lock_vb); g_h_lock.Add(0, flags, off, size); }
    return ORIG(kVbLockSlot, decltype(&HookVbLock))(o, off, size, data, flags);
}
HRESULT STDCALL HookIbLock(IDirect3DIndexBuffer9* o, UINT off, UINT size, void** data, DWORD flags) {
    if (g_active) { INC(lock_ib); g_h_lock.Add(1, flags, off, size); }
    return ORIG(kIbLockSlot, decltype(&HookIbLock))(o, off, size, data, flags);
}
HRESULT STDCALL HookTexLockRect(IDirect3DTexture9* o, UINT level, D3DLOCKED_RECT* r, const RECT* rect, DWORD flags) {
    if (g_active) { INC(lock_tex); g_h_lock.Add(2, flags, level, rect ? 1 : 0); }
    return ORIG(kTexLockSlot, decltype(&HookTexLockRect))(o, level, r, rect, flags);
}

struct HookEntry { int index; void* hook; };
#define H(index, fn) {index, reinterpret_cast<void*>(&fn)}
const HookEntry kDeviceHooks[] = {
    H(16, HookReset), H(17, HookPresent), H(23, HookCreateTexture), H(26, HookCreateVertexBuffer),
    H(27, HookCreateIndexBuffer), H(28, HookCreateRenderTarget), H(29, HookCreateDepthStencilSurface),
    H(30, HookUpdateSurface), H(31, HookUpdateTexture), H(32, HookGetRenderTargetData), H(34, HookStretchRect),
    H(36, HookCreateOffscreen), H(37, HookSetRenderTarget), H(39, HookSetDepthStencil), H(41, HookBeginScene),
    H(42, HookEndScene), H(43, HookClear), H(44, HookSetTransform), H(49, HookSetMaterial), H(51, HookSetLight),
    H(57, HookSetRenderState), H(60, HookBeginStateBlock), H(65, HookSetTexture), H(67, HookSetTSS), H(69, HookSetSamplerState),
    H(81, HookDrawPrimitive), H(82, HookDrawIndexedPrimitive), H(83, HookDrawPrimitiveUP),
    H(84, HookDrawIndexedPrimitiveUP), H(87, HookSetVertexDeclaration), H(89, HookSetFVF),
    H(91, HookCreateVertexShader), H(92, HookSetVertexShader), H(94, HookSetVertexShaderConstantF),
    H(100, HookSetStreamSource), H(102, HookSetStreamSourceFreq),
    H(104, HookSetIndices), H(106, HookCreatePixelShader), H(107, HookSetPixelShader),
};

bool InsideModule(const void* address, const wchar_t* module_name) {
    HMODULE module = GetModuleHandleW(module_name);
    if (!module) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(reinterpret_cast<const uint8_t*>(module) + dos->e_lfanew);
    const uintptr_t base = reinterpret_cast<uintptr_t>(module);
    const uintptr_t value = reinterpret_cast<uintptr_t>(address);
    return value >= base && value < base + nt->OptionalHeader.SizeOfImage;
}

bool WriteVtableEntry(void** vtable, int index, void* value) {
    DWORD old = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_READWRITE, &old)) return false;
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&vtable[index]), value);
    DWORD ignored = 0;
    VirtualProtect(&vtable[index], sizeof(void*), old, &ignored);
    return vtable[index] == value;
}

bool PatchSlot(void** vtable, int index, int original_slot, void* hook) {
    if (!vtable) return false;
    if (IsBadReadPtr(&vtable[index], sizeof(void*))) return false;
    void* current = vtable[index];
    if (current == hook) return true;
    if (!current) return false;
    EnterCriticalSection(&g_patch_lock);
    if (g_patched_count >= 256) { LeaveCriticalSection(&g_patch_lock); return false; }
    if (!g_original[original_slot]) g_original[original_slot] = current;
    else if (g_original[original_slot] != current) { LeaveCriticalSection(&g_patch_lock); return false; }
    const bool ok = WriteVtableEntry(vtable, index, hook);
    if (ok) {
        g_patched[g_patched_count] = {vtable, index, current, hook};
        ++g_patched_count;
    }
    LeaveCriticalSection(&g_patch_lock);
    return ok;
}

void PatchResourceVtable(void* object, int lock_index, int slot) {
    if (!g_lock_ready) return;
    void** vtable = *reinterpret_cast<void***>(object);
    void* hook = slot == kVbLockSlot ? reinterpret_cast<void*>(&HookVbLock)
        : slot == kIbLockSlot ? reinterpret_cast<void*>(&HookIbLock)
        : reinterpret_cast<void*>(&HookTexLockRect);
    PatchSlot(vtable, lock_index, slot, hook);
}

void RestoreAll() {
    EnterCriticalSection(&g_patch_lock);
    for (LONG i = g_patched_count; i-- > 0;) {
        PatchedSlot& p = g_patched[i];
        if (p.vtable[p.index] == p.hook) WriteVtableEntry(p.vtable, p.index, p.original);
    }
    LeaveCriticalSection(&g_patch_lock);
}

// Creates a NULLREF device on a hidden window only to obtain reference slot values;
// the device vtable is a per-device heap copy, so it is kept alive until Stop and
// excluded from patching. The game's own vtable copies are found by signature.
IDirect3D9* g_probe_d3d = nullptr;
IDirect3DDevice9* g_probe_device = nullptr;
HWND g_probe_window = nullptr;
void* g_reference[124]{};
void** g_game_vtables[8]{};
void* g_game_objects[8]{};
LONG g_game_vtable_count = 0;

void ReleaseProbe() {
    if (g_probe_device) { g_probe_device->Release(); g_probe_device = nullptr; }
    if (g_probe_d3d) { g_probe_d3d->Release(); g_probe_d3d = nullptr; }
    if (g_probe_window) { DestroyWindow(g_probe_window); g_probe_window = nullptr; }
}

bool DiscoverReference() {
    HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
    if (!d3d9) d3d9 = LoadLibraryW(L"d3d9.dll");
    if (!d3d9) return false;
    using CreateFn = IDirect3D9* (WINAPI*)(UINT);
    auto create = reinterpret_cast<CreateFn>(GetProcAddress(d3d9, "Direct3DCreate9"));
    if (!create) return false;
    g_probe_d3d = create(D3D_SDK_VERSION);
    if (!g_probe_d3d) return false;
    g_probe_window = CreateWindowExW(0, L"STATIC", L"TKOMGfxProbe", WS_POPUP, 0, 0, 8, 8, nullptr, nullptr, nullptr, nullptr);
    if (!g_probe_window) { ReleaseProbe(); return false; }
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    pp.hDeviceWindow = g_probe_window;
    if (FAILED(g_probe_d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_NULLREF, g_probe_window,
            D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &g_probe_device)) || !g_probe_device) {
        ReleaseProbe();
        return false;
    }
    void** vtable = *reinterpret_cast<void***>(g_probe_device);
    memcpy(g_reference, vtable, sizeof(g_reference));
    g_device_vtable = vtable;
    return true;
}

bool MatchesReference(const void* const* candidate) {
    int equal = 0;
    for (int i = 0; i < 124; ++i) if (candidate[i] == g_reference[i]) ++equal;
    return equal >= 115 && candidate[17] == g_reference[17] && candidate[81] == g_reference[81];
}

bool ScannableRegion(const MEMORY_BASIC_INFORMATION& mbi) {
    return mbi.State == MEM_COMMIT && mbi.Type == MEM_PRIVATE && mbi.Protect == PAGE_READWRITE;
}

// Pass 1 finds vtable copies, pass 2 requires a live object that points at each copy.
void ScanForGameVtables() {
    g_game_vtable_count = 0;
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uint8_t* address = static_cast<const uint8_t*>(si.lpMinimumApplicationAddress);
    const uint8_t* limit = static_cast<const uint8_t*>(si.lpMaximumApplicationAddress);
    const void* const ref17 = g_reference[17];
    MEMORY_BASIC_INFORMATION mbi{};
    for (; address < limit && VirtualQuery(address, &mbi, sizeof(mbi)); address = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize) {
        if (!ScannableRegion(mbi) || mbi.RegionSize < 124 * sizeof(void*)) continue;
        const auto* begin = static_cast<const void* const*>(mbi.BaseAddress);
        const size_t count = mbi.RegionSize / sizeof(void*);
        __try {
            for (size_t i = 0; i + 124 <= count; ++i) {
                if (begin[i + 17] != ref17) continue;
                if (&begin[i] == g_device_vtable || !MatchesReference(&begin[i])) continue;
                if (g_game_vtable_count < 8) g_game_vtables[g_game_vtable_count++] = const_cast<void**>(&begin[i]);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    // Pass 2: keep only vtables that are referenced by an object (first dword).
    LONG kept = 0;
    for (LONG v = 0; v < g_game_vtable_count; ++v) {
        void* found = nullptr;
        address = static_cast<const uint8_t*>(si.lpMinimumApplicationAddress);
        for (; !found && address < limit && VirtualQuery(address, &mbi, sizeof(mbi)); address = static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize) {
            if (!ScannableRegion(mbi)) continue;
            const auto* begin = static_cast<void* const*>(mbi.BaseAddress);
            const size_t count = mbi.RegionSize / sizeof(void*);
            __try {
                for (size_t i = 0; i < count; ++i)
                    if (begin[i] == g_game_vtables[v] && static_cast<const void*>(&begin[i]) != static_cast<const void*>(g_game_vtables)) { found = const_cast<void**>(&begin[i]); break; }
            } __except (EXCEPTION_EXECUTE_HANDLER) {}
        }
        if (found) { g_game_vtables[kept] = g_game_vtables[v]; g_game_objects[kept] = found; ++kept; }
    }
    g_game_vtable_count = kept;
}


volatile LONG g_lock_initialized = 0;

} // namespace

#pragma comment(linker, "/EXPORT:TKOMGfx_Start=_TKOMGfx_Start@4")
#pragma comment(linker, "/EXPORT:TKOMGfx_Report=_TKOMGfx_Report@4")
#pragma comment(linker, "/EXPORT:TKOMGfx_Stop=_TKOMGfx_Stop@4")
#pragma comment(linker, "/EXPORT:TKOMGfx_SelfTest=_TKOMGfx_SelfTest@4")

extern "C" {

__declspec(dllexport) DWORD WINAPI TKOMGfx_Start(LPVOID) {
    if (InterlockedCompareExchange(&g_started, 1, 0)) return 2;
    if (!InterlockedCompareExchange(&g_lock_initialized, 1, 0)) InitializeCriticalSection(&g_patch_lock);
    GetTempPathW(MAX_PATH, g_report_path);
    wcscat_s(g_report_path, L"TKOMGfx-capture.log");
    if (!DiscoverReference()) { InterlockedExchange(&g_started, 0); return 3; }
    ScanForGameVtables();
    if (g_game_vtable_count == 0) { ReleaseProbe(); InterlockedExchange(&g_started, 0); return 5; }
    wchar_t elide[8]{};
    g_elide = GetEnvironmentVariableW(L"TKOM_GFX_ELIDE", elide, 8) && elide[0] == L'1';
    g_state.Invalidate();
    memset(&g_counters, 0, sizeof(g_counters));
    g_creation_logged = 0;
    g_snapshot = Snapshot{};
    g_first_present_tick = g_last_present_tick = g_last_report_tick = 0;
    InterlockedExchange(&g_lock_ready, 1);
    InterlockedExchange(&g_active, 1);
    DWORD failures = 0;
    for (LONG v = 0; v < g_game_vtable_count; ++v)
        for (const HookEntry& hook : kDeviceHooks)
            if (!PatchSlot(g_game_vtables[v], hook.index, hook.index, hook.hook)) ++failures;
    if (failures) {
        InterlockedExchange(&g_active, 0);
        RestoreAll();
        ReleaseProbe();
        InterlockedExchange(&g_started, 0);
        return 4;
    }
    return 0;
}

__declspec(dllexport) DWORD WINAPI TKOMGfx_Report(LPVOID) {
    WriteReport(false);
    return g_started ? static_cast<DWORD>(g_active ? 1 : 0) : 9;
}

__declspec(dllexport) DWORD WINAPI TKOMGfx_Stop(LPVOID) {
    if (!g_started) return 0;
    InterlockedExchange(&g_active, 0);
    RestoreAll();
    ReleaseProbe();
    WriteReport(true);
    InterlockedExchange(&g_patched_count, 0);
    InterlockedExchange(&g_started, 0);
    return 0;
}

// Offline self-test on a hidden HAL device; never call this inside the game.
__declspec(dllexport) DWORD WINAPI TKOMGfx_SelfTest(LPVOID) {
    if (tkom::gfx::SelfCheckStateCache() != 0) return 90;
    HMODULE d3d9 = LoadLibraryW(L"d3d9.dll");
    if (!d3d9) return 100;
    using CreateFn = IDirect3D9* (WINAPI*)(UINT);
    auto create = reinterpret_cast<CreateFn>(GetProcAddress(d3d9, "Direct3DCreate9"));
    IDirect3D9* d3d = create ? create(D3D_SDK_VERSION) : nullptr;
    if (!d3d) return 101;
    HWND window = CreateWindowExW(0, L"STATIC", L"TKOMGfxTest", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, nullptr, nullptr);
    D3DPRESENT_PARAMETERS pp{};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_UNKNOWN;
    pp.hDeviceWindow = window;
    IDirect3DDevice9* device = nullptr;
    HRESULT hr = d3d->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window,
        D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &device);
    if (FAILED(hr) || !device) { d3d->Release(); return 102; }
    void** hal_vtable = *reinterpret_cast<void***>(device);
    void* original_present = hal_vtable[17];
    void* original_draw = hal_vtable[81];
    DWORD result = 0;

    const DWORD started = TKOMGfx_Start(nullptr);
    if (started != 0) { result = 110 + started; goto done; }
    g_nullref_matches_hal = (g_game_vtable_count == 1 && g_game_vtables[0] == hal_vtable);
    if (!g_nullref_matches_hal) { result = 120; TKOMGfx_Stop(nullptr); goto done; }

    {
        IDirect3DVertexBuffer9* vb = nullptr;
        IDirect3DIndexBuffer9* ib = nullptr;
        IDirect3DTexture9* tex = nullptr;
        if (FAILED(device->CreateVertexBuffer(64, D3DUSAGE_WRITEONLY | D3DUSAGE_DYNAMIC, D3DFVF_XYZ, D3DPOOL_DEFAULT, &vb, nullptr)) ||
            FAILED(device->CreateIndexBuffer(64, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, nullptr)) ||
            FAILED(device->CreateTexture(16, 16, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr))) {
            result = 130; TKOMGfx_Stop(nullptr); goto done;
        }
        void* data = nullptr;
        vb->Lock(0, 0, &data, D3DLOCK_DISCARD); vb->Unlock();
        ib->Lock(0, 0, &data, 0); ib->Unlock();
        D3DLOCKED_RECT rect{};
        tex->LockRect(0, &rect, nullptr, 0); tex->UnlockRect(0);
        device->SetStreamSource(0, vb, 0, 12);
        device->SetIndices(ib);
        device->SetFVF(D3DFVF_XYZ);
        device->SetTexture(0, tex);
        device->SetRenderState(D3DRS_LIGHTING, FALSE);
        device->BeginScene();
        device->Clear(0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
        device->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 0);
        device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, 3, 0, 0);
        device->EndScene();
        device->Present(nullptr, nullptr, nullptr, nullptr);
        vb->Release(); ib->Release(); tex->Release();
    }
    {
        const Counters& c = g_counters;
        if (c.present != 1 || c.begin_scene != 1 || c.end_scene != 1 || c.clear != 1 || c.draw != 1 ||
            c.draw_indexed != 1 || c.set_stream != 1 || c.set_indices != 1 || c.set_fvf != 1 || c.set_texture != 1 ||
            c.set_render_state != 1 || c.create_vb != 1 || c.create_ib != 1 || c.create_texture != 1 ||
            c.lock_vb != 1 || c.lock_ib != 1 || c.lock_tex != 1 || c.draws_fixed_function_vs != 2) {
            result = 140;
            TKOMGfx_Stop(nullptr);
            goto done;
        }
        if (!g_snapshot.valid || g_snapshot.backbuffer.Width == 0) {
            result = 141;
            TKOMGfx_Stop(nullptr);
            goto done;
        }
    }
    TKOMGfx_Stop(nullptr);
    if (hal_vtable[17] != original_present || hal_vtable[81] != original_draw) { result = 150; goto done; }
    {
        // After Stop the calls must keep working untouched and uncounted.
        const LONG before = g_counters.present;
        if (FAILED(device->Present(nullptr, nullptr, nullptr, nullptr)) || g_counters.present != before) result = 152;
    }
done:
    device->Release();
    d3d->Release();
    if (window) DestroyWindow(window);
    return result;
}

}
