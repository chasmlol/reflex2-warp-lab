// Warp Lab: a tiny first-person aim trainer for trying NVIDIA Reflex 2 Frame Warp (Latewarp).
//
// The scene is rendered into off-screen targets (colour + device depth), optionally at a capped
// rate and with an artificial "pipeline latency" (the scene uses a camera from N ms ago). Every
// presented frame the newest mouse camera is sampled and, when Frame Warp is on, the last rendered
// scene frame is warped to that camera by nvngx_latewarp.dll before it is shown.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <timeapi.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_impl_dx12.h"
#include "imgui_impl_win32.h"
#include "latewarp.h"

using Microsoft::WRL::ComPtr;
using namespace DirectX;

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

// ---------------------------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------------------------
static FILE* g_log = nullptr;
void logf(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (g_log) {
        fprintf(g_log, "%s\n", buf);
        fflush(g_log);
    }
    OutputDebugStringA(buf);
    OutputDebugStringA("\n");
}
#define CHECK_HR(expr)                                                         \
    do {                                                                       \
        HRESULT hr__ = (expr);                                                 \
        if (FAILED(hr__)) {                                                    \
            logf("FATAL %s -> 0x%08X (line %d)", #expr, (unsigned)hr__, __LINE__); \
            MessageBoxA(nullptr, #expr, "Warp Lab: D3D12 call failed", MB_ICONERROR); \
            ExitProcess(2);                                                    \
        }                                                                      \
    } while (0)

static double nowSeconds() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return double(c.QuadPart) / double(freq.QuadPart);
}

// ---------------------------------------------------------------------------------------------
// Camera
// ---------------------------------------------------------------------------------------------
struct Cam {
    XMFLOAT3 pos{0.0f, 1.7f, -2.0f};
    float yaw = 0.0f, pitch = 0.0f;
};
static XMVECTOR camForward(const Cam& c) {
    return XMVectorSet(sinf(c.yaw) * cosf(c.pitch), sinf(c.pitch), cosf(c.yaw) * cosf(c.pitch), 0.0f);
}
static XMMATRIX camView(const Cam& c) { return XMMatrixLookToLH(XMLoadFloat3(&c.pos), camForward(c), XMVectorSet(0, 1, 0, 0)); }

// ---------------------------------------------------------------------------------------------
// Scene description: axis-aligned boxes
// ---------------------------------------------------------------------------------------------
struct Inst {
    float center[3]; float pad;
    float size[3];   float kind;   // kind 0 = world (patterned), 1 = weapon, 2 = target
    float color[4];
};
static const UINT kMaxInst = 512;

struct Target {
    XMFLOAT3 pos; float size; float hitFlash;
    // Where it was before the last hit: delayed scene frames keep drawing it there until the hit "arrives".
    XMFLOAT3 oldPos{}; float oldSize = 0.0f; double changeTime = -1.0;
};
struct Impact { XMFLOAT3 pos; double time; };

struct Vertex { float p[3]; float n[3]; };

static uint32_t g_rng = 0x1234567u;
static float frand() { g_rng = g_rng * 1664525u + 1013904223u; return float((g_rng >> 8) & 0xFFFFFF) / float(0x1000000); }
static float frange(float a, float b) { return a + (b - a) * frand(); }

// ---------------------------------------------------------------------------------------------
// D3D12 state
// ---------------------------------------------------------------------------------------------
struct Tex {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
};

struct CBData {
    XMFLOAT4X4 viewProj;
    XMFLOAT3 camPos; float mask;
    XMFLOAT3 lightDir; float time;
};

static const DXGI_FORMAT kColorFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
static const UINT kFrames = 2;
enum RtvSlot { RTV_BB0 = 0, RTV_BB1, RTV_COLOR, RTV_DEPTHLIN, RTV_MASK, RTV_MOTION, RTV_UI, RTV_POS, RTV_COUNT };
enum SrvSlot { SRV_IMGUI = 0, SRV_COMP = 2, SRV_COUNT = 8 };  // SRV_COMP..+3: position output, scene colour, depth, mask

struct App {
    HWND hwnd = nullptr;
    UINT width = 1600, height = 900;
    bool tearing = false, pendingResize = false, running = true, focused = true;

    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<IDXGISwapChain3> swap;
    ComPtr<ID3D12CommandAllocator> alloc[kFrames];
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE fenceEvent = nullptr;
    UINT64 fenceValue = 0, frameFence[kFrames] = {};
    UINT64 frameCounter = 0;

    ComPtr<ID3D12DescriptorHeap> rtvHeap, dsvHeap, srvHeap;
    UINT rtvStride = 0;
    Tex backbuffer[2];
    Tex sceneColor, sceneDepthLin, sceneMask, motion, uiZero, warpOut, depthBuffer;
    Tex posIn, posOut;              // hole view: an image whose colour encodes each pixel's own position, and its warp
    ComPtr<ID3D12RootSignature> compRootSig;
    ComPtr<ID3D12PipelineState> compPso, posPso;
    ComPtr<ID3D12Resource> compBuf[kFrames];
    float* compMap[kFrames] = {};

    ComPtr<ID3D12RootSignature> rootSig;
    ComPtr<ID3D12PipelineState> pso;
    ComPtr<ID3D12Resource> cubeVB;
    D3D12_VERTEX_BUFFER_VIEW cubeVBV{};
    ComPtr<ID3D12Resource> instBuf[kFrames], cbBuf[kFrames], matBuf[kFrames];
    Inst* instMap[kFrames] = {};
    uint8_t* cbMap[kFrames] = {};
    float* matMap[kFrames] = {};    // Latewarp.MatrixBuffer contents: 32 floats, read by the GPU when the warp executes

    Latewarp warp;
    std::wstring exeDir;

    // Scene
    std::vector<Inst> world;
    std::vector<Target> targets;
    int score = 0, shots = 0;

    // Input / camera
    Cam cam;
    bool captured = false;
    long rawDx = 0, rawDy = 0;
    bool fire = false;
    bool m1Down = false;
    double m1PressTime = -10.0;     // when the last left click arrived
    std::deque<double> shotTimes;   // the gun animation plays from these, at the scene's (delayed) time
    std::deque<Impact> impacts;
    std::deque<double> clickQueue;  // clicks waiting for the next game (scene) frame to pick them up
    bool gameLikeClicks = true;     // a click only registers when the next scene frame samples input, as in a real game
    double pendingClickTime = -1.0; // when the click behind pendingShotTime arrived
    double pendingShotTime = -1.0;  // a shot whose animation has not been presented yet
    float lastShotDelayMs = -1.0f;  // click -> first presented frame that shows the gun firing
    double nextSmokeShot = 0.0;
    float sensitivity = 0.0022f;
    std::deque<std::pair<double, Cam>> history;

    // Settings
    bool warpOn = true;
    bool warpPosition = true;       // also warp for camera translation (otherwise rotation only)
    bool useMask = true, showWeapon = true;
    bool vsync = false;
    int sceneFpsCap = 30;           // 0 = every presented frame
    int presentFpsCap = 480;        // 0 = uncapped
    float latencyMs = 0.0f;         // artificial render pipeline latency
    float fovDeg = 90.0f;
    bool frozen = false;            // stop rendering scene frames; the warp keeps reprojecting the last one
    float viewFovExtra = 0.0f;      // widen only the warp's target camera, so the warped frame sits inside the screen
    bool markHoles = false;         // show pixels the runtime could not warp as black instead of its fallback
    bool autoMarked = false, demoViewPrev = false;
    float smokeYaw = 0.35f;         // scripted camera: yaw sweep amplitude in radians
    bool useMatrixBuffer = true;    // feed the camera through Latewarp.MatrixBuffer, rewritten just before submit
    bool passBackbuffer = false;    // self-test only: also hand the runtime Latewarp.Backbuffer
    bool smoke = false;             // unattended run with a scripted camera
    double smokeStart = 0.0;

    // Last rendered scene frame
    XMFLOAT4X4 renderedView{}, renderedProj{};
    XMFLOAT4X4 targetProj{};        // projection the warp targets (differs from renderedProj when zoomed out)
    Cam renderedCam;
    double renderedInputTime = 0.0; // the moment of input the last scene frame depicts
    bool haveSceneFrame = false;
    double nextSceneTime = 0.0;

    // Stats
    double presentFps = 0.0, sceneFps = 0.0, lastPresentTime = 0.0, lastSceneTime = 0.0;
    float hitMarker = 0.0f;
    float sceneLatencyMs = 0.0f, aimLatencyMs = 0.0f;  // input -> frame handed to the GPU, smoothed
    // What the on-screen readout shows: counted over one-second windows so the numbers hold still.
    double statWindowStart = 0.0;
    int statScene = 0, statPresent = 0;
    float dispSceneFps = 0.0f, dispPresentFps = 0.0f, dispAimMs = 0.0f, dispSceneMs = 0.0f;
    ImFont* bigFont = nullptr;
};
static App g;

static D3D12_CPU_DESCRIPTOR_HANDLE rtv(UINT slot) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = g.rtvHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += SIZE_T(slot) * g.rtvStride;
    return h;
}

static void transition(ID3D12GraphicsCommandList* l, Tex& t, D3D12_RESOURCE_STATES s) {
    if (t.state == s) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = t.res.Get();
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = t.state;
    b.Transition.StateAfter = s;
    l->ResourceBarrier(1, &b);
    t.state = s;
}

static void waitFence(UINT64 v) {
    if (g.fence->GetCompletedValue() < v) {
        g.fence->SetEventOnCompletion(v, g.fenceEvent);
        WaitForSingleObject(g.fenceEvent, INFINITE);
    }
}
static void waitIdle() {
    g.queue->Signal(g.fence.Get(), ++g.fenceValue);
    waitFence(g.fenceValue);
}
static void submit() {
    CHECK_HR(g.list->Close());
    ID3D12CommandList* lists[] = {g.list.Get()};
    g.queue->ExecuteCommandLists(1, lists);
}

static Tex makeTex(DXGI_FORMAT fmt, UINT w, UINT h, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES init, const float* clear, const wchar_t* name) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.Format = fmt; d.SampleDesc.Count = 1; d.Flags = flags;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = fmt;
    if (clear) {
        if (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) cv.DepthStencil.Depth = clear[0];
        else memcpy(cv.Color, clear, sizeof(float) * 4);
    }
    Tex t;
    CHECK_HR(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, init, clear ? &cv : nullptr, IID_PPV_ARGS(&t.res)));
    t.res->SetName(name);
    t.state = init;
    return t;
}

