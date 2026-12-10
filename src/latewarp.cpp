#include "latewarp.h"
#include <nvsdk_ngx.h>
#include <DirectXMath.h>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace {
// NVIDIA's public sample application id; NGX accepts it for local development.
constexpr unsigned long long kAppId = 231313132ull;
constexpr NVSDK_NGX_Feature kLatewarpFeature = NVSDK_NGX_Feature_Reserved15;  // 15

void setSubrect(NVSDK_NGX_Parameter* p, const char* key, uint32_t w, uint32_t h) {
    char name[128];
    snprintf(name, sizeof(name), "%s.Subrect.Base.X", key); p->Set(name, 0u);
    snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key); p->Set(name, 0u);
    snprintf(name, sizeof(name), "%s.Subrect.Width", key);  p->Set(name, w);
    snprintf(name, sizeof(name), "%s.Subrect.Height", key); p->Set(name, h);
}
}  // namespace

bool Latewarp::check(uint32_t result, const char* what) {
    lastResult_ = result;
    if (NVSDK_NGX_SUCCEED(static_cast<NVSDK_NGX_Result>(result))) return true;
    char buf[160];
    snprintf(buf, sizeof(buf), "%s failed: 0x%08X", what, result);
    status_ = buf;
    logf("[latewarp] %s", buf);
    return false;
}

bool Latewarp::init(ID3D12Device* device, IDXGIAdapter* adapter, const std::wstring& featureDir, const std::wstring& logDir) {
    if (initialized_) return supported_;
    device_ = device;
    featureDir_ = featureDir;
    logDir_ = logDir;
    if (!std::filesystem::is_regular_file(std::filesystem::path(featureDir_) / L"nvngx_latewarp.dll")) {
        status_ = "nvngx_latewarp.dll is not next to the exe";
        logf("[latewarp] %s", status_.c_str());
        return false;
    }
    std::error_code ec;
    std::filesystem::create_directories(logDir_, ec);

    const wchar_t* paths[] = {featureDir_.c_str()};
    NVSDK_NGX_FeatureCommonInfo common{};
    common.PathListInfo.Path = paths;
    common.PathListInfo.Length = 1;
    common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_VERBOSE;

    if (!check(NVSDK_NGX_D3D12_Init(kAppId, logDir_.c_str(), device, &common, NVSDK_NGX_Version_API), "NGX init")) return false;
    initialized_ = true;

    NVSDK_NGX_FeatureDiscoveryInfo info{};
    info.SDKVersion = NVSDK_NGX_Version_API;
    info.FeatureID = kLatewarpFeature;
    info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Application_Id;
    info.Identifier.v.ApplicationId = kAppId;
    info.ApplicationDataPath = logDir_.c_str();
    info.FeatureInfo = &common;
    NVSDK_NGX_FeatureRequirement req{};
    const uint32_t r = NVSDK_NGX_D3D12_GetFeatureRequirements(adapter, &info, &req);
    logf("[latewarp] GetFeatureRequirements result=0x%08X FeatureSupported=0x%X MinHWArchitecture=0x%X MinOSVersion=%s",
         r, static_cast<unsigned>(req.FeatureSupported), req.MinHWArchitecture, req.MinOSVersion);
    if (!check(r, "feature requirements")) return false;
    if (req.FeatureSupported != 0) {
        char buf[200];
        snprintf(buf, sizeof(buf), "Frame Warp unsupported here (support bits 0x%X:%s%s%s%s)", static_cast<unsigned>(req.FeatureSupported),
                 (req.FeatureSupported & 1) ? " check-not-present" : "", (req.FeatureSupported & 2) ? " driver-too-old" : "",
                 (req.FeatureSupported & 4) ? " adapter-unsupported" : "", (req.FeatureSupported & 8) ? " os-too-old" : "");
        status_ = buf;
        logf("[latewarp] %s", buf);
        return false;
    }
    if (!check(NVSDK_NGX_D3D12_AllocateParameters(&params_), "allocate parameters")) return false;
    supported_ = true;
    status_ = "ready";
    logf("[latewarp] NGX initialised, Frame Warp feature reported as supported");
    return true;
}

void Latewarp::releaseFeature() {
    if (feature_) {
        NVSDK_NGX_D3D12_ReleaseFeature(feature_);
        feature_ = nullptr;
    }
    width_ = height_ = 0;
}

void Latewarp::shutdown() {
    releaseFeature();
    if (params_) {
        NVSDK_NGX_D3D12_DestroyParameters(params_);
        params_ = nullptr;
    }
    if (initialized_) {
        NVSDK_NGX_D3D12_Shutdown1(device_);
        initialized_ = false;
    }
    supported_ = false;
}

