// ============================================================
// shadow.cpp — Screen-Space Contact Shadows for D3D8/D3D9 games
// Build: cl /LD /O2 /MT /EHsc /D_WIN32_WINNT=0x0600 shadow.cpp
// Host:  Ultimate ASI Loader (x86) + d3d8to9 (若游戏为 D3D8)
// ============================================================
#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <cstring>

#ifndef D3DFMT_INTZ
#define D3DFMT_INTZ ((D3DFORMAT)MAKEFOURCC('I','N','T','Z'))
#endif
#ifndef D3DCOLORWRITEENABLE_RGBA
#define D3DCOLORWRITEENABLE_RGBA (D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE | D3DCOLORWRITEENABLE_ALPHA)
#endif

static const float kShadowStrength = 0.55f;

struct Vertex { float x, y, z, u, v; };

typedef HRESULT (WINAPI *CreateDevice_t)(
    IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD,
    D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);
typedef HRESULT (WINAPI *EndScene_t)(IDirect3DDevice9*);
typedef IDirect3D9* (WINAPI *Direct3DCreate9_t)(UINT);
typedef HRESULT (WINAPI *D3DCompile_t)(
    LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*,
    LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);

static CreateDevice_t    orig_CreateDevice = nullptr;
static EndScene_t        orig_EndScene     = nullptr;
static Direct3DCreate9_t orig_D3DCreate9   = nullptr;

static IDirect3DDevice9*            g_dev         = nullptr;
static IDirect3DTexture9*           g_rtColor     = nullptr;
static IDirect3DTexture9*           g_rtDepth     = nullptr;
static IDirect3DSurface9*           g_rtColorSurf = nullptr;
static IDirect3DSurface9*           g_rtDepthSurf = nullptr;
static IDirect3DPixelShader9*       g_psShadow    = nullptr;
static IDirect3DVertexDeclaration9* g_vd          = nullptr;
static IDirect3DVertexBuffer9*      g_vb          = nullptr;
static UINT g_w = 0, g_h = 0;
static bool g_shadowReady = false;
static bool g_depthIsINTZ  = false;
static bool g_initFailed   = false;

// ---------------- 极简 inline detour ----------------
struct Detour {
    void* target = nullptr;
    void* hook   = nullptr;
    unsigned char* tramp = nullptr;
    bool installed = false;
};

static bool IsSafePrologue(const unsigned char* p, int n) {
    for (int i = 0; i < n; ++i) {
        unsigned char b = p[i];
        if (b == 0xE8 || b == 0xE9 || b == 0xEB) return false;
        if (b == 0x0F && i + 1 < n && (p[i + 1] & 0xF0) == 0x80) return false;
        if (b >= 0x70 && b <= 0x7F) return false;
    }
    return true;
}

static bool InstallDetour(void* target, void* hook, Detour& d) {
    if (d.installed) return true;
    auto* tg = (unsigned char*)target;
    if (!IsSafePrologue(tg, 5)) return false;

    d.tramp = (unsigned char*)VirtualAlloc(nullptr, 64,
        MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!d.tramp) return false;

    memcpy(d.tramp, tg, 5);
    d.tramp[5] = 0xE9;
    *(DWORD*)(d.tramp + 6) = (DWORD)(tg + 5) - (DWORD)(d.tramp + 10);

    DWORD prot;
    if (!VirtualProtect(tg, 5, PAGE_EXECUTE_READWRITE, &prot)) return false;
    tg[0] = 0xE9;
    *(DWORD*)(tg + 1) = (DWORD)hook - (DWORD)(tg + 5);
    VirtualProtect(tg, 5, prot, &prot);

    d.target = target; d.hook = hook; d.installed = true;
    return true;
}

static Detour g_detour;

// ---------------- Pixel Shader ----------------
static const char* kPS =
"sampler2D sColor : register(s0);\n"
"sampler2D sDepth : register(s1);\n"
"float4 gParams;\n"
"float4 main(float2 uv : TEXCOORD0) : COLOR0 {\n"
"    float4 c = tex2D(sColor, uv);\n"
"    float  d = tex2D(sDepth, uv).r;\n"
"    if (d >= 0.9999) return c;\n"
"    float occ = 0.0;\n"
"    for (int i = 1; i <= 24; ++i) {\n"
"        float2 suv = uv + gParams.xy * float(i) * 4.0;\n"
"        float  sd  = tex2D(sDepth, suv).r;\n"
"        float  diff = d - sd;\n"
"        if (diff > 0.0005 && diff < 0.05) occ += 1.0;\n"
"    }\n"
"    float shadow = saturate(1.0 - occ / 24.0 * gParams.z);\n"
"    return c * shadow;\n"
"}\n";