static ComPtr<ID3D12Resource> makeUpload(UINT64 size, void** mapped) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size; d.Height = 1; d.DepthOrArraySize = 1; d.MipLevels = 1;
    d.SampleDesc.Count = 1; d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> r;
    CHECK_HR(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&r)));
    if (mapped) CHECK_HR(r->Map(0, nullptr, mapped));
    return r;
}

static const float kSky[4] = {0.05f, 0.07f, 0.11f, 1.0f};
static const float kOne[4] = {1, 1, 1, 1};
static const float kZero[4] = {0, 0, 0, 0};

static void createTargets() {
    for (UINT i = 0; i < 2; ++i) {
        CHECK_HR(g.swap->GetBuffer(i, IID_PPV_ARGS(&g.backbuffer[i].res)));
        g.backbuffer[i].state = D3D12_RESOURCE_STATE_PRESENT;
        g.device->CreateRenderTargetView(g.backbuffer[i].res.Get(), nullptr, rtv(RTV_BB0 + i));
    }
    const auto RT = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const auto SR = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    g.sceneColor = makeTex(kColorFmt, g.width, g.height, RT, SR, kSky, L"sceneColor");
    g.sceneDepthLin = makeTex(DXGI_FORMAT_R32_FLOAT, g.width, g.height, RT, SR, kOne, L"sceneDepth");
    g.sceneMask = makeTex(DXGI_FORMAT_R8_UNORM, g.width, g.height, RT, SR, kZero, L"noWarpMask");
    g.motion = makeTex(DXGI_FORMAT_R16G16_FLOAT, g.width, g.height, RT, D3D12_RESOURCE_STATE_RENDER_TARGET, kZero, L"motionVectors");
    g.uiZero = makeTex(kColorFmt, g.width, g.height, RT, D3D12_RESOURCE_STATE_RENDER_TARGET, kZero, L"uiColorAlpha");
    g.warpOut = makeTex(kColorFmt, g.width, g.height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, L"warpOutput");
    g.depthBuffer = makeTex(DXGI_FORMAT_D32_FLOAT, g.width, g.height, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_STATE_DEPTH_WRITE, kOne, L"depthBuffer");
    g.device->CreateRenderTargetView(g.sceneColor.res.Get(), nullptr, rtv(RTV_COLOR));
    g.device->CreateRenderTargetView(g.sceneDepthLin.res.Get(), nullptr, rtv(RTV_DEPTHLIN));
    g.device->CreateRenderTargetView(g.sceneMask.res.Get(), nullptr, rtv(RTV_MASK));
    g.device->CreateRenderTargetView(g.motion.res.Get(), nullptr, rtv(RTV_MOTION));
    g.device->CreateRenderTargetView(g.uiZero.res.Get(), nullptr, rtv(RTV_UI));
    g.posIn = makeTex(kColorFmt, g.width, g.height, RT, D3D12_RESOURCE_STATE_RENDER_TARGET, kZero, L"positionCode");
    g.posOut = makeTex(kColorFmt, g.width, g.height, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, L"warpPositionOutput");
    g.device->CreateRenderTargetView(g.posIn.res.Get(), nullptr, rtv(RTV_POS));
    {
        const UINT stride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_CPU_DESCRIPTOR_HANDLE h = g.srvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(SRV_COMP) * stride;
        ID3D12Resource* srcs[4] = {g.posOut.res.Get(), g.sceneColor.res.Get(), g.sceneDepthLin.res.Get(), g.sceneMask.res.Get()};
        for (ID3D12Resource* r : srcs) { g.device->CreateShaderResourceView(r, nullptr, h); h.ptr += stride; }
    }
    g.device->CreateDepthStencilView(g.depthBuffer.res.Get(), nullptr, g.dsvHeap->GetCPUDescriptorHandleForHeapStart());
    g.haveSceneFrame = false;
}

// Motion vectors and the UI layer never change in this demo: clear them to zero once.
static void clearStaticInputs(ID3D12GraphicsCommandList* l) {
    transition(l, g.motion, D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(l, g.uiZero, D3D12_RESOURCE_STATE_RENDER_TARGET);
    l->ClearRenderTargetView(rtv(RTV_MOTION), kZero, 0, nullptr);
    l->ClearRenderTargetView(rtv(RTV_UI), kZero, 0, nullptr);
    transition(l, g.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(l, g.uiZero, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    // Position code: every pixel's colour is its own coordinate. Warping this instead of the scene tells us,
    // per output pixel, which source pixel the runtime picked (or that it left the pixel where it was).
    transition(l, g.posIn, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE prt = rtv(RTV_POS);
    l->OMSetRenderTargets(1, &prt, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(g.width), float(g.height), 0, 1};
    D3D12_RECT sc{0, 0, LONG(g.width), LONG(g.height)};
    l->RSSetViewports(1, &vp);
    l->RSSetScissorRects(1, &sc);
    l->SetGraphicsRootSignature(g.compRootSig.Get());
    l->SetPipelineState(g.posPso.Get());
    l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    l->DrawInstanced(3, 1, 0, 0);
    transition(l, g.posIn, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
}

static const char* kShader = R"(
cbuffer CB : register(b0) {
    row_major float4x4 gViewProj;
    float3 gCamPos; float gMask;
    float3 gLightDir; float gTime;
};
struct VSIn { float3 pos : POSITION; float3 nrm : NORMAL; float4 ic : ICENTER; float4 isz : ISIZE; float4 col : ICOLOR; };
struct VSOut { float4 sv : SV_Position; float3 wp : WPOS; float3 n : NORMAL; float4 col : COLOR; float kind : KIND; };
VSOut VSMain(VSIn i) {
    VSOut o;
    float3 wp = i.pos * i.isz.xyz + i.ic.xyz;
    o.sv = mul(float4(wp, 1.0), gViewProj);
    o.wp = wp; o.n = i.nrm; o.col = i.col; o.kind = i.isz.w;
    return o;
}
struct PSOut { float4 color : SV_Target0; float depth : SV_Target1; float mask : SV_Target2; };
PSOut PSMain(VSOut i) {
    PSOut o;
    float3 n = normalize(i.n);
    float ndl = saturate(dot(n, -gLightDir)) * 0.65 + 0.35;
    float3 c = i.col.rgb * ndl;
    if (i.kind < 0.5) {
        float2 uv = abs(n.y) > 0.5 ? i.wp.xz : (abs(n.x) > 0.5 ? i.wp.zy : i.wp.xy);
        float cell = floor(uv.x) + floor(uv.y);
        float checker = frac(cell * 0.5) < 0.25 ? 1.0 : 0.78;
        float2 gl = abs(frac(uv) - 0.5);
        float edge = smoothstep(0.46, 0.5, max(gl.x, gl.y));
        c = lerp(c * checker, c * 0.3, edge);
        float dist = length(i.wp - gCamPos);
        c = lerp(c, float3(0.05, 0.07, 0.11), saturate(dist / 90.0));
    } else if (i.kind > 2.5) {
        c = i.col.rgb;  // emissive: muzzle flash, bullet impact
    } else if (i.kind > 1.5) {
        c = i.col.rgb * (0.75 + 0.25 * ndl);
    }
    o.color = float4(c, 1.0);
    o.depth = i.sv.z;
    o.mask = gMask;
    return o;
}
)";

// Hole view. The runtime never reports which pixels it failed to warp: it silently keeps the old pixel there.
// To see them, the position-coded image is warped instead of the scene. Each output pixel then names its source
// pixel; reprojecting that source with the same matrix tells whether it really belongs at this output pixel.
static const char* kCompShader = R"(
cbuffer C : register(b0) {
    row_major float4x4 gInvM;   // rendered clip -> target clip
    float2 gSize; float gUseMask; float gTol;
};
Texture2D<float4> tPos : register(t0);
Texture2D<float4> tColor : register(t1);
Texture2D<float> tDepth : register(t2);
Texture2D<float> tMask : register(t3);
float4 VSFull(uint id : SV_VertexID) : SV_Position {
    float2 p = float2((id << 1) & 2, id & 2);
    return float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float4 PSPos(float4 sv : SV_Position) : SV_Target {
    uint2 p = uint2(sv.xy);
    return float4((p.x & 255) / 255.0, (p.y & 255) / 255.0, ((p.x >> 8) + ((p.y >> 8) << 4)) / 255.0, 1.0);
}
float4 PSComp(float4 sv : SV_Position) : SV_Target {
    int3 own = int3(sv.xy, 0);
    if (gUseMask > 0.5 && tMask.Load(own) > 0.0) return float4(tColor.Load(own).rgb, 1.0);  // no-warp mask: stays put by design
    float4 e = tPos.Load(own);
    uint r = uint(e.r * 255.0 + 0.5), gg = uint(e.g * 255.0 + 0.5), b = uint(e.b * 255.0 + 0.5);
    int3 src = int3(int(r + ((b & 15) << 8)), int(gg + ((b >> 4) << 8)), 0);
    float d = tDepth.Load(src);
    float2 ndc = float2((src.x + 0.5) / gSize.x * 2.0 - 1.0, 1.0 - (src.y + 0.5) / gSize.y * 2.0);
    float4 c = mul(float4(ndc, d, 1.0), gInvM);
    float w = max(c.w, 1e-6);
    float2 px = float2((c.x / w * 0.5 + 0.5) * gSize.x, (0.5 - c.y / w * 0.5) * gSize.y);
    bool ok = c.w > 1e-6 && abs(px.x - sv.x) < gTol && abs(px.y - sv.y) < gTol;
    if (ok) return float4(tColor.Load(src).rgb, 1.0);
    return float4(0.0, 0.0, 0.0, 1.0);   // nothing was warped here
}
)";

static void createCompositePipeline() {
    auto compile = [](const char* entry, const char* target) {
        ComPtr<ID3DBlob> blob, err;
        if (FAILED(D3DCompile(kCompShader, strlen(kCompShader), "composite", nullptr, nullptr, entry, target, 0, 0, &blob, &err))) {
            logf("%s compile error: %s", entry, err ? (const char*)err->GetBufferPointer() : "?");
            ExitProcess(3);
        }
        return blob;
    };
    ComPtr<ID3DBlob> vs = compile("VSFull", "vs_5_0"), psPos = compile("PSPos", "ps_5_0"), psComp = compile("PSComp", "ps_5_0");
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 4;
    D3D12_ROOT_PARAMETER rp[2]{};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp[1].DescriptorTable.NumDescriptorRanges = 1;
    rp[1].DescriptorTable.pDescriptorRanges = &range;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 2; rs.pParameters = rp;
    ComPtr<ID3DBlob> blob, err;
    CHECK_HR(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err));
    CHECK_HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.compRootSig)));
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = g.compRootSig.Get();
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = kColorFmt;
    d.SampleDesc.Count = 1;
    d.PS = {psPos->GetBufferPointer(), psPos->GetBufferSize()};
    CHECK_HR(g.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&g.posPso)));
    d.PS = {psComp->GetBufferPointer(), psComp->GetBufferSize()};
    CHECK_HR(g.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&g.compPso)));
    for (UINT i = 0; i < kFrames; ++i) g.compBuf[i] = makeUpload(256, (void**)&g.compMap[i]);
}

