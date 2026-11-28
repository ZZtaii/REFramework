// FSR through AMD's FidelityFX API. The upscaler itself lives in AMD's signed DLLs
// (amd_fidelityfx_loader_dx12.dll and amd_fidelityfx_upscaler_dx12.dll), which pick the newest
// FSR version the graphics card supports.

#include <algorithm>
#include <filesystem>

#include <windows.h>

#include <ffx_api_loader.h>
#include <dx12/ffx_api_dx12.h>
#include <ffx_upscale.h>

#include "plugin.hpp"

namespace upscaler {
namespace {

constexpr const wchar_t* k_loader_dll = L"amd_fidelityfx_loader_dx12.dll";
constexpr const wchar_t* k_upscaler_dll = L"amd_fidelityfx_upscaler_dx12.dll";

ffxFunctions g_ffx{};

// Decided once. Both of AMD's files have to be there: the loader finds the upscaler next to itself.
bool load_ffx() {
    static const bool loaded = []() {
        std::error_code ec{};

        if (!std::filesystem::exists(plugin_dir() + k_upscaler_dll, ec)) {
            return false;
        }

        const auto module = LoadLibraryW((plugin_dir() + k_loader_dll).c_str());

        if (module == nullptr) {
            return false;
        }

        ffxLoadFunctions(&g_ffx, module);
        return g_ffx.CreateContext != nullptr && g_ffx.DestroyContext != nullptr && g_ffx.Dispatch != nullptr && g_ffx.Query != nullptr;
    }();

    return loaded;
}

void ffx_message(uint32_t type, const wchar_t* message) {
    log("[FSR] %s: %ls", type == FFX_API_MESSAGE_TYPE_ERROR ? "error" : "warning", message);
}

class Fsr final : public Upscaler {
public:
    Fsr(ID3D12Device* device, const FeatureDesc& desc)
        : m_desc{desc} {
        ffxCreateBackendDX12Desc backend{};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.device = device;

        ffxCreateContextDescUpscale create{};
        create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        create.header.pNext = &backend.header;
        // The render size can change from frame to frame (native resolution on or off), up to the output size.
        create.flags = FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION | (desc.hdr ? FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE : 0) |
                       (desc.depth_inverted ? FFX_UPSCALE_ENABLE_DEPTH_INVERTED : 0) |
                       (desc.mv_jittered ? FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION : 0) |
                       (desc.auto_exposure ? FFX_UPSCALE_ENABLE_AUTO_EXPOSURE : 0);
        create.maxRenderSize = {desc.display_w, desc.display_h};
        create.maxUpscaleSize = {desc.display_w, desc.display_h};
        create.fpMessage = ffx_message;

        const auto result = g_ffx.CreateContext(&m_context, &create.header, nullptr);

        if (result != FFX_API_RETURN_OK) {
            log("FSR: the upscaler could not be created (code %u)", (unsigned)result);
            m_context = nullptr;
            return;
        }

        ffxQueryGetProviderVersion version{};
        version.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;

        if (g_ffx.Query(&m_context, &version.header) == FFX_API_RETURN_OK && version.versionName != nullptr) {
            log("FSR: running version %s", version.versionName);
        }
    }

    ~Fsr() override {
        if (m_context != nullptr) {
            g_ffx.DestroyContext(&m_context, nullptr);
        }
    }

    bool valid() const {
        return m_context != nullptr;
    }

    bool evaluate(ID3D12GraphicsCommandList* list, const Frame& frame) override {
        ffxDispatchDescUpscale dispatch{};
        dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        dispatch.commandList = list;
        dispatch.color = ffxApiGetResourceDX12(frame.color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.depth = ffxApiGetResourceDX12(frame.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.motionVectors = ffxApiGetResourceDX12(frame.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
        dispatch.output = ffxApiGetResourceDX12(frame.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
        dispatch.jitterOffset = {frame.jitter_x, frame.jitter_y};
        dispatch.motionVectorScale = {frame.mv_scale_x, frame.mv_scale_y};
        dispatch.renderSize = {frame.render_w, frame.render_h};
        dispatch.upscaleSize = {m_desc.display_w, m_desc.display_h};
        dispatch.enableSharpening = m_desc.sharpening && frame.sharpness > 0.0f;
        dispatch.sharpness = std::clamp(frame.sharpness, 0.0f, 1.0f);
        dispatch.frameTimeDelta = frame.frame_ms;
        dispatch.preExposure = 1.0f;
        dispatch.reset = frame.reset;
        // AMD's convention: with inverted depth the two plane distances swap places.
        dispatch.cameraNear = m_desc.depth_inverted ? frame.far_plane : frame.near_plane;
        dispatch.cameraFar = m_desc.depth_inverted ? frame.near_plane : frame.far_plane;
        dispatch.cameraFovAngleVertical = frame.fov_y;
        dispatch.viewSpaceToMetersFactor = 1.0f;

        const auto result = g_ffx.Dispatch(&m_context, &dispatch.header);

        if (result != FFX_API_RETURN_OK) {
            if (m_failures++ < 5) {
                log("FSR: the upscale step failed (code %u)", (unsigned)result);
            }

            return false;
        }

        return true;
    }

private:
    FeatureDesc m_desc{};
    ffxContext m_context{nullptr};
    uint32_t m_failures{0};
};

bool fsr_available() {
    return load_ffx();
}

std::unique_ptr<Upscaler> fsr_create(ID3D12Device* device, const FeatureDesc& desc) {
    if (!load_ffx()) {
        return nullptr;
    }

    auto fsr = std::make_unique<Fsr>(device, desc);
    return fsr->valid() ? std::move(fsr) : nullptr;
}

} // namespace

const Backend fsr_backend{"FSR", fsr_available, fsr_create};

} // namespace upscaler
