#pragma once
// Thin wrapper around NVIDIA Reflex 2 Frame Warp ("Latewarp"), called directly through NGX on D3D12.
//
// Frame Warp ships as nvngx_latewarp.dll and is NGX feature id 15 (NVSDK_NGX_Feature_Reserved15).
// The parameter names below are the ones the runtime itself looks up (they are plain strings inside
// nvngx_latewarp.dll and sl.latewarp.dll from THE FINALS, Streamline 2.12 / NGX rel_310_7).
//
// Matrices are 16 floats, row-major, row-vector convention (DirectXMath / UE style):
//   clip = worldPos * WorldToView * ViewToClip
#include <d3d12.h>
#include <dxgi1_6.h>
#include <cstdint>
#include <string>

struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

struct WarpInputs {
    // Inputs must be in NON_PIXEL_SHADER_RESOURCE, output in UNORDERED_ACCESS.
    ID3D12Resource* hudless = nullptr;     // REQUIRED: scene colour without HUD
    ID3D12Resource* depth = nullptr;       // REQUIRED: device depth (red channel is read raw)
    ID3D12Resource* backbuffer = nullptr;  // optional: final frame incl. HUD. Passing it switches the runtime to a
                                           // delta blend: Backbuffer(dst) + (Hudless(src) - Hudless(dst)) * (1 - UI.a)
    ID3D12Resource* uiColorAlpha = nullptr;// optional: UI colour + alpha, composited over the warped scene
    ID3D12Resource* motion = nullptr;      // optional: accepted, but no GPU kernel in this build reads it
    ID3D12Resource* noWarpMask = nullptr;  // optional: non-zero pixels are left where they are (weapon, HUD)
    ID3D12Resource* output = nullptr;      // warped result
    uint32_t width = 0, height = 0;
    bool depthInverted = false;
    // Camera, route 1: four matrices latched on the CPU while evaluate() records.
    // "rendered" = the camera the colour/depth was drawn with, "target" = the newest camera to warp to.
    const float* renderedWorldToView = nullptr;
    const float* renderedViewToClip = nullptr;
    const float* targetWorldToView = nullptr;
    const float* targetViewToClip = nullptr;
    // Camera, route 2 (what the game's Streamline plugin does): a 128-byte GPU buffer the warp kernels read
    // when the GPU executes the command list, so it can be rewritten after recording. Fill it with
    // Latewarp::buildMatrixBuffer(). When set, the four pointers above are ignored.
    ID3D12Resource* matrixBuffer = nullptr;
    uint32_t evalFlags = 0;                // bit 0 only: skip the unwarped pre-fill outside the output subrect
    bool premultipliedUIAlpha = false;
};

class Latewarp {
public:
    ~Latewarp() { shutdown(); }
    // featureDir: folder that contains nvngx_latewarp.dll. logDir: writable folder for NGX logs.
    bool init(ID3D12Device* device, IDXGIAdapter* adapter, const std::wstring& featureDir, const std::wstring& logDir);
    // Records one evaluation into `list`. The runtime keeps no frame history: every call warps the
    // colour/depth passed in that call.
    //   isRenderedFrame = false: warp (the normal call, one per presented image).
    //   isRenderedFrame = true : no warp at all, just an unwarped composite into the output.
    // NGX replaces the descriptor heaps on the command list: re-bind yours afterwards.
    bool evaluate(ID3D12GraphicsCommandList* list, const WarpInputs& in, bool isRenderedFrame = false);
    // Writes the 32 floats of Latewarp.MatrixBuffer: [0..15] M = target clip -> rendered clip, [16..31] inverse(M).
    static void buildMatrixBuffer(float out[32], const float* targetWorldToView, const float* targetViewToClip,
                                  const float* renderedWorldToView, const float* renderedViewToClip);
    void releaseFeature();  // caller must make sure the GPU is idle
    void shutdown();

    bool ready() const { return supported_; }
    const std::string& status() const { return status_; }
    uint32_t frameId() const { return frameId_; }
    uint32_t lastResult() const { return lastResult_; }

private:
    bool check(uint32_t result, const char* what);
    ID3D12Device* device_ = nullptr;
    NVSDK_NGX_Parameter* params_ = nullptr;
    NVSDK_NGX_Handle* feature_ = nullptr;
    uint32_t width_ = 0, height_ = 0, frameId_ = 0, lastResult_ = 0;
    bool initialized_ = false, supported_ = false;
    float mats_[4][16] = {};
    std::wstring featureDir_, logDir_;
    std::string status_ = "not initialised";
};

void logf(const char* fmt, ...);