static void createPipeline() {
    createCompositePipeline();
    ComPtr<ID3DBlob> vs, ps, err;
    if (FAILED(D3DCompile(kShader, strlen(kShader), "scene", nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vs, &err))) {
        logf("VS compile error: %s", err ? (const char*)err->GetBufferPointer() : "?");
        ExitProcess(3);
    }
    if (FAILED(D3DCompile(kShader, strlen(kShader), "scene", nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &ps, &err))) {
        logf("PS compile error: %s", err ? (const char*)err->GetBufferPointer() : "?");
        ExitProcess(3);
    }
    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rp.Descriptor.ShaderRegister = 0;
    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 1; rs.pParameters = &rp;
    rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> blob;
    CHECK_HR(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err));
    CHECK_HR(g.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&g.rootSig)));

    const D3D12_INPUT_ELEMENT_DESC il[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"ICENTER", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
        {"ISIZE", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
        {"ICOLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA, 1},
    };
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = g.rootSig.Get();
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.BlendState.RenderTarget[1].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.BlendState.RenderTarget[2].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthEnable = TRUE;
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    d.InputLayout = {il, _countof(il)};
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 3;
    d.RTVFormats[0] = kColorFmt;
    d.RTVFormats[1] = DXGI_FORMAT_R32_FLOAT;
    d.RTVFormats[2] = DXGI_FORMAT_R8_UNORM;
    d.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    d.SampleDesc.Count = 1;
    CHECK_HR(g.device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&g.pso)));

    // Unit cube, clockwise front faces (D3D default), with face normals.
    std::vector<Vertex> v;
    const float n6[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (int f = 0; f < 6; ++f) {
        XMVECTOR n = XMVectorSet(n6[f][0], n6[f][1], n6[f][2], 0);
        XMVECTOR up = fabsf(n6[f][1]) > 0.5f ? XMVectorSet(0, 0, 1, 0) : XMVectorSet(0, 1, 0, 0);
        XMVECTOR right = XMVector3Cross(up, n);
        up = XMVector3Cross(n, right);
        auto corner = [&](float a, float b) {
            XMVECTOR p = n * 0.5f + right * a + up * b;
            Vertex vx{};
            XMStoreFloat3((XMFLOAT3*)vx.p, p);
            XMStoreFloat3((XMFLOAT3*)vx.n, n);
            return vx;
        };
        Vertex a = corner(-0.5f, -0.5f), b = corner(-0.5f, 0.5f), c = corner(0.5f, 0.5f), dd = corner(0.5f, -0.5f);
        v.insert(v.end(), {a, b, c, a, c, dd});
    }
    void* map = nullptr;
    g.cubeVB = makeUpload(v.size() * sizeof(Vertex), &map);
    memcpy(map, v.data(), v.size() * sizeof(Vertex));
    g.cubeVBV = {g.cubeVB->GetGPUVirtualAddress(), UINT(v.size() * sizeof(Vertex)), sizeof(Vertex)};

    for (UINT i = 0; i < kFrames; ++i) {
        g.instBuf[i] = makeUpload(sizeof(Inst) * kMaxInst, (void**)&g.instMap[i]);
        g.cbBuf[i] = makeUpload(512, (void**)&g.cbMap[i]);
        g.matBuf[i] = makeUpload(256, (void**)&g.matMap[i]);
        g.matBuf[i]->SetName(L"latewarpMatrixBuffer");
        const XMFLOAT4X4 ident(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1);
        memcpy(g.matMap[i], &ident, 64);
        memcpy(g.matMap[i] + 16, &ident, 64);
    }
}

// ---------------------------------------------------------------------------------------------
// World
// ---------------------------------------------------------------------------------------------
static Inst box(float cx, float cy, float cz, float sx, float sy, float sz, float r, float gg, float b, float kind = 0.0f) {
    Inst i{};
    i.center[0] = cx; i.center[1] = cy; i.center[2] = cz;
    i.size[0] = sx; i.size[1] = sy; i.size[2] = sz; i.kind = kind;
    i.color[0] = r; i.color[1] = gg; i.color[2] = b; i.color[3] = 1;
    return i;
}
static void respawnTarget(Target& t) {
    t.pos = {frange(-9.0f, 9.0f), frange(1.0f, 4.5f), frange(8.0f, 22.0f)};
    t.size = frange(0.45f, 0.8f);
    t.hitFlash = 0.0f;
}
static void buildWorld() {
    g.world.clear();
    g.world.push_back(box(0, -0.5f, 0, 70, 1, 70, 0.55f, 0.58f, 0.62f));
    g.world.push_back(box(0, 5, 35, 70, 12, 1, 0.30f, 0.42f, 0.62f));
    g.world.push_back(box(0, 5, -35, 70, 12, 1, 0.30f, 0.42f, 0.62f));
    g.world.push_back(box(35, 5, 0, 1, 12, 70, 0.34f, 0.50f, 0.55f));
    g.world.push_back(box(-35, 5, 0, 1, 12, 70, 0.34f, 0.50f, 0.55f));
    for (int i = 0; i < 46; ++i) {
        float x = frange(-30, 30), z = frange(-30, 30);
        if (fabsf(x) < 4.0f && z > -6.0f && z < 24.0f) { --i; continue; }  // keep the firing lane clear
        float h = frange(2.0f, 8.0f);
        g.world.push_back(box(x, h * 0.5f, z, frange(1.0f, 2.8f), h, frange(1.0f, 2.8f), frange(0.35f, 0.85f), frange(0.35f, 0.85f), frange(0.35f, 0.85f)));
    }
    // Thin poles close to the player: they make disocclusion (what the warp has to in-paint) easy to see.
    for (int i = 0; i < 7; ++i) g.world.push_back(box(-4.5f + i * 1.5f, 2.0f, 4.0f + (i % 2) * 1.5f, 0.12f, 4.0f, 0.12f, 0.9f, 0.85f, 0.3f));
    g.targets.resize(8);
    for (auto& t : g.targets) respawnTarget(t);
}

static bool rayBox(XMVECTOR o, XMVECTOR d, const float* c, const float* s, float& tHit) {
    float tmin = 0.0f, tmax = 1e9f;
    for (int a = 0; a < 3; ++a) {
        float oo = XMVectorGetByIndex(o, a), dd = XMVectorGetByIndex(d, a);
        float lo = c[a] - s[a] * 0.5f, hi = c[a] + s[a] * 0.5f;
        if (fabsf(dd) < 1e-7f) {
            if (oo < lo || oo > hi) return false;
        } else {
            float t1 = (lo - oo) / dd, t2 = (hi - oo) / dd;
            if (t1 > t2) std::swap(t1, t2);
            tmin = std::max(tmin, t1);
            tmax = std::min(tmax, t2);
            if (tmin > tmax) return false;
        }
    }
    tHit = tmin;
    return true;
}

// `when` is the game time the shot happens at; `clickTime` is when the mouse button actually went down.
static void shoot(const Cam& c, double when, double clickTime) {
    ++g.shots;
    g.shotTimes.push_back(when);
    g.pendingShotTime = when;
    g.pendingClickTime = clickTime;
    while (g.shotTimes.front() < when - 3.0) g.shotTimes.pop_front();
    while (!g.impacts.empty() && g.impacts.front().time < when - 3.0) g.impacts.pop_front();
    XMVECTOR o = XMLoadFloat3(&c.pos), d = camForward(c);
    float wallT = 1e9f, t;
    for (auto& w : g.world)
        if (rayBox(o, d, w.center, w.size, t)) wallT = std::min(wallT, t);
    int best = -1;
    float bestT = wallT;
    for (int i = 0; i < (int)g.targets.size(); ++i) {
        float s3[3] = {g.targets[i].size, g.targets[i].size, g.targets[i].size};
        if (rayBox(o, d, &g.targets[i].pos.x, s3, t) && t < bestT) { bestT = t; best = i; }
    }
    if (best >= 0) {
        ++g.score;
        g.hitMarker = 0.18f;
        Target& tg = g.targets[best];
        tg.oldPos = tg.pos; tg.oldSize = tg.size; tg.changeTime = when;
        respawnTarget(tg);
    }
    if (bestT < 1e8f) {
        Impact im;
        XMStoreFloat3(&im.pos, o + d * (bestT - 0.04f));
        im.time = when;
        g.impacts.push_back(im);
    }
}

// ---------------------------------------------------------------------------------------------
// Scene rendering
// ---------------------------------------------------------------------------------------------
static XMMATRIX projMatrix(float extraDeg = 0.0f) {
    const float aspect = float(g.width) / float(g.height);
    const float hfov = std::min(g.fovDeg + extraDeg, 170.0f);
    const float fovY = 2.0f * atanf(tanf(XMConvertToRadians(hfov) * 0.5f) / aspect);  // slider is horizontal FOV
    return XMMatrixPerspectiveFovLH(fovY, aspect, 0.1f, 300.0f);
}