// ---------------- Helpers ----------------
static void PatchVTable(void** vt, int idx, void* fn, void** orig) {
    DWORD prot;
    if (!VirtualProtect(&vt[idx], sizeof(void*), PAGE_EXECUTE_READWRITE, &prot)) return;
    if (orig) *orig = vt[idx];
    vt[idx] = fn;
    VirtualProtect(&vt[idx], sizeof(void*), prot, &prot);
}

static IDirect3DPixelShader9* CompilePS(IDirect3DDevice9* dev, const char* src) {
    static D3DCompile_t pCompile = nullptr;
    if (!pCompile) {
        const char* dlls[] = { "d3dcompiler_47.dll", "d3dcompiler_46.dll", "d3dcompiler_43.dll" };
        for (auto d : dlls) {
            HMODULE h = LoadLibraryA(d);
            if (h) {
                pCompile = (D3DCompile_t)GetProcAddress(h, "D3DCompile");
                if (pCompile) break;
            }
        }
        if (!pCompile) return nullptr;
    }
    ID3DBlob* blob = nullptr; ID3DBlob* err = nullptr;
    HRESULT hr = pCompile(src, strlen(src), "shadow", nullptr, nullptr,
        "main", "ps_3_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &blob, &err);
    if (FAILED(hr)) {
        if (err) { OutputDebugStringA((const char*)err->GetBufferPointer()); err->Release(); }
        if (blob) blob->Release();
        return nullptr;
    }
    IDirect3DPixelShader9* ps = nullptr;
    dev->CreatePixelShader((const DWORD*)blob->GetBufferPointer(), &ps);
    blob->Release();
    if (err) err->Release();
    return ps;
}

static void EnsureResources(IDirect3DDevice9* dev, UINT w, UINT h) {
    if (g_initFailed) return;
    if (g_rtColorSurf) { g_rtColorSurf->Release(); g_rtColorSurf = nullptr; }
    if (g_rtColor)     { g_rtColor->Release();     g_rtColor     = nullptr; }
    if (g_rtDepthSurf) { g_rtDepthSurf->Release(); g_rtDepthSurf = nullptr; }
    if (g_rtDepth)     { g_rtDepth->Release();     g_rtDepth     = nullptr; }

    g_w = w; g_h = h; g_shadowReady = false;

    if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
        D3DPOOL_DEFAULT, &g_rtColor, nullptr))) { g_initFailed = true; return; }
    g_rtColor->GetSurfaceLevel(0, &g_rtColorSurf);

    if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_DEPTHSTENCIL, D3DFMT_INTZ,
        D3DPOOL_DEFAULT, &g_rtDepth, nullptr))) { g_initFailed = true; return; }
    g_rtDepth->GetSurfaceLevel(0, &g_rtDepthSurf);

    if (!g_vb) {
        if (FAILED(dev->CreateVertexBuffer(sizeof(Vertex)*4, 0, 0, D3DPOOL_MANAGED, &g_vb, nullptr)))
            { g_initFailed = true; return; }
        Vertex* v = nullptr;
        g_vb->Lock(0, 0, (void**)&v, 0);
        v[0] = { -1, -1, 0, 0, 1 };
        v[1] = { -1,  1, 0, 0, 0 };
        v[2] = {  1, -1, 0, 1, 1 };
        v[3] = {  1,  1, 0, 1, 0 };
        g_vb->Unlock();
    }

    if (!g_vd) {
        D3DVERTEXELEMENT9 elems[] = {
            { 0, 0,  D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
            { 0, 12, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },
            D3DDECL_END()
        };
        if (FAILED(dev->CreateVertexDeclaration(elems, &g_vd))) { g_initFailed = true; return; }
    }

    if (!g_psShadow) {
        g_psShadow = CompilePS(dev, kPS);
        if (!g_psShadow) { g_initFailed = true; return; }
    }

    IDirect3DSurface9* ds = nullptr;
    if (SUCCEEDED(dev->GetDepthStencilSurface(&ds)) && ds) {
        D3DSURFACE_DESC dsd;
        ds->GetDesc(&dsd);
        g_depthIsINTZ = (dsd.Format == D3DFMT_INTZ);
        ds->Release();
    }
    g_shadowReady = true;
}