void Latewarp::buildMatrixBuffer(float out[32], const float* targetWorldToView, const float* targetViewToClip, const float* renderedWorldToView,
                                 const float* renderedViewToClip) {
    using namespace DirectX;
    // Row-vector maths: clip_target * inverse(VP_target) = world; world * VP_rendered = clip in the rendered frame.
    const XMMATRIX vpTarget = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(targetWorldToView)) *
                              XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(targetViewToClip));
    const XMMATRIX vpRendered = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(renderedWorldToView)) *
                                XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(renderedViewToClip));
    const XMMATRIX m = XMMatrixInverse(nullptr, vpTarget) * vpRendered;
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out), m);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out + 16), XMMatrixInverse(nullptr, m));
}

bool Latewarp::evaluate(ID3D12GraphicsCommandList* list, const WarpInputs& in, bool isRenderedFrame) {
    if (!supported_) return false;
    const bool havePointers = in.renderedWorldToView && in.renderedViewToClip && in.targetWorldToView && in.targetViewToClip;
    if (!in.hudless || !in.depth || !in.output || (!isRenderedFrame && !in.matrixBuffer && !havePointers)) {
        status_ = "missing inputs";
        return false;
    }
    NVSDK_NGX_Parameter* p = params_;
    if (!feature_ || width_ != in.width || height_ != in.height) {
        releaseFeature();
        p->Set("Latewarp.Output.Width", in.width);
        p->Set("Latewarp.Output.Height", in.height);
        if (!check(NVSDK_NGX_D3D12_CreateFeature(list, kLatewarpFeature, p, &feature_), "create feature")) {
            feature_ = nullptr;
            return false;
        }
        width_ = in.width;
        height_ = in.height;
        logf("[latewarp] feature created %ux%u", width_, height_);
    }

    p->Set("Latewarp.Backbuffer", in.backbuffer);
    p->Set("Latewarp.HudlessColor", in.hudless);
    p->Set("Latewarp.UIColorAlpha", in.uiColorAlpha);
    p->Set("Depth", in.depth);
    p->Set("MotionVectors", in.motion);
    p->Set("Latewarp.NoWarpMask", in.noWarpMask);
    p->Set("Output", in.output);
    // Subrects left at zero mean "the whole texture"; set them anyway so the contract is visible.
    setSubrect(p, "Latewarp.Backbuffer", in.width, in.height);
    setSubrect(p, "Latewarp.HudlessColor", in.width, in.height);
    setSubrect(p, "Latewarp.UIColorAlpha", in.width, in.height);
    setSubrect(p, "Latewarp.Depth", in.width, in.height);
    setSubrect(p, "Latewarp.MV", in.width, in.height);
    setSubrect(p, "Latewarp.Output", in.width, in.height);
    setSubrect(p, "Latewarp.NoWarpMask", in.width, in.height);

    p->Set("Latewarp.MatrixBuffer", static_cast<void*>(in.matrixBuffer));
    if (!in.matrixBuffer && havePointers) {
        // The runtime copies 64 bytes from each pointer during the evaluate call (CPU latch).
        memcpy(mats_[0], in.targetWorldToView, sizeof(float) * 16);
        memcpy(mats_[1], in.targetViewToClip, sizeof(float) * 16);
        memcpy(mats_[2], in.renderedWorldToView, sizeof(float) * 16);
        memcpy(mats_[3], in.renderedViewToClip, sizeof(float) * 16);
        p->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(mats_[0]));
        p->Set("Latewarp.ViewToClipMatrix", static_cast<void*>(mats_[1]));
        p->Set("Latewarp.PrevRenderedWorldToViewMatrix", static_cast<void*>(mats_[2]));
        p->Set("Latewarp.PrevRenderedViewToClipMatrix", static_cast<void*>(mats_[3]));
    }

    p->Set("Latewarp.DepthInverted", in.depthInverted ? 1u : 0u);  // defaults to 1 (reversed-Z) when not set
    p->Set("Latewarp.EvalFlags", in.evalFlags);
    p->Set("Latewarp.UsePremultiplyUIAlpha", in.premultipliedUIAlpha ? 1u : 0u);
    p->Set("Latewarp.IsRenderedFrame", isRenderedFrame ? 1u : 0u);
    p->Set("Latewarp.FrameID", ++frameId_);

    if (!check(NVSDK_NGX_D3D12_EvaluateFeature(list, feature_, p, nullptr), "evaluate")) return false;
    status_ = "ok";
    return true;
}