static void renderScene(ID3D12GraphicsCommandList* l, UINT fi, const Cam& cam, double time) {
    // Instances: world, targets, then the weapon (drawn in view space with its own constants).
    Inst* inst = g.instMap[fi];
    UINT n = 0;
    for (auto& w : g.world) inst[n++] = w;
    // `time` is the moment of input this frame depicts. Everything a shot causes (target vanishing, impact
    // spark, gun recoil, muzzle flash) is drawn from that delayed time, so it reaches the screen with the
    // full scene latency. Frame Warp cannot shorten that: it only moves pixels to a newer camera.
    for (auto& t : g.targets) {
        const bool old = time < t.changeTime;
        const XMFLOAT3& tp = old ? t.oldPos : t.pos;
        const float ts = old ? t.oldSize : t.size;
        inst[n++] = box(tp.x, tp.y, tp.z, ts, ts, ts, 1.0f, 0.45f, 0.1f, 2.0f);
    }
    for (auto& im : g.impacts) {
        const double age = time - im.time;
        if (age < 0.0 || age > 0.5) continue;
        const float sz = 0.05f + 0.22f * float(1.0 - age / 0.5);
        inst[n++] = box(im.pos.x, im.pos.y, im.pos.z, sz, sz, sz, 1.0f, 0.95f, 0.5f, 3.0f);
    }
    const UINT worldCount = n;
    double shotAge = 1e9;
    for (auto it = g.shotTimes.rbegin(); it != g.shotTimes.rend(); ++it)
        if (*it <= time) { shotAge = time - *it; break; }
    float kick = 0.0f;
    if (shotAge < 0.22) { const float k = 1.0f - float(shotAge / 0.22); kick = k * k; }
    const float kz = -0.11f * kick, ky = 0.03f * kick;  // recoil: back towards the eye and slightly up
    inst[n++] = box(0.26f, -0.24f + ky, 0.62f + kz, 0.07f, 0.09f, 0.55f, 0.16f, 0.17f, 0.2f, 1.0f);
    inst[n++] = box(0.26f, -0.33f + ky, 0.42f + kz, 0.06f, 0.16f, 0.08f, 0.12f, 0.12f, 0.14f, 1.0f);
    if (shotAge < 0.07) {  // muzzle flash
        const float fz = 0.93f + kz, fy = -0.24f + ky;  // a star: bright core plus a horizontal and a vertical streak
        inst[n++] = box(0.26f, fy, fz, 0.34f, 0.045f, 0.03f, 1.0f, 0.62f, 0.15f, 3.0f);
        inst[n++] = box(0.26f, fy, fz, 0.045f, 0.34f, 0.03f, 1.0f, 0.62f, 0.15f, 3.0f);
        inst[n++] = box(0.26f, fy, fz + 0.03f, 0.12f, 0.12f, 0.14f, 1.0f, 0.97f, 0.75f, 3.0f);
    }
    const UINT weaponCount = g.showWeapon ? n - worldCount : 0;

    XMMATRIX view = camView(cam), proj = projMatrix();
    XMStoreFloat4x4(&g.renderedView, view);
    XMStoreFloat4x4(&g.renderedProj, proj);
    XMStoreFloat4x4(&g.targetProj, proj);
    g.renderedCam = cam;

    CBData cb{};
    XMStoreFloat4x4(&cb.viewProj, view * proj);
    cb.camPos = cam.pos; cb.mask = 0.0f;
    XMStoreFloat3(&cb.lightDir, XMVector3Normalize(XMVectorSet(0.35f, -0.8f, 0.45f, 0)));
    cb.time = float(time);
    memcpy(g.cbMap[fi], &cb, sizeof(cb));
    CBData cbW = cb;
    XMStoreFloat4x4(&cbW.viewProj, proj);
    cbW.camPos = {0, 0, 0}; cbW.mask = 1.0f;
    XMStoreFloat3(&cbW.lightDir, XMVector3Normalize(XMVectorSet(0.3f, -0.7f, 0.5f, 0)));
    memcpy(g.cbMap[fi] + 256, &cbW, sizeof(cbW));

    transition(l, g.sceneColor, D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(l, g.sceneDepthLin, D3D12_RESOURCE_STATE_RENDER_TARGET);
    transition(l, g.sceneMask, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rts[3] = {rtv(RTV_COLOR), rtv(RTV_DEPTHLIN), rtv(RTV_MASK)};
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = g.dsvHeap->GetCPUDescriptorHandleForHeapStart();
    l->ClearRenderTargetView(rts[0], kSky, 0, nullptr);
    l->ClearRenderTargetView(rts[1], kOne, 0, nullptr);
    l->ClearRenderTargetView(rts[2], kZero, 0, nullptr);
    l->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    l->OMSetRenderTargets(3, rts, FALSE, &dsv);
    D3D12_VIEWPORT vp{0, 0, float(g.width), float(g.height), 0, 1};
    D3D12_RECT sc{0, 0, LONG(g.width), LONG(g.height)};
    l->RSSetViewports(1, &vp);
    l->RSSetScissorRects(1, &sc);
    l->SetGraphicsRootSignature(g.rootSig.Get());
    l->SetPipelineState(g.pso.Get());
    l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_VERTEX_BUFFER_VIEW vbs[2] = {g.cubeVBV, {g.instBuf[fi]->GetGPUVirtualAddress(), UINT(sizeof(Inst) * kMaxInst), sizeof(Inst)}};
    l->IASetVertexBuffers(0, 2, vbs);
    l->SetGraphicsRootConstantBufferView(0, g.cbBuf[fi]->GetGPUVirtualAddress());
    l->DrawInstanced(36, worldCount, 0, 0);
    if (weaponCount) {
        l->SetGraphicsRootConstantBufferView(0, g.cbBuf[fi]->GetGPUVirtualAddress() + 256);
        l->DrawInstanced(36, weaponCount, 0, worldCount);
    }
    transition(l, g.sceneColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(l, g.sceneDepthLin, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(l, g.sceneMask, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    g.haveSceneFrame = true;
}

// Records Frame Warp for the last rendered scene frame, warping it to `target`.
// worldToView / prevRenderedWorldToView are passed straight through as Latewarp.WorldToViewMatrix /
// Latewarp.PrevRenderedWorldToViewMatrix.
static bool recordWarp(ID3D12GraphicsCommandList* l, const XMFLOAT4X4& targetView, const XMFLOAT4X4& prevRenderedView, bool isRenderedFrame = false,
                       ID3D12Resource* matrixBuffer = nullptr, bool positionPass = false) {
    WarpInputs in;
    in.backbuffer = g.passBackbuffer ? g.sceneColor.res.Get() : nullptr;
    in.matrixBuffer = matrixBuffer;
    in.hudless = positionPass ? g.posIn.res.Get() : g.sceneColor.res.Get();
    in.uiColorAlpha = g.uiZero.res.Get();
    in.depth = g.sceneDepthLin.res.Get();
    in.motion = g.motion.res.Get();
    in.noWarpMask = (g.useMask && g.showWeapon) ? g.sceneMask.res.Get() : nullptr;
    Tex& out = positionPass ? g.posOut : g.warpOut;
    in.output = out.res.Get();
    in.width = g.width; in.height = g.height;
    in.depthInverted = false;
    in.renderedWorldToView = &prevRenderedView.m[0][0];
    in.renderedViewToClip = &g.renderedProj.m[0][0];
    in.targetWorldToView = &targetView.m[0][0];
    in.targetViewToClip = &g.targetProj.m[0][0];
    transition(l, out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    return g.warp.evaluate(l, in, isRenderedFrame);
}
// Fills a frame slot's matrix buffer for warping the last rendered scene frame to `targetView`.
static void writeMatrixBuffer(UINT slot, const XMFLOAT4X4& targetView) {
    Latewarp::buildMatrixBuffer(g.matMap[slot], &targetView.m[0][0], &g.targetProj.m[0][0], &g.renderedView.m[0][0], &g.renderedProj.m[0][0]);
    // The hole view checks the runtime's choices with the same matrix (rendered clip -> target clip).
    float* c = g.compMap[slot];
    memcpy(c, g.matMap[slot] + 16, sizeof(float) * 16);
    c[16] = float(g.width); c[17] = float(g.height);
    c[18] = (g.useMask && g.showWeapon) ? 1.0f : 0.0f;
    c[19] = 2.5f;
}
static XMFLOAT4X4 targetViewNow() {
    Cam target = g.cam;
    if (!g.warpPosition) target.pos = g.renderedCam.pos;
    XMFLOAT4X4 tv;
    XMStoreFloat4x4(&tv, camView(target));
    return tv;
}
static void smokeCamera(double t) {
    g.cam.yaw = g.smokeYaw * sinf(float(t - g.smokeStart) * 2.5f);
    g.cam.pos.x = 0.6f * sinf(float(t - g.smokeStart) * 1.3f);
}
static void uavBarrier(ID3D12GraphicsCommandList* l, Tex& t) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    b.UAV.pResource = t.res.Get();
    l->ResourceBarrier(1, &b);
}

// ---------------------------------------------------------------------------------------------
// Read-back helpers (self-test)
// ---------------------------------------------------------------------------------------------
static std::vector<uint8_t> readback(Tex& t) {
    D3D12_RESOURCE_DESC d = t.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    g.device->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total; bd.Height = 1; bd.DepthOrArraySize = 1; bd.MipLevels = 1; bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buf;
    CHECK_HR(g.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buf)));
    waitIdle();
    CHECK_HR(g.alloc[0]->Reset());
    CHECK_HR(g.list->Reset(g.alloc[0].Get(), nullptr));
    D3D12_RESOURCE_STATES prev = t.state;
    transition(g.list.Get(), t, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = t.res.Get(); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = buf.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
    g.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    transition(g.list.Get(), t, prev);
    submit();
    waitIdle();
    std::vector<uint8_t> out(size_t(d.Width) * d.Height * 4);
    uint8_t* p = nullptr;
    CHECK_HR(buf->Map(0, nullptr, (void**)&p));
    for (UINT y = 0; y < d.Height; ++y) memcpy(&out[size_t(y) * d.Width * 4], p + fp.Offset + size_t(y) * fp.Footprint.RowPitch, size_t(d.Width) * 4);
    buf->Unmap(0, nullptr);
    return out;
}
static void saveBmp(const std::wstring& path, const std::vector<uint8_t>& rgba, UINT w, UINT h) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42; fh.bfOffBits = sizeof(fh) + sizeof(ih); fh.bfSize = fh.bfOffBits + w * h * 4;
    ih.biSize = sizeof(ih); ih.biWidth = LONG(w); ih.biHeight = -LONG(h); ih.biPlanes = 1; ih.biBitCount = 32;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    std::vector<uint8_t> bgra(rgba.size());
    for (size_t i = 0; i < rgba.size(); i += 4) { bgra[i] = rgba[i + 2]; bgra[i + 1] = rgba[i + 1]; bgra[i + 2] = rgba[i]; bgra[i + 3] = 255; }
    fwrite(bgra.data(), 1, bgra.size(), f);
    fclose(f);
}
// Mean absolute RGB difference (0..255) and share of pixels that differ visibly.
static void imageDiff(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, double& mean, double& badShare) {
    double sum = 0;
    size_t bad = 0, px = a.size() / 4;
    for (size_t i = 0; i < a.size(); i += 4) {
        int d = abs(int(a[i]) - int(b[i])) + abs(int(a[i + 1]) - int(b[i + 1])) + abs(int(a[i + 2]) - int(b[i + 2]));
        sum += d / 3.0;
        if (d > 48) ++bad;
    }
    mean = sum / double(px);
    badShare = double(bad) / double(px);
}

// ---------------------------------------------------------------------------------------------
// Self-test: proves the warp really reprojects, without anyone at the mouse.
// Renders camera A and camera B, then asks Frame Warp to turn the A frame into the B view and
// compares the result against the true B render.
// ---------------------------------------------------------------------------------------------
static int selfTest() {
    logf("=== self-test %ux%u ===", g.width, g.height);
    if (!g.warp.ready()) {
        logf("SELFTEST RESULT: FAIL (Frame Warp not available: %s)", g.warp.status().c_str());
        return 1;
    }
    Cam a;  // default spawn, looking down the lane
    Cam b = a;
    b.yaw += XMConvertToRadians(4.0f);
    b.pitch -= XMConvertToRadians(1.5f);
    b.pos.x += 0.12f;
    g.showWeapon = false;  // keep the comparison purely about the world

    auto begin = [] {
        waitIdle();
        CHECK_HR(g.alloc[0]->Reset());
        CHECK_HR(g.list->Reset(g.alloc[0].Get(), nullptr));
    };
    auto end = [] { submit(); waitIdle(); };

    begin(); clearStaticInputs(g.list.Get()); renderScene(g.list.Get(), 0, b, 0.0); end();
    std::vector<uint8_t> imgB = readback(g.sceneColor);
    begin(); renderScene(g.list.Get(), 0, a, 0.0); end();
    std::vector<uint8_t> imgA = readback(g.sceneColor);
    saveBmp(g.exeDir + L"\\selftest_A_rendered.bmp", imgA, g.width, g.height);
    saveBmp(g.exeDir + L"\\selftest_B_truth.bmp", imgB, g.width, g.height);

    XMFLOAT4X4 viewA, viewB;
    XMStoreFloat4x4(&viewA, camView(a));
    XMStoreFloat4x4(&viewB, camView(b));

    double mAB, bAB;
    imageDiff(imgA, imgB, mAB, bAB);
    logf("baseline  A vs B (no warp)                 : mean diff %.2f, %.1f%% pixels differ", mAB, bAB * 100.0);

    // Each step checks one claim from the static analysis of nvngx_latewarp.dll against the real runtime.
    struct Step { const char* name; const XMFLOAT4X4* target; bool rendered, fresh, useBuffer, lateWrite, backbuffer, expectWarp; const wchar_t* file; };
    const Step steps[] = {
        {"new feature, ONE warp call, pointer matrices -> B", &viewB, false, true, false, false, false, true, L"\\selftest_1_pointers.bmp"},
        {"new feature, ONE warp call, MatrixBuffer     -> B", &viewB, false, true, true, false, false, true, L"\\selftest_2_matrixbuffer.bmp"},
        {"MatrixBuffer = no-op when recorded, B written after", &viewB, false, false, true, true, false, true, L"\\selftest_2b_late_write.bmp"},
        {"warp call with Backbuffer also passed        -> B", &viewB, false, false, false, false, true, true, L"\\selftest_3_with_backbuffer.bmp"},
        {"IsRenderedFrame=1 (expect unwarped)          -> B", &viewB, true, false, false, false, false, false, L"\\selftest_4_rendered_flag.bmp"},
        {"target == rendered camera (expect unwarped)  -> A", &viewA, false, false, false, false, false, false, L"\\selftest_5_same_camera.bmp"},
    };
    bool ok = true, warped = true;
    std::vector<uint8_t> first;
    for (const Step& s : steps) {
        if (s.fresh) { waitIdle(); g.warp.releaseFeature(); }
        g.passBackbuffer = s.backbuffer;
        // lateWrite: the buffer holds "warp to the same camera" while the call is recorded and is only
        // overwritten with the real target afterwards. If the GPU reads it at execution time, the image still moves.
        if (s.useBuffer) writeMatrixBuffer(0, s.lateWrite ? viewA : *s.target);
        begin();
        bool r = recordWarp(g.list.Get(), *s.target, viewA, s.rendered, s.useBuffer ? g.matBuf[0].Get() : nullptr);
        if (s.lateWrite) writeMatrixBuffer(0, *s.target);
        end();
        g.passBackbuffer = false;
        if (!r) {
            logf("%-52s: evaluate FAILED (%s)", s.name, g.warp.status().c_str());
            ok = false;
            continue;
        }
        std::vector<uint8_t> img = readback(g.warpOut);
        saveBmp(g.exeDir + s.file, img, g.width, g.height);
        double mA, bA, mB, bB, mF = 0, bF = 0;
        imageDiff(img, imgA, mA, bA);
        imageDiff(img, imgB, mB, bB);
        if (first.empty()) first = img; else imageDiff(img, first, mF, bF);
        const bool didWarp = mB < mAB * 0.5;
        if (didWarp != s.expectWarp) warped = false;
        logf("%-52s: vs A %.2f   vs truth B %.2f   vs step 1 %.2f   %s", s.name, mA, mB, mF, didWarp == s.expectWarp ? "as predicted" : "NOT as predicted");
    }
    if (ok) {
        // Cost of one warp: record 200 evaluations back to back and time the GPU finishing them.
        const int kRuns = 200;
        begin();
        for (int i = 0; i < kRuns; ++i) {
            recordWarp(g.list.Get(), viewB, viewA, false);
            uavBarrier(g.list.Get(), g.warpOut);
        }
        const double t0 = nowSeconds();
        end();
        logf("warp cost at %ux%u: %.3f ms per evaluate (GPU, %d back-to-back)", g.width, g.height, (nowSeconds() - t0) * 1000.0 / kRuns, kRuns);
    }
    if (ok) {
        // History experiment: does the edge fill draw on earlier registered frames, and which camera
        // does a registration (IsRenderedFrame=1) call have to carry for that to line up?
        // Frame H looks 7 degrees right (it has seen what turning from A to B2 reveals), then frame A, then warp A -> B2.
        Cam h = a, b2 = a;
        h.yaw += XMConvertToRadians(7.0f);
        b2.yaw += XMConvertToRadians(4.0f);
        XMFLOAT4X4 viewH, viewB2;
        XMStoreFloat4x4(&viewH, camView(h));
        XMStoreFloat4x4(&viewB2, camView(b2));
        begin(); renderScene(g.list.Get(), 0, b2, 0.0); end();
        std::vector<uint8_t> truth = readback(g.sceneColor);
        saveBmp(g.exeDir + L"\\history_truth.bmp", truth, g.width, g.height);
        const UINT strip = g.width / 20;  // the right-hand 5% of the picture: entirely revealed by the turn
        auto stripDiff = [&](const std::vector<uint8_t>& img) {
            double sum = 0;
            for (UINT y = 0; y < g.height; ++y)
                for (UINT x = g.width - strip; x < g.width; ++x) {
                    size_t i = (size_t(y) * g.width + x) * 4;
                    sum += (abs(int(img[i]) - int(truth[i])) + abs(int(img[i + 1]) - int(truth[i + 1])) + abs(int(img[i + 2]) - int(truth[i + 2]))) / 3.0;
                }
            return sum / (double(strip) * g.height);
        };
        struct Variant { const char* name; int mode; const wchar_t* file; };
        const Variant variants[] = {
            {"no earlier frame (A only)", 0, L"\\history_0_none.bmp"},
            {"H then A, registered as (target, own camera)", 1, L"\\history_1_target_own.bmp"},
            {"H then A, registered as (own camera, previous frame's camera)", 2, L"\\history_2_own_prev.bmp"},
            {"H then A, registered as (own camera, own camera)", 3, L"\\history_3_own_own.bmp"},
        };
        for (const Variant& v : variants) {
            waitIdle();
            g.warp.releaseFeature();
            auto reg = [&](const Cam& c, const XMFLOAT4X4& own, const XMFLOAT4X4& prev) {
                begin();
                renderScene(g.list.Get(), 0, c, 0.0);
                if (v.mode == 1) recordWarp(g.list.Get(), viewB2, own, true);
                else if (v.mode == 2) recordWarp(g.list.Get(), own, prev, true);
                else recordWarp(g.list.Get(), own, own, true);
                end();
            };
            if (v.mode != 0) reg(h, viewH, viewH);
            reg(a, viewA, v.mode != 0 ? viewH : viewA);
            begin(); recordWarp(g.list.Get(), viewB2, viewA, false); end();
            std::vector<uint8_t> img = readback(g.warpOut);
            saveBmp(g.exeDir + v.file, img, g.width, g.height);
            double m, bad;
            imageDiff(img, truth, m, bad);
            logf("history: %-62s whole image mean %.2f, revealed strip mean %.2f", v.name, m, stripDiff(img));
        }
    }
    logf("SELFTEST RESULT: %s", !ok ? "FAIL (an evaluate call failed)" : warped ? "PASS (every step behaved as the analysis predicted)"
                                                                               : "MISMATCH (at least one step did not behave as predicted)");
    return ok && warped ? 0 : 1;
}

// ---------------------------------------------------------------------------------------------
// Window / input
// ---------------------------------------------------------------------------------------------
static void setCaptured(bool on) {
    if (on == g.captured) return;
    g.captured = on;
    if (on) {
        RECT r;
        GetClientRect(g.hwnd, &r);
        MapWindowPoints(g.hwnd, nullptr, (POINT*)&r, 2);
        ClipCursor(&r);
        SetCapture(g.hwnd);
        while (ShowCursor(FALSE) >= 0) {}
    } else {
        ClipCursor(nullptr);
        ReleaseCapture();
        while (ShowCursor(TRUE) < 0) {}
    }
    g.rawDx = g.rawDy = 0;
    g.m1Down = false;
}

static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(h, m, w, l)) return 1;
    switch (m) {
    case WM_INPUT: {
        RAWINPUT ri;
        UINT sz = sizeof(ri);
        if (GetRawInputData((HRAWINPUT)l, RID_INPUT, &ri, &sz, sizeof(RAWINPUTHEADER)) != UINT(-1) && ri.header.dwType == RIM_TYPEMOUSE && g.captured) {
            if (!(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) { g.rawDx += ri.data.mouse.lLastX; g.rawDy += ri.data.mouse.lLastY; }
            if (ri.data.mouse.usButtonFlags & RI_MOUSE_LEFT_BUTTON_DOWN) { g.fire = g.m1Down = true; g.m1PressTime = nowSeconds(); }
            if (ri.data.mouse.usButtonFlags & RI_MOUSE_LEFT_BUTTON_UP) g.m1Down = false;
        }
        break;
    }
    case WM_LBUTTONDOWN:
        if (!g.captured && !ImGui::GetIO().WantCaptureMouse) setCaptured(true);
        return 0;
    case WM_KEYDOWN:
        if (l & (1 << 30)) break;  // ignore auto-repeat
        if (w == VK_TAB || w == VK_ESCAPE) setCaptured(w == VK_TAB ? !g.captured : false);
        else if (w == 'F') g.warpOn = !g.warpOn;
        else if (w == 'M') g.useMask = !g.useMask;
        else if (w == VK_SPACE) g.frozen = !g.frozen;
        else if (w == 'H') { g.markHoles = !g.markHoles; g.autoMarked = false; }
        else if (w == VK_OEM_4) g.latencyMs = std::max(0.0f, g.latencyMs - 10.0f);   // [
        else if (w == VK_OEM_6) g.latencyMs = std::min(200.0f, g.latencyMs + 10.0f); // ]
        else if (w == VK_OEM_MINUS) g.sceneFpsCap = std::max(5, (g.sceneFpsCap == 0 ? 240 : g.sceneFpsCap) - (g.sceneFpsCap > 60 || g.sceneFpsCap == 0 ? 30 : 5));
        else if (w == VK_OEM_PLUS) g.sceneFpsCap = g.sceneFpsCap == 0 ? 0 : (g.sceneFpsCap >= 240 ? 0 : g.sceneFpsCap + (g.sceneFpsCap >= 60 ? 30 : 5));
        return 0;
    case WM_SIZE:
        if (w != SIZE_MINIMIZED && (LOWORD(l) != g.width || HIWORD(l) != g.height) && LOWORD(l) && HIWORD(l)) {
            g.width = LOWORD(l);
            g.height = HIWORD(l);
            g.pendingResize = true;
        }
        return 0;
    case WM_ACTIVATE:
        g.focused = LOWORD(w) != WA_INACTIVE;
        if (!g.focused) setCaptured(false);
        break;
    case WM_DESTROY:
        g.running = false;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// ---------------------------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------------------------
static void initD3D() {
    CHECK_HR(CreateDXGIFactory2(0, IID_PPV_ARGS(&g.factory)));
    BOOL tearing = FALSE;
    if (SUCCEEDED(g.factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing)))) g.tearing = tearing != FALSE;

    ComPtr<IDXGIAdapter1> ad, fallback;
    for (UINT i = 0; g.factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&ad)) != DXGI_ERROR_NOT_FOUND; ++i) {
        DXGI_ADAPTER_DESC1 d;
        ad->GetDesc1(&d);
        logf("adapter %u: %ls vendor=0x%04X flags=0x%X", i, d.Description, d.VendorId, d.Flags);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        if (!fallback) fallback = ad;
        if (d.VendorId == 0x10DE && !g.adapter) g.adapter = ad;
    }
    if (!g.adapter) g.adapter = fallback;
    if (!g.adapter) { MessageBoxA(nullptr, "No hardware graphics adapter found.", "Warp Lab", MB_ICONERROR); ExitProcess(4); }
    DXGI_ADAPTER_DESC1 ad1;
    g.adapter->GetDesc1(&ad1);
    logf("using adapter: %ls", ad1.Description);

    CHECK_HR(D3D12CreateDevice(g.adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&g.device)));
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    CHECK_HR(g.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&g.queue)));
    for (UINT i = 0; i < kFrames; ++i) CHECK_HR(g.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g.alloc[i])));
    CHECK_HR(g.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g.alloc[0].Get(), nullptr, IID_PPV_ARGS(&g.list)));
    CHECK_HR(g.list->Close());
    CHECK_HR(g.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g.fence)));
    g.fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = g.width; sd.Height = g.height; sd.Format = kColorFmt;
    sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = g.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    ComPtr<IDXGISwapChain1> sc1;
    CHECK_HR(g.factory->CreateSwapChainForHwnd(g.queue.Get(), g.hwnd, &sd, nullptr, nullptr, &sc1));
    CHECK_HR(sc1.As(&g.swap));
    g.factory->MakeWindowAssociation(g.hwnd, DXGI_MWA_NO_ALT_ENTER);

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = RTV_COUNT;
    CHECK_HR(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.rtvHeap)));
    g.rtvStride = g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV; hd.NumDescriptors = 1;
    CHECK_HR(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.dsvHeap)));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = SRV_COUNT; hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    CHECK_HR(g.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g.srvHeap)));

    createTargets();
    createPipeline();
}