static void RenderShadow(IDirect3DDevice9* dev) {
    if (!dev || !g_shadowReady || !g_depthIsINTZ) return;

    IDirect3DSurface9* backbuffer = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backbuffer))) return;

    D3DSURFACE_DESC desc;
    backbuffer->GetDesc(&desc);
    if (desc.Width != g_w || desc.Height != g_h) {
        g_initFailed = false;
        EnsureResources(dev, desc.Width, desc.Height);
        if (!g_shadowReady) { backbuffer->Release(); return; }
    }

    dev->StretchRect(backbuffer, nullptr, g_rtColorSurf, nullptr, D3DTEXF_NONE);

    IDirect3DSurface9* ds = nullptr;
    if (SUCCEEDED(dev->GetDepthStencilSurface(&ds)) && ds) {
        dev->StretchRect(ds, nullptr, g_rtDepthSurf, nullptr, D3DTEXF_NONE);
        ds->Release();
    }

    DWORD oldCW, oldZ, oldZW, oldA, oldS, oldC;
    dev->GetRenderState(D3DRS_COLORWRITEENABLE, &oldCW);
    dev->GetRenderState(D3DRS_ZENABLE,          &oldZ);
    dev->GetRenderState(D3DRS_ZWRITEENABLE,     &oldZW);
    dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &oldA);
    dev->GetRenderState(D3DRS_SCISSORTESTENABLE,&oldS);
    dev->GetRenderState(D3DRS_CULLMODE,         &oldC);

    dev->SetRenderTarget(0, backbuffer);
    dev->SetRenderState(D3DRS_ZENABLE,           FALSE);
    dev->SetRenderState(D3DRS_ZWRITEENABLE,      FALSE);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE,  FALSE);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetRenderState(D3DRS_CULLMODE,          D3DCULL_NONE);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE,  D3DCOLORWRITEENABLE_RGBA);

    dev->SetPixelShader(g_psShadow);
    dev->SetTexture(0, g_rtColor);
    dev->SetTexture(1, g_rtDepth);

    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU,  D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV,  D3DTADDRESS_CLAMP);
    dev->SetSamplerState(1, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(1, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(1, D3DSAMP_ADDRESSU,  D3DTADDRESS_CLAMP);
    dev->SetSamplerState(1, D3DSAMP_ADDRESSV,  D3DTADDRESS_CLAMP);

    float params[4] = { 1.0f / g_w, 1.0f / g_h, kShadowStrength, 0.0f };
    dev->SetPixelShaderConstantF(0, params, 1);

    dev->SetStreamSource(0, g_vb, 0, sizeof(Vertex));
    dev->SetVertexDeclaration(g_vd);
    dev->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);

    dev->SetPixelShader(nullptr);
    dev->SetTexture(0, nullptr);
    dev->SetTexture(1, nullptr);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, oldCW);
    dev->SetRenderState(D3DRS_ZENABLE,          oldZ);
    dev->SetRenderState(D3DRS_ZWRITEENABLE,     oldZW);
    dev->SetRenderState(D3DRS_ALPHABLENDENABLE, oldA);
    dev->SetRenderState(D3DRS_SCISSORTESTENABLE,oldS);
    dev->SetRenderState(D3DRS_CULLMODE,         oldC);

    backbuffer->Release();
}

// ---------------- Hooks ----------------
static HRESULT WINAPI Hook_EndScene(IDirect3DDevice9* dev) {
    if (dev && dev == g_dev) RenderShadow(dev);
    return orig_EndScene(dev);
}

static void InstallDeviceHook(IDirect3DDevice9* dev) {
    static bool done = false;
    if (done || !dev) return;
    done = true;
    g_dev = dev;
    void** vt = *(void***)dev;
    PatchVTable(vt, 42, (void*)Hook_EndScene, (void**)&orig_EndScene);
    OutputDebugStringA("[shadow.asi] EndScene hooked\n");
}

static HRESULT WINAPI Hook_CreateDevice(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE devType,
    HWND hwnd, DWORD flags, D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** ppDev) {
    HRESULT hr = orig_CreateDevice(d3d, adapter, devType, hwnd, flags, pp, ppDev);
    if (SUCCEEDED(hr) && ppDev && *ppDev) InstallDeviceHook(*ppDev);
    return hr;
}

static IDirect3D9* WINAPI Hook_D3DCreate9(UINT sdk) {
    IDirect3D9* d3d = ((Direct3DCreate9_t)g_detour.tramp)(sdk);
    if (d3d) {
        void** vt = *(void***)d3d;
        PatchVTable(vt, 16, (void*)Hook_CreateDevice, (void**)&orig_CreateDevice);
        OutputDebugStringA("[shadow.asi] Direct3DCreate9 hooked\n");
    }
    return d3d;
}

// ---------------- Entry ----------------
static DWORD WINAPI InitThread(LPVOID) {
    for (int i = 0; i < 1200; ++i) {
        HMODULE h = GetModuleHandleA("d3d9.dll");
        if (h) {
            void* fn = (void*)GetProcAddress(h, "Direct3DCreate9");
            if (fn && InstallDetour(fn, (void*)Hook_D3DCreate9, g_detour)) {
                OutputDebugStringA("[shadow.asi] detour installed\n");
            } else {
                OutputDebugStringA("[shadow.asi] detour FAILED (unsafe prologue?)\n");
            }
            return 0;
        }
        Sleep(50);
    }
    OutputDebugStringA("[shadow.asi] d3d9.dll not loaded after 60s\n");
    return 0;
}

extern "C" __declspec(dllexport) void InitializeASI() {
    HANDLE h = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
    if (h) CloseHandle(h);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(hModule);
    return TRUE;
}