static void resize() {
    waitIdle();
    g.warp.releaseFeature();
    for (auto& b : g.backbuffer) b.res.Reset();
    CHECK_HR(g.swap->ResizeBuffers(2, g.width, g.height, kColorFmt, g.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0));
    createTargets();
    CHECK_HR(g.alloc[0]->Reset());
    CHECK_HR(g.list->Reset(g.alloc[0].Get(), nullptr));
    clearStaticInputs(g.list.Get());
    submit();
    waitIdle();
    g.pendingResize = false;
}

// ---------------------------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------------------------
static void drawUI(bool warpedThisFrame) {
    ImGuiIO& io = ImGui::GetIO();
    ImDrawList* fg = ImGui::GetForegroundDrawList();
    const ImVec2 c(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f);
    const ImU32 col = g.hitMarker > 0 ? IM_COL32(255, 80, 60, 255) : IM_COL32(60, 255, 120, 255);
    fg->AddLine(ImVec2(c.x - 10, c.y), ImVec2(c.x - 3, c.y), col, 2.0f);
    fg->AddLine(ImVec2(c.x + 3, c.y), ImVec2(c.x + 10, c.y), col, 2.0f);
    fg->AddLine(ImVec2(c.x, c.y - 10), ImVec2(c.x, c.y - 3), col, 2.0f);
    fg->AddLine(ImVec2(c.x, c.y + 3), ImVec2(c.x, c.y + 10), col, 2.0f);
    if (g.hitMarker > 0) fg->AddCircle(c, 16.0f, col, 24, 2.0f);

    ImFont* big = g.bigFont ? g.bigFont : ImGui::GetFont();
    const float ui = std::max(0.6f, io.DisplaySize.y / 900.0f);
    auto text = [&](float size, ImVec2 pos, ImU32 colr, const char* str, int align) {  // align: 0 left, 1 centre, 2 right
        const ImVec2 sz = big->CalcTextSizeA(size, FLT_MAX, 0.0f, str);
        if (align == 1) pos.x -= sz.x * 0.5f; else if (align == 2) pos.x -= sz.x;
        fg->AddText(big, size, ImVec2(pos.x + 2.0f, pos.y + 2.0f), IM_COL32(0, 0, 0, 210), str);
        fg->AddText(big, size, pos, colr, str);
    };
    char buf[96];

    // Left-click indicator. It is part of the UI layer, drawn after the warp, so it lights up on the very next
    // presented frame. The gun in the scene only reacts once a scene frame that includes the click is shown.
    {
        const float flash = std::clamp(1.0f - float(nowSeconds() - g.m1PressTime) / 0.25f, 0.0f, 1.0f);
        const float glow = g.m1Down ? 1.0f : flash;
        const float bw = 170.0f * ui, bh = 84.0f * ui;
        const ImVec2 b0(c.x - bw * 0.5f, c.y + 70.0f * ui), b1(b0.x + bw, b0.y + bh);
        fg->AddRectFilled(b0, b1, IM_COL32(int(25 + 230 * glow), int(25 + 45 * glow), int(25 + 10 * glow), int(120 + 135 * glow)), 12.0f * ui);
        fg->AddRect(b0, b1, IM_COL32(255, 255, 255, int(90 + 165 * glow)), 12.0f * ui, 0, 3.0f * ui);
        text(64.0f * ui, ImVec2(c.x, b0.y + (bh - 64.0f * ui) * 0.5f), IM_COL32(255, 255, 255, int(110 + 145 * glow)), "M1", 1);
        if (g.lastShotDelayMs >= 0.0f) {
            snprintf(buf, sizeof(buf), "click to gun firing: %.0f ms", g.lastShotDelayMs);
            text(26.0f * ui, ImVec2(c.x, b1.y + 8.0f * ui), IM_COL32(255, 225, 120, 255), buf, 1);
        }
    }

    // Big readout, top right.
    {
        const float rx = io.DisplaySize.x - 26.0f * ui;
        float y = 14.0f * ui;
        // The presented rate only differs from the scene rate while Frame Warp is re-presenting frames, so it is
        // hidden when the warp is off.
        const bool showPresented = g.warpOn && g.warp.ready();
        fg->AddRectFilled(ImVec2(rx - 372.0f * ui, 8.0f * ui), ImVec2(io.DisplaySize.x - 8.0f * ui, (showPresented ? 254.0f : 208.0f) * ui), IM_COL32(0, 0, 0, 150), 10.0f * ui);
        if (g.frozen) snprintf(buf, sizeof(buf), "FROZEN");
        else snprintf(buf, sizeof(buf), "%.0f FPS", g.dispSceneFps);
        text(84.0f * ui, ImVec2(rx, y), g.frozen ? IM_COL32(255, 90, 70, 255) : IM_COL32(255, 220, 70, 255), buf, 2); y += 86.0f * ui;
        if (showPresented) {
            snprintf(buf, sizeof(buf), "%.0f presented", g.dispPresentFps);
            text(40.0f * ui, ImVec2(rx, y), IM_COL32(110, 255, 140, 255), buf, 2); y += 46.0f * ui;
        }
        snprintf(buf, sizeof(buf), "aim latency %.1f ms", g.dispAimMs);
        text(32.0f * ui, ImVec2(rx, y), IM_COL32(255, 255, 255, 255), buf, 2); y += 36.0f * ui;
        snprintf(buf, sizeof(buf), "scene latency %.0f ms", g.dispSceneMs);
        text(32.0f * ui, ImVec2(rx, y), IM_COL32(255, 255, 255, 255), buf, 2); y += 40.0f * ui;
        text(17.0f * ui, ImVec2(rx, y), IM_COL32(200, 200, 200, 255), "in-app only: excludes GPU + display time", 2);
    }

    ImGui::SetNextWindowPos(ImVec2(12, 12), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(430, 0), ImGuiCond_FirstUseEver);
    ImGui::Begin("Warp Lab - Reflex 2 Frame Warp test", nullptr, ImGuiWindowFlags_AlwaysAutoResize);
    if (g.warp.ready()) {
        ImGui::TextColored(g.warpOn ? ImVec4(0.4f, 1.0f, 0.5f, 1) : ImVec4(1.0f, 0.8f, 0.3f, 1), "Frame Warp: %s%s", g.warpOn ? "ON" : "OFF",
                           g.warpOn && !warpedThisFrame ? " (evaluate failing!)" : "");
        ImGui::TextDisabled("runtime status: %s (frame id %u)", g.warp.status().c_str(), g.warp.frameId());
    } else {
        ImGui::TextColored(ImVec4(1, 0.4f, 0.4f, 1), "Frame Warp unavailable");
        ImGui::TextWrapped("%s", g.warp.status().c_str());
    }
    ImGui::Separator();
    ImGui::Text("presented %.0f fps   scene rendered %.0f fps", g.dispPresentFps, g.dispSceneFps);
    ImGui::Text("score %d / %d shots", g.score, g.shots);
    ImGui::Separator();
    ImGui::Checkbox("Frame Warp  [F]", &g.warpOn);
    ImGui::SliderInt("scene fps cap  [- =]", &g.sceneFpsCap, 0, 240, g.sceneFpsCap == 0 ? "every frame" : "%d fps");
    ImGui::SliderFloat("added latency  [ ]", &g.latencyMs, 0.0f, 200.0f, "%.0f ms");
    ImGui::SliderInt("present fps cap", &g.presentFpsCap, 0, 1000, g.presentFpsCap == 0 ? "uncapped" : "%d fps");
    ImGui::Checkbox("vsync", &g.vsync);
    ImGui::Checkbox("clicks register on the next scene frame (like a real game)", &g.gameLikeClicks);
    ImGui::SliderFloat("mouse sensitivity", &g.sensitivity, 0.0005f, 0.006f, "%.4f");
    ImGui::SliderFloat("horizontal FOV", &g.fovDeg, 60.0f, 120.0f, "%.0f deg");
    if (ImGui::CollapsingHeader("Demo view", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::Checkbox("freeze scene, keep warping  [SPACE]", &g.frozen);
        ImGui::SliderFloat("view zoom-out", &g.viewFovExtra, 0.0f, 70.0f, g.viewFovExtra < 0.5f ? "off" : "+%.0f deg");
        if (ImGui::Checkbox("show pixels the runtime could not warp  [H]", &g.markHoles)) g.autoMarked = false;
    }
    if (ImGui::CollapsingHeader("Warp details", ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::Checkbox("warp for movement too (not just looking)", &g.warpPosition);
        ImGui::Checkbox("show weapon", &g.showWeapon);
        ImGui::Checkbox("no-warp mask on weapon  [M]", &g.useMask);
        ImGui::Checkbox("late camera feed (GPU matrix buffer, as the game does)", &g.useMatrixBuffer);
    }
    ImGui::Separator();
    ImGui::TextDisabled(g.captured ? "TAB or ESC: release mouse    WASD move, click to shoot" : "Click the scene or press TAB to play");
    ImGui::End();
}

// ---------------------------------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------------------------------
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdLine, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g.exeDir = std::filesystem::path(exe).parent_path().wstring();
    g_log = _wfopen((g.exeDir + L"\\warplab.log").c_str(), L"w");
    const bool selftest = wcsstr(cmdLine, L"--selftest") != nullptr;
    const bool smoke = wcsstr(cmdLine, L"--smoke") != nullptr;  // unattended 6 second run of the real game loop
    if (wcsstr(cmdLine, L"--instant-clicks")) g.gameLikeClicks = false;
    if (wcsstr(cmdLine, L"--no-warp")) g.warpOn = false;
    const bool demoFreeze = wcsstr(cmdLine, L"--demo-freeze") != nullptr;  // with --smoke: freeze and zoom out after 1.5 s
    if (selftest) { g.width = 1280; g.height = 720; }
    logf("Warp Lab starting%s", selftest ? " (self-test)" : "");
    timeBeginPeriod(1);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = wndProc; wc.hInstance = inst; wc.lpszClassName = L"WarpLab";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);
    RECT r{0, 0, LONG(g.width), LONG(g.height)};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    g.hwnd = CreateWindowExW(0, L"WarpLab", L"Warp Lab - Reflex 2 Frame Warp test", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                             r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    RECT cr;
    GetClientRect(g.hwnd, &cr);
    g.width = cr.right; g.height = cr.bottom;

    initD3D();
    buildWorld();
    g.warp.init(g.device.Get(), g.adapter.Get(), g.exeDir, g.exeDir + L"\\ngx_logs");

    if (selftest) {
        int rc = selfTest();
        waitIdle();
        g.warp.shutdown();
        if (g_log) fclose(g_log);
        return rc;
    }

    ShowWindow(g.hwnd, SW_SHOW);
    RAWINPUTDEVICE rid{0x01, 0x02, 0, g.hwnd};
    RegisterRawInputDevices(&rid, 1, sizeof(rid));

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui::StyleColorsDark();
    {
        ImGuiIO& fio = ImGui::GetIO();
        fio.Fonts->AddFontDefault();
        wchar_t winDir[MAX_PATH] = L"";
        GetWindowsDirectoryW(winDir, MAX_PATH);
        const std::filesystem::path fontPath = std::filesystem::path(winDir) / L"Fonts" / L"segoeuib.ttf";
        std::error_code ec;
        if (std::filesystem::exists(fontPath, ec)) g.bigFont = fio.Fonts->AddFontFromFileTTF(fontPath.string().c_str(), 72.0f);
    }
    ImGui::GetStyle().WindowRounding = 6.0f;
    ImGui_ImplWin32_Init(g.hwnd);
    ImGui_ImplDX12_Init(g.device.Get(), kFrames, kColorFmt, g.srvHeap.Get(), g.srvHeap->GetCPUDescriptorHandleForHeapStart(),
                        g.srvHeap->GetGPUDescriptorHandleForHeapStart());

    CHECK_HR(g.alloc[0]->Reset());
    CHECK_HR(g.list->Reset(g.alloc[0].Get(), nullptr));
    clearStaticInputs(g.list.Get());
    submit();
    waitIdle();

    double prev = nowSeconds(), nextPresent = prev;
    UINT64 smokeWarpFail = 0, smokeWarpOk = 0;
    g.smoke = smoke;
    g.smokeStart = prev;
    if (smoke) { g.latencyMs = 80.0f; g.sceneFpsCap = 20; g.nextSmokeShot = prev + 0.5; }
    while (g.running) {
        // Present pacing first, so input is sampled as late as possible before the frame is built.
        if (g.presentFpsCap > 0) {
            nextPresent += 1.0 / g.presentFpsCap;
            double n = nowSeconds();
            if (nextPresent < n - 0.25) nextPresent = n;
            while ((n = nowSeconds()) < nextPresent) {
                if (nextPresent - n > 0.002) Sleep(1);
                else YieldProcessor();
            }
        }
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!g.running) break;
        if (g.pendingResize) resize();

        const double t = nowSeconds();
        const float dt = float(std::min(0.1, t - prev));
        prev = t;

        // --- newest input -> current camera ---
        if (g.captured) {
            g.cam.yaw += float(g.rawDx) * g.sensitivity;
            g.cam.pitch = std::clamp(g.cam.pitch - float(g.rawDy) * g.sensitivity, -1.5f, 1.5f);
            XMVECTOR f = XMVectorSet(sinf(g.cam.yaw), 0, cosf(g.cam.yaw), 0), rgt = XMVectorSet(cosf(g.cam.yaw), 0, -sinf(g.cam.yaw), 0);
            XMVECTOR mv = XMVectorZero();
            if (GetAsyncKeyState('W') & 0x8000) mv += f;
            if (GetAsyncKeyState('S') & 0x8000) mv -= f;
            if (GetAsyncKeyState('D') & 0x8000) mv += rgt;
            if (GetAsyncKeyState('A') & 0x8000) mv -= rgt;
            if (XMVectorGetX(XMVector3LengthSq(mv)) > 0) {
                XMVECTOR p = XMLoadFloat3(&g.cam.pos) + XMVector3Normalize(mv) * (5.0f * dt);
                XMStoreFloat3(&g.cam.pos, p);
                g.cam.pos.x = std::clamp(g.cam.pos.x, -33.0f, 33.0f);
                g.cam.pos.z = std::clamp(g.cam.pos.z, -33.0f, 33.0f);
            }
        }
        if (smoke) {
            smokeCamera(t);
            if (t >= g.nextSmokeShot) { g.fire = g.m1Down = true; g.m1PressTime = t; g.nextSmokeShot = t + 0.9; }  // scripted clicks
            else if (t > g.m1PressTime + 0.15) g.m1Down = false;
            if (t - g.smokeStart > 6.0) g.running = false;
            if (demoFreeze && t - g.smokeStart > 1.5) { g.frozen = true; g.viewFovExtra = 40.0f; g.smokeYaw = 1.1f; }
        }
        if (g.fire && (g.captured || smoke)) {
            if (g.gameLikeClicks) g.clickQueue.push_back(g.m1PressTime);   // picked up by the next scene frame
            else shoot(g.cam, g.m1PressTime, g.m1PressTime);                // registered right now, at present rate
        }
        if (!g.gameLikeClicks) g.clickQueue.clear();
        g.rawDx = g.rawDy = 0;

        g.fire = false;
        g.hitMarker = std::max(0.0f, g.hitMarker - dt);
        g.history.emplace_back(t, g.cam);
        while (g.history.size() > 2 && g.history[1].first < t - 1.0) g.history.pop_front();

        // --- frame ---
        const UINT fi = UINT(g.frameCounter % kFrames);
        waitFence(g.frameFence[fi]);
        CHECK_HR(g.alloc[fi]->Reset());
        CHECK_HR(g.list->Reset(g.alloc[fi].Get(), nullptr));
        ID3D12GraphicsCommandList* l = g.list.Get();

        // Demo view (frozen or zoomed out): mark holes automatically, and put it back afterwards.
        const bool demoView = g.frozen || g.viewFovExtra > 0.5f;
        if (demoView && !g.demoViewPrev && !g.markHoles) { g.markHoles = true; g.autoMarked = true; }
        if (!demoView && g.demoViewPrev && g.autoMarked) { g.markHoles = false; g.autoMarked = false; }
        g.demoViewPrev = demoView;
        if (g.frozen) g.clickQueue.clear();

        bool newScene = false;
        double shotShown = -1.0;    // set when this frame is the first to show a shot's animation
        double camSampleTime = t;   // when the camera this frame ends up showing was sampled
        if (!g.haveSceneFrame || (!g.frozen && (g.sceneFpsCap == 0 || t >= g.nextSceneTime))) {
            // The scene is drawn with the camera from `latencyMs` ago: that is the latency Frame Warp removes.
            Cam sceneCam = g.cam;
            double sceneInputTime = t;
            const double want = t - g.latencyMs / 1000.0;
            for (auto it = g.history.rbegin(); it != g.history.rend(); ++it)
                if (it->first <= want) { sceneCam = it->second; sceneInputTime = it->first; break; }
            if (g.latencyMs > 0 && g.history.front().first > want) { sceneCam = g.history.front().second; sceneInputTime = g.history.front().first; }
            // A game reads input once per frame: clicks that arrived before this frame's input sample fire now,
            // along the camera this frame was sampled with.
            while (!g.clickQueue.empty() && g.clickQueue.front() <= sceneInputTime) {
                shoot(sceneCam, sceneInputTime, g.clickQueue.front());
                g.clickQueue.pop_front();
            }
            renderScene(l, fi, sceneCam, sceneInputTime);
            g.renderedInputTime = sceneInputTime;
            if (g.pendingShotTime >= 0.0 && sceneInputTime >= g.pendingShotTime) { shotShown = g.pendingClickTime; g.pendingShotTime = -1.0; }
            newScene = true;
            if (g.sceneFpsCap > 0) {
                g.nextSceneTime = std::max(g.nextSceneTime + 1.0 / g.sceneFpsCap, t - 0.5 / g.sceneFpsCap);
                if (g.nextSceneTime < t) g.nextSceneTime = t + 1.0 / g.sceneFpsCap;
            }
            if (g.lastSceneTime > 0) g.sceneFps = g.sceneFps * 0.9 + 0.1 / std::max(1e-6, t - g.lastSceneTime);
            g.lastSceneTime = t;
        }

        // One warp call per presented image, exactly like the game's Streamline plugin.
        bool warped = false;
        const bool lateFeed = g.useMatrixBuffer;
        const bool holeView = g.markHoles;
        XMStoreFloat4x4(&g.targetProj, projMatrix(g.viewFovExtra));
        if (g.warpOn && g.warp.ready() && g.haveSceneFrame) {
            const XMFLOAT4X4 tv = targetViewNow();
            writeMatrixBuffer(fi, tv);
            warped = recordWarp(l, tv, g.renderedView, false, lateFeed ? g.matBuf[fi].Get() : nullptr, holeView);
        }
        if (g.warpOn && g.warp.ready()) { if (warped) ++smokeWarpOk; else ++smokeWarpFail; }

        Tex& bb = g.backbuffer[g.swap->GetCurrentBackBufferIndex()];
        if (warped && holeView) {
            // Hole view: rebuild the picture from the runtime's warped position codes, marking what it could not warp.
            Tex* reads[4] = {&g.posOut, &g.sceneColor, &g.sceneDepthLin, &g.sceneMask};
            for (Tex* r : reads) transition(l, *r, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            transition(l, bb, D3D12_RESOURCE_STATE_RENDER_TARGET);
            D3D12_CPU_DESCRIPTOR_HANDLE crt = rtv(RTV_BB0 + g.swap->GetCurrentBackBufferIndex());
            l->OMSetRenderTargets(1, &crt, FALSE, nullptr);
            D3D12_VIEWPORT cvp{0, 0, float(g.width), float(g.height), 0, 1};
            D3D12_RECT csc{0, 0, LONG(g.width), LONG(g.height)};
            l->RSSetViewports(1, &cvp);
            l->RSSetScissorRects(1, &csc);
            ID3D12DescriptorHeap* ch[] = {g.srvHeap.Get()};
            l->SetDescriptorHeaps(1, ch);
            l->SetGraphicsRootSignature(g.compRootSig.Get());
            l->SetPipelineState(g.compPso.Get());
            l->SetGraphicsRootConstantBufferView(0, g.compBuf[fi]->GetGPUVirtualAddress());
            D3D12_GPU_DESCRIPTOR_HANDLE table = g.srvHeap->GetGPUDescriptorHandleForHeapStart();
            table.ptr += UINT64(SRV_COMP) * g.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            l->SetGraphicsRootDescriptorTable(1, table);
            l->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            l->DrawInstanced(3, 1, 0, 0);
            transition(l, g.posOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            for (int i = 1; i < 4; ++i) transition(l, *reads[i], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        } else {
            Tex& src = warped ? g.warpOut : g.sceneColor;
            const D3D12_RESOURCE_STATES srcPrev = src.state;
            transition(l, src, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(l, bb, D3D12_RESOURCE_STATE_COPY_DEST);
            l->CopyResource(bb.res.Get(), src.res.Get());
            transition(l, src, srcPrev);
            transition(l, bb, D3D12_RESOURCE_STATE_RENDER_TARGET);
        }

        // UI is drawn after the warp, straight onto the back buffer, so it never moves.
        ImGuiIO& io = ImGui::GetIO();
        if (g.captured) io.ConfigFlags |= ImGuiConfigFlags_NoMouse; else io.ConfigFlags &= ~ImGuiConfigFlags_NoMouse;
        ImGui_ImplDX12_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        drawUI(warped);
        ImGui::Render();
        D3D12_CPU_DESCRIPTOR_HANDLE bbRtv = rtv(RTV_BB0 + g.swap->GetCurrentBackBufferIndex());
        l->OMSetRenderTargets(1, &bbRtv, FALSE, nullptr);
        D3D12_VIEWPORT vp{0, 0, float(g.width), float(g.height), 0, 1};
        D3D12_RECT sc{0, 0, LONG(g.width), LONG(g.height)};
        l->RSSetViewports(1, &vp);
        l->RSSetScissorRects(1, &sc);
        ID3D12DescriptorHeap* heaps[] = {g.srvHeap.Get()};
        l->SetDescriptorHeaps(1, heaps);
        ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), l);
        transition(l, bb, D3D12_RESOURCE_STATE_PRESENT);

        // Late latch: the warp kernels read the matrix buffer when the GPU runs them, so take one more
        // look at the mouse after everything is recorded and overwrite the camera just before submitting.
        if (warped && lateFeed) {
            MSG im;
            while (PeekMessageW(&im, nullptr, WM_INPUT, WM_INPUT, PM_REMOVE)) DispatchMessageW(&im);
            camSampleTime = nowSeconds();
            if (g.smoke) smokeCamera(camSampleTime);
            else if (g.captured) {
                g.cam.yaw += float(g.rawDx) * g.sensitivity;
                g.cam.pitch = std::clamp(g.cam.pitch - float(g.rawDy) * g.sensitivity, -1.5f, 1.5f);
                g.rawDx = g.rawDy = 0;
            }
            writeMatrixBuffer(fi, targetViewNow());
        }

        submit();
        const bool tear = g.tearing && !g.vsync;
        g.swap->Present(g.vsync ? 1 : 0, tear ? DXGI_PRESENT_ALLOW_TEARING : 0);
        g.queue->Signal(g.fence.Get(), ++g.fenceValue);
        g.frameFence[fi] = g.fenceValue;
        ++g.frameCounter;

        // Latency as far as the app can see it: input sample -> frame handed over for display.
        // GPU execution, scan-out and the monitor come on top of these numbers.
        const double done = nowSeconds();
        const float sceneLat = float((done - g.renderedInputTime) * 1000.0);
        const float aimLat = warped ? float((done - camSampleTime) * 1000.0) : sceneLat;
        g.sceneLatencyMs += (sceneLat - g.sceneLatencyMs) * 0.02f;
        g.aimLatencyMs += (aimLat - g.aimLatencyMs) * 0.02f;
        if (shotShown >= 0.0) g.lastShotDelayMs = float((done - shotShown) * 1000.0);
        ++g.statPresent;
        if (newScene) ++g.statScene;
        if (g.statWindowStart == 0.0) g.statWindowStart = done;
        if (done - g.statWindowStart >= 1.0) {
            const double span = done - g.statWindowStart;
            g.dispSceneFps = float(g.statScene / span);
            g.dispPresentFps = float(g.statPresent / span);
            g.dispAimMs = g.aimLatencyMs;
            g.dispSceneMs = g.sceneLatencyMs;
            g.statScene = g.statPresent = 0;
            g.statWindowStart = done;
        }

        if (g.lastPresentTime > 0) g.presentFps = g.presentFps * 0.95 + 0.05 / std::max(1e-6, t - g.lastPresentTime);
        g.lastPresentTime = t;
    }

    waitIdle();
    setCaptured(false);
    if (smoke) {
        logf("SMOKE RESULT: %llu frames, %.0f presented fps, %.0f scene fps, warp ok %llu, warp failed %llu, status '%s'", g.frameCounter, g.presentFps,
             g.sceneFps, smokeWarpOk, smokeWarpFail, g.warp.status().c_str());
        logf("SMOKE SHOTS: %d fired, clicks %s, last click-to-gun delay %.1f ms, aim latency %.2f ms, scene latency %.1f ms", g.shots,
             g.gameLikeClicks ? "registered per scene frame" : "registered immediately", g.lastShotDelayMs, g.aimLatencyMs, g.sceneLatencyMs);
    }
    g.warp.shutdown();
    ImGui_ImplDX12_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    timeEndPeriod(1);
    logf("clean exit");
    if (g_log) fclose(g_log);
    return 0;
}
